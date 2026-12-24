// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/version_set.h"

#include <algorithm>
#include <system_error>
#include <thread>

#include "db/filename.h"
#include "db/object_log.h"
#include "db/table_store.h"
#include "wal/log_reader.h"

namespace lsm {

namespace {

// TakeOver tries again after another writer took the database over first, at
// most this many times.
constexpr int kMaxTakeOverAttempts = 100;
// The tables of writer epoch e are numbered from (e - 1) << kEpochFileShift.
constexpr int kEpochFileShift = 32;

// Tables in an object store that are opened at once. Each waits for a
// request, so the number of processors does not matter; the libcurl client
// keeps as many connections (CurlHttpOptions::max_idle_connections).
constexpr size_t kMaxParallelOpens = 16;

// The option, unless the system allows fewer open files. Half of its limit is
// left to the other files of the engine and of the program.
size_t MaxOpenTables(const Options& options, const Env& env) {
  return std::clamp<size_t>(env.MaxOpenFiles() / 2, 1,
                            static_cast<size_t>(options.max_open_files));
}

}  // namespace

ReadResources::ReadResources(const Options& options, Env* base_env,
                             const std::string& dbname, bool diskless)
    : icmp(options.comparator),
      scratch_env(diskless ? NewMemEnv() : nullptr),
      external_keys(diskless ? std::make_unique<ExternalTableKeys>() : nullptr),
      table_store_env(
          options.object_store != nullptr
              ? NewTableStoreEnv(diskless ? scratch_env.get() : base_env,
                                 dbname, options.object_store,
                                 options.object_prefix, external_keys.get())
              : nullptr),
      env(table_store_env ? table_store_env.get() : base_env),
      block_cache(options.block_cache_capacity > 0
                      ? std::make_unique<LRUCache>(options.block_cache_capacity,
                                                   options.cache_shard_bits)
                      : nullptr),
      file_cache(FileCache::Create(env, MaxOpenTables(options, *env))) {}

// ---------------------------------------------------------------------------
// TableFile
// ---------------------------------------------------------------------------

size_t TableTailSize(const TableOptions& options, const FileMetaData& meta) {
  // The filter, and an index entry per data block: a key, a handle, the
  // lengths and a restart point. In floating point, because a manifest may
  // hold any numbers.
  const double filter =
      static_cast<double>(meta.num_entries) * options.bloom_bits_per_key / 8;
  const double blocks =
      static_cast<double>(meta.file_size) / options.block_size + 1;
  const double entry =
      40.0 + std::max(meta.smallest.size(), meta.largest.size());
  const double estimate =
      std::min(filter + blocks * entry + 1024, double{kMaxTableTail});
  return static_cast<size_t>(std::min<uint64_t>(
      std::max(static_cast<size_t>(estimate), kMinTableTail), meta.file_size));
}

Status TableFile::Open(Env* env, const std::string& dbname,
                       const TableOptions& options,
                       const ReadResources& resources, const FileMetaData& meta,
                       std::shared_ptr<TableFile>* out,
                       const TableIndex* index) {
  out->reset();
  const std::string fname = TableFileName(dbname, meta.number);
  const bool in_store = resources.table_store_env != nullptr;
  std::unique_ptr<RandomAccessFile> file;
  Status s;
  if (!in_store) {
    uint64_t size = 0;
    s = env->GetFileSize(fname, &size);
    if (s.ok() && size != meta.file_size) {
      return Status::Corruption(
          fname + ": has " + std::to_string(size) + " bytes, and " +
          std::to_string(meta.file_size) + " in the manifest");
    }
  }
  if (s.ok()) {
    s = resources.file_cache->Open(fname, &file);
  }
  if (s.is_not_found()) {
    return Status::Corruption(fname + ": missing, but the manifest names it");
  }
  if (!s.ok()) {
    return s;
  }
  std::shared_ptr<Table> table;
  if (in_store && index != nullptr) {
    table = Table::FromIndex(options, std::move(file), meta.file_size,
                             resources.block_cache.get(), *index);
  } else {
    s = Table::Open(options, std::move(file), meta.file_size,
                    resources.block_cache.get(), &table,
                    in_store ? TableTailSize(options, meta) : 0);
  }
  if (in_store && s.is_corruption()) {
    return Status::Corruption(fname + ": " + s.message());
  }
  if (!s.ok()) {
    return s;
  }
  out->reset(new TableFile(env, fname, meta, std::move(table)));
  return Status::OK();
}

TableFile::~TableFile() {
  if (obsolete_.load(std::memory_order_acquire)) {
    table_.reset();  // close the file first (required on Windows)
    env_->RemoveFile(fname_).IgnoreError();  // leftovers are removed on Open
  }
}

// ---------------------------------------------------------------------------
// Version
// ---------------------------------------------------------------------------

Status TableGet(const Table& table, const LookupKey& key,
                const Comparator* user_comparator, std::string* value,
                LookupResult* result) {
  *result = LookupResult::kNotPresent;
  Status parse_status;
  Status s = table.InternalGet(
      key.internal_key(), [&](std::string_view k, std::string_view v) {
        ParsedInternalKey parsed;
        if (!ParseInternalKey(k, &parsed)) {
          parse_status = Status::Corruption("malformed key in table");
          return;
        }
        if (user_comparator->Compare(parsed.user_key, key.user_key()) != 0) {
          return;
        }
        if (parsed.type == kTypeValue) {
          value->assign(v.data(), v.size());
          *result = LookupResult::kFound;
        } else {
          *result = LookupResult::kDeleted;
        }
      });
  return s.ok() ? parse_status : s;
}

Status Version::Get(const LookupKey& key, const Comparator* ucmp,
                    std::string* value, LookupResult* result) const {
  *result = LookupResult::kNotPresent;
  const std::string_view user_key = key.user_key();
  auto in_range = [&](const TableFile& f) {
    return ucmp->Compare(user_key, f.smallest_user_key()) >= 0 &&
           ucmp->Compare(user_key, f.largest_user_key()) <= 0;
  };
  // Level 0: files may overlap; newest first.
  for (const auto& f : files[0]) {
    if (!in_range(*f)) {
      continue;
    }
    Status s = TableGet(f->table(), key, ucmp, value, result);
    if (!s.ok() || *result != LookupResult::kNotPresent) {
      return s;
    }
  }
  // Below: binary search for the one file of each level that may hold the
  // key.
  for (int level = 1; level < kNumLevels; ++level) {
    const auto& sorted = files[level];
    const auto it = std::lower_bound(
        sorted.begin(), sorted.end(), user_key,
        [&](const std::shared_ptr<TableFile>& f, std::string_view k) {
          return ucmp->Compare(f->largest_user_key(), k) < 0;
        });
    if (it == sorted.end() || !in_range(**it)) {
      continue;
    }
    Status s = TableGet((*it)->table(), key, ucmp, value, result);
    if (!s.ok() || *result != LookupResult::kNotPresent) {
      return s;
    }
  }
  return Status::OK();
}

Status Version::CheckInvariants(const Comparator* ucmp) const {
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : files[level]) {
      if (ucmp->Compare(f->smallest_user_key(), f->largest_user_key()) > 0) {
        return Status::Corruption("file key range is inverted");
      }
    }
  }
  for (size_t i = 1; i < files[0].size(); ++i) {
    if (files[0][i - 1]->meta().number <= files[0][i]->meta().number) {
      return Status::Corruption("level 0 is not ordered newest first");
    }
  }
  for (int level = 1; level < kNumLevels; ++level) {
    const auto& sorted = files[level];
    for (size_t i = 1; i < sorted.size(); ++i) {
      if (ucmp->Compare(sorted[i - 1]->largest_user_key(),
                        sorted[i]->smallest_user_key()) >= 0) {
        return Status::Corruption("level " + std::to_string(level) +
                                  " files overlap or are unsorted");
      }
    }
  }
  return Status::OK();
}

