#include "db/recovery.h"

#include <algorithm>
#include <memory>

#include "db/filename.h"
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
    wal::Reader reader(file.get());
    wal::Record record;
    while (reader.ReadRecord(&record)) {
      if (log.unnamed) {
        return Status::Corruption(
            fname +
            ": holds writes, but the manifest "
            "does not name it: the manifest is cut short");
      }
      if (!torn_log_.empty()) {
        return Status::Corruption(torn_log_ + ": is cut short, but " + fname +
                                  " holds later writes");
      }
      s = AddRecord(record);
      if (!s.ok()) {
        return s;
      }
    }
    if (reader.status().is_corruption()) {
      // A damaged record before the end: the records after it cannot be
      // trusted to be the next writes.
      return Status::Corruption(fname + ": " + reader.status().message());
    }
    if (!reader.status().ok()) {
      return reader.status();
    }
    if (reader.end() == wal::LogEnd::kTornTail) {
      if (log.final_size) {
        return Status::Corruption(fname +
                                  ": is cut short, although it was "
                                  "closed");
      }
      torn_log_ = fname;
    }
    return Status::OK();
  }

  // Writes the MemTable, if any, into a Level-0 table.
  Status Flush() {
    if (!mem_) {
      return Status::OK();
    }
    std::optional<FileMetaData> meta;
    Status s = FlushMemTable(env_, dbname_, options_, *mem_, new_file_number_(),
                             &meta);
    if (s.ok() && meta) {
      result_.tables.push_back(std::move(*meta));
    }
    mem_.reset();
    return s;
  }

 private:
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
    for (const FileMetaData& meta : result->tables) {
      env.RemoveFile(TableFileName(dbname, meta.number)).IgnoreError();
    }
    result->tables.clear();
  }
  return s;
}

}  // namespace lsm
