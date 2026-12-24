// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "db/builder.h"

#include <memory>

#include "db/filename.h"
#include "memtable/memtable.h"
#include "sstable/table.h"
#include "sstable/table_builder.h"

namespace lsm {

Status WriteFileAtomically(Env& env, const std::string& dbname,
                           FileNumber number, const std::string& final_name,
                           const FileWriteFn& write,
                           const FileVerifyFn& verify) {
  if (env.FileExists(final_name)) {
    return Status::InvalidArgument("file already exists: " + final_name);
  }
  const std::string tmp_name = TempFileName(dbname, number);
  std::unique_ptr<WritableFile> file;
  Status s = env.NewWritableFile(tmp_name, &file);
  if (!s.ok()) {
    return s;
  }
  uint64_t size = 0;
  s = write(file.get(), &size);
  if (s.ok()) {
    s = file->Sync();
  }
  if (s.ok()) {
    s = file->Close();
  }
  file.reset();
  if (s.ok()) {
    s = verify(tmp_name, size);
  }
  if (!s.ok()) {
    env.RemoveFile(tmp_name).IgnoreError();  // best effort; s is the error
    return s;
  }
  s = env.RenameFile(tmp_name, final_name);
  if (s.ok()) {
    s = env.SyncDir(dbname);
  }
  if (!s.ok()) {
    // The rename may or may not have happened; remove both names.
    env.RemoveFile(tmp_name).IgnoreError();
    env.RemoveFile(final_name).IgnoreError();
  }
  return s;
}

Status VerifyTableFile(Env& env, const std::string& fname,
                       const TableOptions& table_options, uint64_t file_size,
                       const FileMetaData& expected, TableIndexes* indexes) {
  std::unique_ptr<RandomAccessFile> file;
  Status s = env.NewRandomAccessFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  std::shared_ptr<Table> table;
  s = Table::Open(table_options, std::move(file), file_size, nullptr, &table);
  if (!s.ok()) {
    return s;
  }
  uint64_t count = 0;
  std::string first;
  std::string last;
  auto it = table->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    const std::string_view key = it->key();
    if (count == 0) {
      first.assign(key.data(), key.size());
    } else if (table_options.comparator->Compare(last, key) >= 0) {
      return Status::Corruption("table keys are not in increasing order");
    }
    last.assign(key.data(), key.size());
    if (!table->KeyMayMatch(key)) {
      return Status::Corruption("filter rejects a key stored in the table");
    }
    ++count;
  }
  if (!it->status().ok()) {
    return it->status();
  }
  if (count != expected.num_entries) {
    return Status::Corruption("table has wrong number of entries");
  }
  if (count > 0 && (first != expected.smallest || last != expected.largest)) {
    return Status::Corruption("table key range differs from its metadata");
  }
  if (indexes != nullptr) {
    indexes->insert_or_assign(expected.number, table->index());
  }
  return Status::OK();
}

Status BuildTable(Env& env, const std::string& dbname,
                  const TableOptions& table_options, Iterator* iter,
                  FileNumber number, std::optional<FileMetaData>* meta,
                  TableIndexes* indexes) {
  meta->reset();
  iter->SeekToFirst();
  if (!iter->Valid()) {
    return iter->status();  // nothing to write
  }

  FileMetaData result;
  result.number = number;
  auto write = [&](WritableFile* file, uint64_t* size) -> Status {
    TableBuilder builder(table_options, file);
    Status s;
    result.smallest.assign(iter->key().data(), iter->key().size());
    for (; iter->Valid(); iter->Next()) {
      const std::string_view key = iter->key();
      ParsedInternalKey parsed;
      if (!ParseInternalKey(key, &parsed)) {
        s = Status::Corruption("table input contains a malformed internal key");
        break;
      }
      builder.Add(key, iter->value());
      if (!builder.status().ok()) {
        break;
      }
      result.largest.assign(key.data(), key.size());
    }
    if (s.ok()) {
      s = iter->status();
    }
    if (!s.ok()) {
      builder.Abandon();
      return s;
    }
    s = builder.Finish();
    result.num_entries = builder.NumEntries();
    result.file_size = builder.FileSize();
    *size = result.file_size;
    return s;
  };
  auto verify = [&](const std::string& fname, uint64_t size) {
    return VerifyTableFile(env, fname, table_options, size, result, indexes);
  };
  Status s = WriteFileAtomically(env, dbname, number,
                                 TableFileName(dbname, number), write, verify);
  if (s.ok()) {
    *meta = std::move(result);
  }
  return s;
}

Status FlushMemTable(Env& env, const std::string& dbname,
                     const Options& options, const MemTable& mem,
                     FileNumber number, std::optional<FileMetaData>* meta,
                     TableIndexes* indexes) {
  auto iter = mem.NewIterator();
  return BuildTable(
      env, dbname, TableOptions::ForEngine(options, &mem.internal_comparator()),
      iter.get(), number, meta, indexes);
}

}  // namespace lsm