// ---------------------------------------------------------------------------
// VersionSet
// ---------------------------------------------------------------------------

namespace {

// Applies the log fields of an edit. False if they do not fit: a log is
// started once, and closed once, after it was started.
bool UpdateLogs(const VersionEdit& edit, LiveLogs* logs) {
  for (const FileNumber number : edit.new_logs) {
    if (!logs->emplace(number, std::nullopt).second) {
      return false;
    }
  }
  for (const auto& [number, size] : edit.closed_logs) {
    const auto it = logs->find(number);
    if (it == logs->end() || it->second.has_value()) {
      return false;
    }
    it->second = size;
  }
  if (edit.log_number) {
    logs->erase(logs->begin(), logs->lower_bound(*edit.log_number));
  }
  return true;
}

}  // namespace

VersionSet::VersionSet(std::string dbname, Env* env, const Options& options,
                       std::shared_ptr<const ReadResources> resources,
                       bool diskless)
    : dbname_(std::move(dbname)),
      env_(env),
      resources_(std::move(resources)),
      icmp_(resources_->icmp),
      table_options_(TableOptions::ForEngine(options, &icmp_)),
      object_store_(options.object_store),
      object_prefix_(options.object_prefix),
      diskless_(diskless),
      current_(std::make_shared<Version>()) {}

