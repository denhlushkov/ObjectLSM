#include "compaction/compaction.h"

#include <cassert>

#include "compaction/merging_iterator.h"
#include "db/filename.h"
#include "db/level_iterator.h"
#include "sstable/table_builder.h"

namespace lsm {

std::optional<CompactionInputs> PickCompaction(const Version& version,
                                               const Comparator* ucmp,
                                               int trigger, bool force) {
  const auto& l0 = version.files[0];
  if (l0.empty() || (!force && static_cast<int>(l0.size()) < trigger)) {
    return std::nullopt;
  }
  CompactionInputs inputs;
  inputs.level0 = l0;
  // User key range covered by Level 0.
  std::string_view smallest = l0.front()->smallest_user_key();
  std::string_view largest = l0.front()->largest_user_key();
  for (const auto& f : l0) {
    if (ucmp->Compare(f->smallest_user_key(), smallest) < 0) {
      smallest = f->smallest_user_key();
    }
    if (ucmp->Compare(f->largest_user_key(), largest) > 0) {
      largest = f->largest_user_key();
    }
  }
  for (const auto& f : version.files[1]) {
    const bool disjoint = ucmp->Compare(f->largest_user_key(), smallest) < 0 ||
                          ucmp->Compare(f->smallest_user_key(), largest) > 0;
    if (!disjoint) {
      inputs.level1.push_back(f);
    }
  }
  return inputs;
}

namespace {

class CompactionIterator final : public Iterator {
 public:
  CompactionIterator(std::unique_ptr<Iterator> input, const Comparator* ucmp,
                     CompactionStats* stats)
      : input_(std::move(input)), ucmp_(ucmp), stats_(stats) {}

  bool Valid() const override { return valid_; }
  void SeekToFirst() override {
    has_prev_ = false;
    input_->SeekToFirst();
    FindNextKept();
  }
  void Seek(std::string_view target) override {
    has_prev_ = false;
    input_->Seek(target);
    FindNextKept();
  }
  void Next() override {
    assert(Valid());
    input_->Next();
    FindNextKept();
  }
  std::string_view key() const override {
    assert(Valid());
    return input_->key();
  }
  std::string_view value() const override {
    assert(Valid());
    return input_->value();
  }
  Status status() const override { return status_; }

 private:
  // Advances input_ to the next entry to keep. After an error there is none,
  // wherever input_ stands (sticky errors, lsm/iterator.h).
  void FindNextKept() {
    valid_ = false;
    if (!status_.ok()) {
      return;
    }
    while (input_->Valid()) {
      ParsedInternalKey parsed;
      if (!ParseInternalKey(input_->key(), &parsed)) {
        status_ = Status::Corruption("compaction input has a malformed key");
        return;
      }
      ++stats_->entries_in;
      const bool older_version =
          has_prev_ && ucmp_->Compare(parsed.user_key, prev_user_key_) == 0;
      if (!older_version) {
        prev_user_key_.assign(parsed.user_key.data(), parsed.user_key.size());
        has_prev_ = true;
        if (parsed.type == kTypeValue) {
          valid_ = true;  // the newest version, and it is a value: keep it
          return;
        }
        // The newest version is a tombstone: nothing older survives below
        // the last level, so the tombstone itself goes too.
      }
      ++stats_->entries_dropped;
      input_->Next();
    }
    status_ = input_->status();
  }

  std::unique_ptr<Iterator> input_;
  const Comparator* const ucmp_;
  CompactionStats* const stats_;
  bool valid_ = false;
  bool has_prev_ = false;
  std::string prev_user_key_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewCompactionIterator(std::unique_ptr<Iterator> input,
                                                const Comparator* ucmp,
                                                CompactionStats* stats) {
  return std::make_unique<CompactionIterator>(std::move(input), ucmp, stats);
}

Status RunCompaction(Env& env, const std::string& dbname,
                     const TableOptions& table_options, const Comparator* ucmp,
                     const CompactionInputs& inputs, size_t target_file_size,
                     const std::function<FileNumber()>& new_file_number,
                     CompactionResult* result) {
  *result = CompactionResult();
  // Newest source first: Level 0 newest to oldest, then Level 1.
  std::vector<std::unique_ptr<Iterator>> children;
  for (const auto& f : inputs.level0) {
    children.push_back(f->table().NewIterator());
  }
  children.push_back(
      NewLevelIterator(&inputs.level1, table_options.comparator));
  auto iter = NewCompactionIterator(
      NewMergingIterator(table_options.comparator, std::move(children)), ucmp,
      &result->stats);

  Status s;
  iter->SeekToFirst();
  while (s.ok() && iter->Valid()) {
    FileMetaData meta;
    meta.number = new_file_number();
    auto write = [&](WritableFile* file, uint64_t* size) -> Status {
      TableBuilder builder(table_options, file);
      meta.smallest.assign(iter->key().data(), iter->key().size());
      while (iter->Valid()) {
        builder.Add(iter->key(), iter->value());
        if (!builder.status().ok()) {
          break;
        }
        meta.largest.assign(iter->key().data(), iter->key().size());
        iter->Next();
        if (builder.FileSize() >= target_file_size) {
          break;  // each user key appears once, so any boundary is fine
        }
      }
      Status ws = builder.status();
      if (ws.ok()) {
        ws = iter->status();
      }
      if (!ws.ok()) {
        builder.Abandon();
        return ws;
      }
      ws = builder.Finish();
      meta.num_entries = builder.NumEntries();
      meta.file_size = builder.FileSize();
      *size = meta.file_size;
      return ws;
    };
    auto verify = [&](const std::string& fname, uint64_t size) {
      return VerifyTableFile(env, fname, table_options, size, meta);
    };
    s = WriteFileAtomically(env, dbname, meta.number,
                            TableFileName(dbname, meta.number), write, verify);
    if (s.ok()) {
      result->outputs.push_back(std::move(meta));
    }
  }
  if (s.ok()) {
    s = iter->status();
  }
  if (!s.ok()) {
    for (const auto& out : result->outputs) {
      env.RemoveFile(TableFileName(dbname, out.number)).IgnoreError();
    }
    result->outputs.clear();
  }
  return s;
}

}  // namespace lsm
