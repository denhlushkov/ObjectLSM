#include "db/recovery.h"

#include <algorithm>
#include <memory>

#include "db/filename.h"
#include "db/object_log.h"
#include "db/write_batch_internal.h"
#include "memtable/memtable.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"

namespace lsm {

Status ChooseLogs(const std::vector<std::string>& names, FileNumber log_number,
                  const LiveLogs& live_logs, std::vector<ReplayedLog>* logs) {
  logs->clear();
  const bool older_version = live_logs.empty() && log_number != FileNumber(0);
  for (const std::string& name : names) {
    FileNumber number;
    FileType type;
    if (!ParseFileName(name, &number, &type) || type != FileType::kWalFile ||
        number < log_number) {
      continue;
    }
    const auto it = live_logs.find(number);
    if (it != live_logs.end()) {
      logs->push_back({number, it->second, /*unnamed=*/false});
    } else {
      logs->push_back({number, std::nullopt, /*unnamed=*/!older_version});
    }
  }
  std::sort(logs->begin(), logs->end(),
            [](const auto& a, const auto& b) { return a.number < b.number; });
  for (const auto& [number, final_size] : live_logs) {
    const bool found =
        std::any_of(logs->begin(), logs->end(),
                    [n = number](const auto& log) { return log.number == n; });
    if (!found) {
      return Status::Corruption("missing WAL file " +
                                WalFileName("", number).substr(1) +
                                ", which the manifest names");
    }
  }
  return Status::OK();
}

namespace {

class LogReplay {
 public:
  LogReplay(Env& env, const std::string& dbname, const Options& options,
            const InternalKeyComparator& icmp,
            const std::function<FileNumber()>& new_file_number,
            ReplayResult* result)
      : env_(env),
        dbname_(dbname),
        options_(options),
        icmp_(icmp),
        new_file_number_(new_file_number),
        result_(*result) {}

  Status Replay(const ReplayedLog& log) {
    const std::string fname = WalFileName(dbname_, log.number);
    if (log.final_size) {
      uint64_t size = 0;
      Status s = env_.GetFileSize(fname, &size);
      if (!s.ok()) {
        return s;
      }
      if (size != *log.final_size) {
        return Status::Corruption(
            fname + ": has " + std::to_string(size) + " bytes, and had " +
            std::to_string(*log.final_size) + " when it was closed");
      }
    }
    std::unique_ptr<SequentialFile> file;
    Status s = env_.NewSequentialFile(fname, &file);
    if (!s.ok()) {
      return s;
    }
    uint64_t records = 0;
    return ReplayReader(
        file.get(), fname, log.unnamed,
        log.final_size ? ": is cut short, although it was closed" : nullptr,
        &records);
  }

  // A log that is whole by construction, e.g. the log of a WAL object: a
  // record cut short is damage, as in a closed log.
  Status ReplayWhole(const std::string& name, std::string_view log,
                     uint64_t* records) {
    auto file = NewStringSequentialFile(log);
    return ReplayReader(file.get(), name, /*unnamed=*/false, ": is cut short",
                        records);
  }

  // Writes the MemTable, if any, into a Level-0 table.
  Status Flush() {
    if (!mem_) {
      return Status::OK();
    }
    std::optional<FileMetaData> meta;
    Status s = FlushMemTable(env_, dbname_, options_, *mem_, new_file_number_(),
                             &meta, &result_.indexes);
    if (s.ok() && meta) {
      result_.tables.push_back(std::move(*meta));
    }
    mem_.reset();
    return s;
  }

 private:
  // Replays every record of file, the log `name`. cut_short: the message
  // of Corruption for a log that ends in a torn tail, or null if that tail
  // is the trace of a crash.
  Status ReplayReader(SequentialFile* file, const std::string& name,
                      bool unnamed, const char* cut_short, uint64_t* records) {
    *records = 0;
    wal::Reader reader(file);
    wal::Record record;
    while (reader.ReadRecord(&record)) {
      if (unnamed) {
        return Status::Corruption(
            name +
            ": holds writes, but the manifest "
            "does not name it: the manifest is cut short");
      }
      if (!torn_log_.empty()) {
        return Status::Corruption(torn_log_ + ": is cut short, but " + name +
                                  " holds later writes");
      }
      Status s = AddRecord(record);
      if (!s.ok()) {
        return s;
      }
      ++*records;
    }
    if (reader.status().is_corruption()) {
      // A damaged record before the end: the records after it cannot be
      // trusted to be the next writes.
      return Status::Corruption(name + ": " + reader.status().message());
    }
    if (!reader.status().ok()) {
      return reader.status();
    }
    if (reader.end() == wal::LogEnd::kTornTail) {
      if (cut_short != nullptr) {
        return Status::Corruption(name + cut_short);
      }
      torn_log_ = name;
    }
    return Status::OK();
  }

  // A record holds one write, or a batch of them (the reader checked that its
  // value decodes). A batch goes into one MemTable: the record is applied
  // whole, and a table is cut only between records.
  Status AddRecord(const wal::Record& record) {
    const bool batch = record.type == wal::RecordType::kBatch;
    const uint64_t count = batch ? wal::BatchCount(record.value) : 1;
    if (count > kMaxSequenceNumber - result_.last_sequence) {
      return Status::Corruption("sequence numbers exhausted during replay");
    }
    if (!mem_) {
      mem_ = MemTable::Create(icmp_);
    }
    const SequenceNumber first = result_.last_sequence + 1;
    Status s = batch ? InsertBatch(record.value, first, *mem_)
                     : mem_->Add(first, wal::ToValueType(record.type),
                                 record.key, record.value);
    if (!s.ok()) {
      return s;
    }
    result_.last_sequence += count;
    return mem_->ShouldFlush(options_.write_buffer_size) ? Flush()
                                                         : Status::OK();
  }