Status VersionSet::WriteCurrentFile(FileNumber manifest_number) {
  // ManifestFileName without the directory part.
  const std::string contents =
      ManifestFileName("", manifest_number).substr(1) + "\n";
  const std::string tmp = TempFileName(dbname_, manifest_number);
  Status s = WriteStringToFile(env_, contents, tmp, /*sync=*/true);
  if (s.ok()) {
    s = env_->RenameFile(tmp, CurrentFileName(dbname_));
  }
  if (s.ok()) {
    s = env_->SyncDir(dbname_);
  }
  if (!s.ok()) {
    env_->RemoveFile(tmp).IgnoreError();
  }
  return s;
}

Status VersionSet::CreateNew() {
  VersionEdit edit;
  edit.comparator_name = icmp_.user_comparator()->Name();
  if (object_store_ != nullptr) {
    edit.table_store_id = NewDatabaseId();
  }
  edit.log_number = FileNumber(0);
  edit.next_file_number = FileNumber(2);
  edit.last_sequence = 0;
  std::string record;
  edit.EncodeTo(&record);

  const FileNumber number(1);
  const std::string fname = ManifestFileName(dbname_, number);
  std::unique_ptr<WritableFile> file;
  Status s = env_->NewWritableFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  {
    wal::Writer writer(file.get(), /*sync_each_record=*/true, kManifestLimits);
    s = writer.AddPut("", record);
  }
  if (s.ok()) {
    s = file->Close();
  }
  if (!s.ok()) {
    file.reset();  // an open file cannot be removed on Windows
    env_->RemoveFile(fname).IgnoreError();
    return s;
  }
  // On failure the manifest stays: CURRENT may already name it (the rename
  // can succeed before SyncDir fails).
  return WriteCurrentFile(number);
}

Status VersionSet::ReadCurrentFile(FileNumber* manifest_number) const {
  std::string contents;
  Status s = ReadFileToString(env_, CurrentFileName(dbname_), &contents);
  if (!s.ok()) {
    return s;
  }
  FileType type;
  if (!contents.ends_with('\n') ||
      !ParseFileName(std::string_view(contents).substr(0, contents.size() - 1),
                     manifest_number, &type) ||
      type != FileType::kManifestFile) {
    return Status::Corruption(CurrentFileName(dbname_) + ": is malformed");
  }
  return Status::OK();
}

Status VersionSet::ReadManifest(const std::string& fname,
                                ManifestState* state) const {
  std::unique_ptr<SequentialFile> file;
  Status s = env_->NewSequentialFile(fname, &file);
  if (s.is_not_found()) {
    return Status::Corruption("missing, but CURRENT names it");
  }
  if (!s.ok()) {
    return s;
  }
  wal::Reader reader(file.get(), kManifestLimits);
  wal::Record record;
  while (reader.ReadRecord(&record)) {
    if (record.type != wal::RecordType::kPut || !record.key.empty()) {
      return Status::Corruption("a record is not a version edit");
    }
    VersionEdit edit;
    s = edit.DecodeFrom(record.value);
    if (s.ok()) {
      s = ApplyEdit(edit, state);
    }
    if (!s.ok()) {
      return s;
    }
  }
  if (reader.status().ok()) {
    return CheckComplete(*state);
  }
  return reader.status();
}

Status VersionSet::ApplyEdit(const VersionEdit& edit,
                             ManifestState* state) const {
  if (edit.comparator_name &&
      *edit.comparator_name != icmp_.user_comparator()->Name()) {
    return Status::InvalidArgument("database was created with comparator " +
                                   *edit.comparator_name);
  }
  if (edit.table_store_id) {
    if (state->table_store_id &&
        *state->table_store_id != *edit.table_store_id) {
      return Status::Corruption("names two ids of the table store");
    }
    state->table_store_id = edit.table_store_id;
  }
  // A field that an edit lacks keeps the value of the earlier edits.
  if (edit.writer) state->writer = edit.writer;
  if (edit.wal_start) state->wal_start = edit.wal_start;
  if (!edit.garbage.empty()) state->has_garbage = true;
  if (edit.log_number) state->log_number = edit.log_number;
  if (edit.next_file_number) state->next_file_number = edit.next_file_number;
  if (edit.last_sequence) state->last_sequence = edit.last_sequence;
  for (const auto& [level, number] : edit.deleted_files) {
    if (state->files[level].erase(number) == 0) {
      return Status::Corruption("deletes a table that is not live");
    }
  }
  for (const auto& [level, meta] : edit.new_files) {
    for (const auto& files : state->files) {
      if (files.count(meta.number) > 0) {
        return Status::Corruption("adds a table that is live");
      }
    }
    state->files[level].emplace(meta.number, meta);
  }
  if (!UpdateLogs(edit, &state->logs)) {
    return Status::Corruption(
        "starts a log twice, or closes one that is "
        "not open");
  }
  for (const Origin& origin : edit.origins) {
    if (!state->origins.emplace(origin.id, origin).second) {
      return Status::Corruption("names origin " + std::to_string(origin.id) +
                                " twice");
    }
  }
  for (const ExternalTable& table : edit.external_tables) {
    if (!state->external.emplace(table.number, table).second) {
      return Status::Corruption("names external table " +
                                std::to_string(table.number.value) + " twice");
    }
  }
  return Status::OK();
}

Status VersionSet::CheckComplete(const ManifestState& state) const {
  if (!state.log_number || !state.next_file_number || !state.last_sequence) {
    return Status::Corruption(
        "lacks the log number, the next file number or "
        "the last sequence number");
  }
  // A manifest in an object store names its writer and WAL, and maybe
  // garbage; one in a directory names none of them.
  const bool in_store = state.writer.has_value() ||
                        state.wal_start.has_value() || state.has_garbage ||
                        !state.origins.empty() || !state.external.empty();
  if (in_store != diskless_ ||
      (diskless_ && (!state.writer || !state.wal_start ||
                     !state.table_store_id || !state.logs.empty()))) {
    return Status::Corruption(
        diskless_ ? "lacks the writer, the WAL start or the id of the "
                    "database, or names a log file"
                  : "names a writer, a WAL object or garbage: it belongs "
                    "in an object store");
  }
  for (const auto& [number, table] : state.external) {
    if (state.origins.count(table.origin) == 0 ||
        number >= *state.next_file_number) {
      return Status::Corruption(
          "external table " + std::to_string(number.value) +
          " is of no origin that it names, or not below the next file number");
    }
  }
  return Status::OK();
}

void VersionSet::UseExternalTables(const ManifestState& state) {
  for (const auto& [number, table] : state.external) {
    const Origin& origin = state.origins.at(table.origin);
    resources_->external_keys->Set(
        number, TableObjectKey(origin.prefix, table.origin_number));
  }
}

bool VersionSet::OriginUsed(uint32_t id) const {
  return std::any_of(external_.begin(), external_.end(),
                     [id](const auto& e) { return e.second.origin == id; });
}

Status VersionSet::Recover() {
  FileNumber manifest_number;
  Status s = ReadCurrentFile(&manifest_number);
  if (!s.ok()) {
    return s;
  }
  ManifestState state;
  const std::string fname = ManifestFileName(dbname_, manifest_number);
  s = ReadManifest(fname, &state);
  if (s.is_corruption()) {
    return Status::Corruption(fname + ": " + s.message());
  }
  if (s.ok()) {
    s = Install(&state);
  }
  if (!s.ok()) {
    return s;
  }
  manifest_number_ = manifest_number;
  MarkFileNumberUsed(manifest_number);
  return Status::OK();
}