  Env& env_;
  const std::string& dbname_;
  const Options& options_;
  const InternalKeyComparator& icmp_;
  const std::function<FileNumber()>& new_file_number_;
  ReplayResult& result_;
  std::shared_ptr<MemTable> mem_;  // replayed writes that are not flushed yet
  std::string torn_log_;           // the log that ended in a torn tail, if any
};

// After a failed replay: removes the tables it wrote.
void RemoveTables(Env& env, const std::string& dbname, ReplayResult* result) {
  for (const FileMetaData& meta : result->tables) {
    env.RemoveFile(TableFileName(dbname, meta.number)).IgnoreError();
  }
  result->tables.clear();
}

}  // namespace

Status ReplayLogs(Env& env, const std::string& dbname, const Options& options,
                  const InternalKeyComparator& icmp,
                  const std::vector<ReplayedLog>& logs,
                  SequenceNumber last_sequence,
                  const std::function<FileNumber()>& new_file_number,
                  ReplayResult* result) {
  *result = ReplayResult();
  result->last_sequence = last_sequence;
  LogReplay replay(env, dbname, options, icmp, new_file_number, result);
  Status s;
  for (const ReplayedLog& log : logs) {
    s = replay.Replay(log);
    if (!s.ok()) {
      break;
    }
  }
  if (s.ok()) {
    s = replay.Flush();
  }
  if (!s.ok()) {
    RemoveTables(env, dbname, result);
  }
  return s;
}

namespace {

// Tries to take a number above every WAL object of a database: at most this
// many objects that other writers wrote meanwhile are replayed.
constexpr int kMaxFenceAttempts = 1000;

class WalObjectReplay {
 public:
  WalObjectReplay(ObjectStore& store, const std::string& prefix,
                  const WriterTag& writer, LogReplay& replay,
                  WalObjectsReplayed* replayed)
      : store_(store),
        prefix_(prefix),
        writer_(writer),
        replay_(replay),
        replayed_(*replayed) {}

  Status Replay(uint64_t wal_start) {
    std::vector<uint64_t> ids;
    Status s =
        ListLogObjects(store_, WalObjectDir(prefix_), wal_start - 1, &ids);
    if (!s.ok()) {
      return s;
    }
    uint64_t next = wal_start;
    for (const uint64_t id : ids) {
      if (id != next) {
        return Status::Corruption(WalObjectKey(prefix_, next) +
                                  ": missing, but " +
                                  WalObjectKey(prefix_, id) + " exists");
      }
      std::string data;
      s = store_.Get(WalObjectKey(prefix_, id), &data);
      if (s.is_not_found()) {
        return Status::Corruption(WalObjectKey(prefix_, id) +
                                  ": listed, but missing");
      }
      if (s.ok()) {
        s = ReplayObject(id, data);
      }
      if (!s.ok()) {
        return s;
      }
      ++next;
    }
    const std::string fence = EncodeWalObject(writer_, EmptyLog());
    for (int attempt = 0; attempt < kMaxFenceAttempts; ++attempt, ++next) {
      std::string existing;
      s = CreateObject(store_, WalObjectKey(prefix_, next), fence, &existing);
      if (s.ok()) {
        replayed_.fence = next;
        return s;
      }
      if (!s.is_already_exists()) {
        return s;
      }
      // Written after the listing by a writer before this one.
      s = ReplayObject(next, existing);
      if (!s.ok()) {
        return s;
      }
    }
    return Status::IOError(WalObjectDir(prefix_) +
                           ": other writers keep writing WAL objects");
  }

 private:
  Status ReplayObject(uint64_t id, const std::string& data) {
    const std::string key = WalObjectKey(prefix_, id);
    WalObject object;
    Status s = DecodeWalObject(data, &object);
    if (s.is_corruption()) {
      return Status::Corruption(key + ": " + s.message());
    }
    if (!s.ok()) {
      return s;
    }
    if (object.writer.epoch > writer_.epoch) {
      return Status::Fenced(key + ": written by the writer of epoch " +
                            std::to_string(object.writer.epoch) +
                            ", which has taken the database over");
    }
    if (object.writer.epoch == writer_.epoch ||
        object.writer.epoch < last_epoch_) {
      return Status::Corruption(key + ": of epoch " +
                                std::to_string(object.writer.epoch) +
                                ", out of order");
    }
    last_epoch_ = object.writer.epoch;
    uint64_t records = 0;
    s = replay_.ReplayWhole(key, object.log, &records);
    if (s.ok() && records > 0) {
      replayed_.data_objects.push_back(id);
    }
    return s;
  }

  ObjectStore& store_;
  const std::string& prefix_;
  const WriterTag& writer_;
  LogReplay& replay_;
  WalObjectsReplayed& replayed_;
  uint64_t last_epoch_ = 0;
};

}  // namespace

Status ReplayWalObjects(ObjectStore& store, const std::string& prefix,
                        uint64_t wal_start, const WriterTag& writer, Env& env,
                        const std::string& dbname, const Options& options,
                        const InternalKeyComparator& icmp,
                        SequenceNumber last_sequence,
                        const std::function<FileNumber()>& new_file_number,
                        ReplayResult* result, WalObjectsReplayed* replayed) {
  *result = ReplayResult();
  *replayed = WalObjectsReplayed();
  result->last_sequence = last_sequence;
  LogReplay replay(env, dbname, options, icmp, new_file_number, result);
  WalObjectReplay objects(store, prefix, writer, replay, replayed);
  Status s = objects.Replay(wal_start);
  if (s.ok()) {
    s = replay.Flush();
  }
  if (!s.ok()) {
    RemoveTables(env, dbname, result);
  }
  return s;
}

}  // namespace lsm