Status VersionSet::TakeOver(bool create_if_missing, bool error_if_exists) {
  ObjectStore& store = *object_store_;
  const std::string& prefix = object_prefix_;
  const std::string id = NewDatabaseId();
  for (int attempt = 0; attempt < kMaxTakeOverAttempts; ++attempt) {
    std::vector<uint64_t> manifests;
    Status s = ListLogObjects(store, ManifestObjectDir(prefix), 0, &manifests);
    if (!s.ok()) {
      return s;
    }
    VersionEdit snapshot;
    std::string key;
    if (manifests.empty()) {
      if (!create_if_missing) {
        return Status::InvalidArgument("the prefix \"" + prefix +
                                       "\" holds no database "
                                       "(create_if_missing is off)");
      }
      s = CheckPrefixIsFree();
      if (s.is_invalid_argument()) {
        // Unless another writer has just created the database: its first
        // manifest comes before its IDENTITY.
        std::vector<uint64_t> again;
        if (ListLogObjects(store, ManifestObjectDir(prefix), 0, &again).ok() &&
            !again.empty()) {
          continue;
        }
      }
      if (!s.ok()) {
        return s;
      }
      snapshot.comparator_name = icmp_.user_comparator()->Name();
      snapshot.table_store_id = NewDatabaseId();
      snapshot.writer = WriterTag{1, id};
      snapshot.wal_start = 1;
      snapshot.log_number = FileNumber(0);
      snapshot.next_file_number = FileNumber(2);
      snapshot.last_sequence = 0;
    } else {
      if (error_if_exists) {
        return Status::InvalidArgument("the prefix \"" + prefix +
                                       "\" holds a database "
                                       "(error_if_exists is on)");
      }
      key = ManifestObjectKey(prefix, manifests.back());
      std::string data;
      s = store.Get(key, &data);
      if (s.is_not_found()) {
        continue;  // replaced by a newer one, and deleted, since the listing
      }
      if (s.ok()) {
        s = DecodeManifestObject(data, &snapshot);
      }
      if (s.ok() && !snapshot.writer) {
        s = Status::Corruption("names no writer");
      }
      if (s.ok()) {
        snapshot.writer = WriterTag{snapshot.writer->epoch + 1, id};
        // Every manifest listed is garbage once the claim is in, also a
        // claim that lost its race: since then, unless the garbage has it.
        const uint64_t now = WallClockMs();
        for (const uint64_t number : manifests) {
          const bool known = std::any_of(
              snapshot.garbage.begin(), snapshot.garbage.end(),
              [number](const GarbageEntry& e) {
                return e.kind == GarbageKind::kManifest && e.first == number;
              });
          if (!known) {
            snapshot.garbage.push_back(
                GarbageEntry{GarbageKind::kManifest, number, number, now});
          }
        }
      }
    }
    if (s.ok()) {
      // Each writer numbers its tables from a range of its own, so that one
      // that takes the database over never picks a number that the one
      // before it may still upload: that one stays below the next range as
      // long as it numbers fewer than 2^32 tables.
      const uint64_t epoch = snapshot.writer->epoch;
      if (epoch - 1 < (kMaxFileNumber >> kEpochFileShift)) {
        const FileNumber first((epoch - 1) << kEpochFileShift);
        if (*snapshot.next_file_number < first) {
          snapshot.next_file_number = first;
        }
      }
    }
    ManifestState state;
    if (s.ok()) {
      s = ApplyEdit(snapshot, &state);
    }
    if (s.ok()) {
      s = CheckComplete(state);
    }
    if (s.is_corruption()) {
      return Status::Corruption(key + ": " + s.message());
    }
    if (!s.ok()) {
      return s;
    }
    // The same state, with this writer: written first, it makes this writer
    // the owner.
    const uint64_t number = manifests.empty() ? 1 : manifests.back() + 1;
    s = CreateObject(store, ManifestObjectKey(prefix, number),
                     EncodeManifestObject(snapshot), nullptr);
    if (s.is_already_exists()) {
      continue;  // another writer came first
    }
    if (!s.ok()) {
      return s;
    }
    // A writer that took the database over since the listing may have
    // deleted its claim of this number already, which let this claim in.
    s = CheckNoNewerManifest(store, prefix, number);
    if (s.is_fenced()) {
      continue;  // the claim is garbage, which no writer reads
    }
    if (!s.ok()) {
      return s;
    }
    writer_ = *state.writer;
    wal_start_ = *state.wal_start;
    object_manifest_ = number;
    // Confirmed: the claim is the newest manifest.
    garbage_ = std::move(snapshot.garbage);
    unconfirmed_garbage_.clear();
    return Install(&state);
  }
  return Status::IOError(ManifestObjectDir(prefix) +
                         ": other writers keep taking the database over");
}

Status VersionSet::Follow(const VersionEdit& snapshot) {
  ManifestState state;
  Status s = ApplyEdit(snapshot, &state);
  if (s.ok()) {
    s = CheckComplete(state);
  }
  if (!s.ok()) {
    return s;
  }
  UseExternalTables(state);
  std::map<FileNumber, std::shared_ptr<TableFile>> open;
  if (current_) {
    for (const auto& files : current_->files) {
      for (const auto& f : files) {
        open.emplace(f->meta().number, f);
      }
    }
  }
  auto version = std::make_shared<Version>();
  std::vector<TableToOpen> to_open;
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& [number, meta] : state.files[level]) {
      const auto it = open.find(number);
      if (it != open.end() && it->second->meta().file_size == meta.file_size) {
        version->files[level].push_back(it->second);
      } else {
        to_open.push_back({level, &meta});
      }
    }
  }
  s = AddTables(to_open, {}, version.get());
  if (s.ok()) {
    s = FinishVersion(version.get());
  }
  if (!s.ok()) {
    return s;
  }
  current_ = std::move(version);
  origins_ = std::move(state.origins);
  external_ = std::move(state.external);
  table_store_id_ = state.table_store_id;
  writer_ = *state.writer;
  wal_start_ = *state.wal_start;
  last_sequence_ = *state.last_sequence;
  wal_start_sequence_ = *state.last_sequence;
  return Status::OK();
}

Status VersionSet::CheckPrefixIsFree() const {
  std::string contents;
  const std::string key = IdentityObjectKey(object_prefix_);
  Status s = object_store_->Get(key, &contents);
  if (s.ok()) {
    return Status::InvalidArgument(
        key +
        ": the prefix belongs to a database whose manifest is in a "
        "directory");
  }
  return s.is_not_found() ? Status::OK() : s;
}

Status VersionSet::Install(ManifestState* state_ptr) {
  ManifestState& state = *state_ptr;
  Status s = CheckTableStore(state);
  if (!s.ok()) {
    return s;
  }
  UseExternalTables(state);

  auto version = std::make_shared<Version>();
  std::vector<TableToOpen> to_open;
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& [number, meta] : state.files[level]) {
      to_open.push_back({level, &meta});
      MarkFileNumberUsed(number);
    }
  }
  s = AddTables(to_open, {}, version.get());
  if (s.ok()) {
    s = FinishVersion(version.get());
  }
  if (!s.ok()) {
    return s;
  }

  current_ = std::move(version);
  origins_ = std::move(state.origins);
  external_ = std::move(state.external);
  log_number_ = *state.log_number;
  live_logs_ = std::move(state.logs);
  last_sequence_ = *state.last_sequence;
  wal_start_sequence_ = *state.last_sequence;
  next_file_number_ =
      std::max(next_file_number_, state.next_file_number->value);
  MarkFileNumberUsed(log_number_);
  for (const auto& [number, final_size] : live_logs_) {
    MarkFileNumberUsed(number);
  }
  return Status::OK();
}

Status VersionSet::CheckTableStore(const ManifestState& state) {
  if (state.table_store_id.has_value() != (object_store_ != nullptr)) {
    return Status::InvalidArgument(
        dbname_ + (object_store_ != nullptr
                       ? ": its tables are on the disk, not in an object store"
                       : ": its tables are in an object store, which the "
                         "options do not name"));
  }
  if (object_store_ == nullptr) {
    return Status::OK();
  }
  // Under the prefix: the tables of a clone that are of its origins are not.
  bool has_tables = false;
  for (const auto& files : state.files) {
    for (const auto& [number, meta] : files) {
      has_tables = has_tables || state.external.count(number) == 0;
    }
  }
  Status s = ClaimObjectPrefix(*object_store_, object_prefix_,
                               *state.table_store_id, has_tables);
  if (s.ok()) {
    table_store_id_ = state.table_store_id;
  }
  return s;
}

Status VersionSet::AddTables(const std::vector<TableToOpen>& tables,
                             const TableIndexes& indexes, Version* v) const {
  std::vector<std::shared_ptr<TableFile>> opened(tables.size());
  std::vector<Status> statuses(tables.size());
  std::atomic<size_t> next{0};
  std::atomic<bool> failed{false};
  // The tables are taken in order, so when one fails, every table before it
  // has been taken, and its result is known in the end.
  auto open_tables = [&] {
    while (!failed.load(std::memory_order_relaxed)) {
      const size_t i = next.fetch_add(1, std::memory_order_relaxed);
      if (i >= tables.size()) {
        return;
      }
      const FileMetaData& meta = *tables[i].meta;
      const auto index = indexes.find(meta.number);
      statuses[i] = TableFile::Open(
          env_, dbname_, table_options_, *resources_, meta, &opened[i],
          index != indexes.end() ? &index->second : nullptr);
      if (!statuses[i].ok()) {
        failed.store(true, std::memory_order_relaxed);
      }
    }
  };
  // Threads pay off only where opening waits for a request.
  size_t requests = 0;
  if (resources_->table_store_env != nullptr) {
    for (const TableToOpen& table : tables) {
      requests += indexes.count(table.meta->number) == 0 ? 1 : 0;
    }
  }
  std::vector<std::thread> threads;
  threads.reserve(kMaxParallelOpens);
  while (threads.size() + 1 < std::min(requests, kMaxParallelOpens)) {
    try {
      threads.emplace_back(open_tables);
    } catch (const std::system_error&) {
      break;  // no more threads to have: fewer do the work
    }
  }
  open_tables();
  for (std::thread& thread : threads) {
    thread.join();
  }
  for (size_t i = 0; i < tables.size(); ++i) {
    if (!statuses[i].ok()) {
      return statuses[i];
    }
    v->files[tables[i].level].push_back(std::move(opened[i]));
  }
  return Status::OK();
}

Status VersionSet::FinishVersion(Version* v) const {
  std::sort(v->files[0].begin(), v->files[0].end(),
            [](const auto& a, const auto& b) {
              return a->meta().number > b->meta().number;
            });
  for (int level = 1; level < kNumLevels; ++level) {
    std::sort(v->files[level].begin(), v->files[level].end(),
              [&](const auto& a, const auto& b) {
                return icmp_.Compare(a->meta().smallest, b->meta().smallest) <
                       0;
              });
  }
  return v->CheckInvariants(icmp_.user_comparator());
}

Status VersionSet::Apply(const Version& base, const VersionEdit& edit,
                         const TableIndexes& indexes,
                         std::shared_ptr<Version>* result) const {
  auto v = std::make_shared<Version>();
  // A table that the edit deletes and adds again moves to another level:
  // it stays open.
  std::map<FileNumber, std::shared_ptr<TableFile>> removed_files;
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : base.files[level]) {
      if (edit.deleted_files.count({level, f->meta().number}) == 0) {
        v->files[level].push_back(f);
      } else {
        removed_files.emplace(f->meta().number, f);
      }
    }
  }
  if (removed_files.size() != edit.deleted_files.size()) {
    return Status::InvalidArgument("edit deletes a file that is not live");
  }
  std::vector<TableToOpen> to_open;
  for (const auto& [level, meta] : edit.new_files) {
    const auto moved = removed_files.find(meta.number);
    if (moved != removed_files.end() &&
        moved->second->meta().file_size == meta.file_size) {
      v->files[level].push_back(moved->second);
    } else {
      to_open.push_back({level, &meta});
    }
  }
  Status s = AddTables(to_open, indexes, v.get());
  if (s.ok()) {
    s = FinishVersion(v.get());
  }
  if (s.ok()) {
    *result = std::move(v);
  }
  return s;
}

Status VersionSet::StartNewManifest() {
  const FileNumber number = NewFileNumber();
  const std::string fname = ManifestFileName(dbname_, number);
  std::unique_ptr<WritableFile> file;
  Status s = env_->NewWritableFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  auto writer = std::make_unique<wal::Writer>(
      file.get(), /*sync_each_record=*/true, kManifestLimits);
  // The first record is a snapshot of the whole state.
  const VersionEdit snapshot = Snapshot(*current_, log_number_, wal_start_);
  std::string record;
  snapshot.EncodeTo(&record);
  s = writer->AddPut("", record);
  if (!s.ok()) {
    writer.reset();
    file.reset();
    env_->RemoveFile(fname).IgnoreError();
    return s;
  }
  s = WriteCurrentFile(number);
  if (!s.ok()) {
    // The manifest stays: CURRENT may already name it (the rename can
    // succeed before SyncDir fails). It holds a complete snapshot; the next
    // LogAndApply starts another manifest, and Open removes the manifests
    // that CURRENT does not name.
    return s;
  }
  manifest_file_ = std::move(file);
  manifest_log_ = std::move(writer);
  manifest_number_ = number;
  return Status::OK();
}

Status VersionSet::LogAndApply(VersionEdit* edit, const TableIndexes& indexes) {
  if (!edit->log_number) {
    edit->log_number = log_number_;
  }
  for (const auto& [level, meta] : edit->new_files) {
    MarkFileNumberUsed(meta.number);
  }
  for (const FileNumber number : edit->new_logs) {
    MarkFileNumberUsed(number);
  }
  LiveLogs logs = live_logs_;
  if (!UpdateLogs(*edit, &logs)) {
    return Status::InvalidArgument(
        "edit starts a log twice, or closes one "
        "that is not open");
  }
  std::shared_ptr<Version> v;
  Status s = Apply(*current_, *edit, indexes, &v);
  if (!s.ok()) {
    return s;
  }
  if (diskless_) {
    return WriteManifestObject(edit, std::move(v));
  }
  if (!manifest_log_) {
    s = StartNewManifest();
    if (!s.ok()) {
      return s;
    }
  }
  edit->next_file_number = FileNumber(next_file_number_);
  edit->last_sequence = last_sequence_;
  std::string record;
  edit->EncodeTo(&record);
  s = manifest_log_->AddPut("", record);
  if (!s.ok()) {
    // The manifest may now end in a partial record; start a new one next
    // time instead of appending after it.
    manifest_log_.reset();
    manifest_file_.reset();
    return s;
  }
  current_ = std::move(v);
  log_number_ = *edit->log_number;
  live_logs_ = std::move(logs);
  return Status::OK();
}

VersionEdit VersionSet::Snapshot(const Version& v, FileNumber log_number,
                                 uint64_t wal_start,
                                 const std::vector<GarbageEntry>& added) const {
  VersionEdit snapshot;
  snapshot.comparator_name = icmp_.user_comparator()->Name();
  snapshot.table_store_id = table_store_id_;
  snapshot.log_number = log_number;
  snapshot.next_file_number = FileNumber(next_file_number_);
  snapshot.last_sequence = last_sequence_;
  for (int level = 0; level < kNumLevels; ++level) {
    for (const auto& f : v.files[level]) {
      snapshot.AddFile(level, f->meta());
    }
  }
  for (const auto& [log, final_size] : live_logs_) {
    snapshot.new_logs.push_back(log);
    if (final_size) {
      snapshot.closed_logs.emplace_back(log, *final_size);
    }
  }
  if (diskless_) {
    snapshot.writer = writer_;
    snapshot.wal_start = wal_start;
    snapshot.garbage = garbage_;
    for (const auto& [manifest, entry] : unconfirmed_garbage_) {
      snapshot.garbage.push_back(entry);
    }
    snapshot.garbage.insert(snapshot.garbage.end(), added.begin(), added.end());
    for (const auto& [id, origin] : origins_) {
      snapshot.origins.push_back(origin);
    }
    for (const auto& [number, table] : external_) {
      snapshot.external_tables.push_back(table);
    }
  }
  return snapshot;
}

// In an object store every manifest is a snapshot of the whole state, and
// the next number is written in kIfAbsent mode: if it exists, another writer
// has taken the database over since this one wrote the last.
Status VersionSet::WriteManifestObject(VersionEdit* edit,
                                       std::shared_ptr<Version> v) {
  if (edit->wal_start && !edit->last_sequence) {
    return Status::InvalidArgument(
        "an edit that moves the WAL start names the last write below it");
  }
  const uint64_t wal_start = edit->wal_start.value_or(wal_start_);
  // What a replay of the WAL from its start numbers its writes after.
  const SequenceNumber wal_start_sequence =
      edit->wal_start ? *edit->last_sequence : wal_start_sequence_;
  edit->next_file_number = FileNumber(next_file_number_);
  edit->last_sequence = last_sequence_;
  const uint64_t number = object_manifest_ + 1;
  const std::string key = ManifestObjectKey(object_prefix_, number);
  // What this manifest makes garbage.
  const uint64_t now = WallClockMs();
  std::vector<GarbageEntry> added;
  added.push_back(GarbageEntry{GarbageKind::kManifest, object_manifest_,
                               object_manifest_, now});
  for (const auto& [level, file] : edit->deleted_files) {
    const FileNumber table = file;  // clang < 16 captures no binding
    const bool moved =
        std::any_of(edit->new_files.begin(), edit->new_files.end(),
                    [table](const auto& added_file) {
                      return added_file.second.number == table;
                    });
    if (!moved) {
      added.push_back(
          GarbageEntry{GarbageKind::kTable, file.value, file.value, now});
    }
  }
  if (wal_start > wal_start_) {
    added.push_back(
        GarbageEntry{GarbageKind::kWal, wal_start_, wal_start - 1, now});
  }
  VersionEdit snapshot = Snapshot(*v, log_number_, wal_start, added);
  snapshot.last_sequence = wal_start_sequence;
  Status s = CreateObject(*object_store_, key, EncodeManifestObject(snapshot),
                          nullptr);
  if (s.is_already_exists()) {
    return Status::Fenced(key +
                          ": written by another writer, which has taken the "
                          "database over");
  }
  if (!s.ok()) {
    return s;
  }
  for (const GarbageEntry& entry : added) {
    unconfirmed_garbage_.emplace_back(number, entry);
  }
  object_manifest_ = number;
  current_ = std::move(v);
  wal_start_ = wal_start;
  wal_start_sequence_ = wal_start_sequence;
  return Status::OK();
}

void VersionSet::ConfirmGarbage(uint64_t manifest) {
  auto it = unconfirmed_garbage_.begin();
  for (; it != unconfirmed_garbage_.end() && it->first <= manifest; ++it) {
    garbage_.push_back(it->second);
  }
  unconfirmed_garbage_.erase(unconfirmed_garbage_.begin(), it);
}

void VersionSet::RenewTableGarbage(const std::set<uint64_t>& tables,
                                   uint64_t now_ms) {
  const auto renew = [&](GarbageEntry& entry) {
    if (entry.kind == GarbageKind::kTable && tables.count(entry.first) > 0) {
      entry.since_ms = std::max(entry.since_ms, now_ms);
    }
  };
  for (GarbageEntry& entry : garbage_) {
    renew(entry);
  }
  for (auto& unconfirmed : unconfirmed_garbage_) {
    renew(unconfirmed.second);
  }
}

VersionEdit VersionSet::CheckpointState() const {
  VersionEdit state = Snapshot(*current_, log_number_, wal_start_);
  state.garbage.clear();
  state.last_sequence = wal_start_sequence_;
  // Of the external tables and origins, the ones of its tables only.
  std::set<FileNumber> live;
  for (const auto& [level, meta] : state.new_files) {
    live.insert(meta.number);
  }
  std::set<uint32_t> used;
  std::erase_if(state.external_tables, [&](const ExternalTable& table) {
    if (live.count(table.number) == 0) {
      return true;
    }
    used.insert(table.origin);
    return false;
  });
  std::erase_if(state.origins, [&](const Origin& origin) {
    return used.count(origin.id) == 0;
  });
  return state;
}

}  // namespace lsm
