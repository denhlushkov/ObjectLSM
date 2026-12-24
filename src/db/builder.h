// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Writing SSTables: the flush of a MemTable into a Level-0 table (design
// doc, section 3.1) and the output files of a compaction.
//
// Two separate jobs:
//  * WriteFileAtomically owns the order of operations that publishes a file
//    (write .tmp, sync, close, verify, rename, sync the directory);
//  * VerifyTableFile checks a written table against what the writer
//    expected (derived state against its source).
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "format/dbformat.h"
#include "lsm/env.h"
#include "lsm/iterator.h"
#include "lsm/options.h"
#include "lsm/status.h"
#include "sstable/table.h"
#include "sstable/table_options.h"

namespace lsm {

class MemTable;

struct FileMetaData {
  FileNumber number;
  uint64_t file_size = 0;
  uint64_t num_entries = 0;
  std::string smallest;  // smallest internal key in the file
  std::string largest;   // largest internal key in the file
};

// The index and filter of tables that were just written and checked, by
// number: with an object store they save the requests that would read them
// back (VersionSet::LogAndApply).
using TableIndexes = std::map<FileNumber, TableIndex>;

// Publishes file `number` of directory dbname:
//   1. write = the caller's function, writing into <number>.tmp;
//   2. Sync and Close the file;
//   3. verify = the caller's check of the closed .tmp file (its size given);
//   4. rename <number>.tmp to final_name;
//   5. SyncDir(dbname), so the rename survives a power loss.
// A failure before step 4 removes the .tmp file. A failure of step 4 or 5
// removes final_name as well, so an error never leaves a file behind that
// the caller does not know about. Refuses (InvalidArgument) to replace an
// existing final_name: file numbers must not be reused.
using FileWriteFn = std::function<Status(WritableFile* file, uint64_t* size)>;
using FileVerifyFn =
    std::function<Status(const std::string& fname, uint64_t size)>;
Status WriteFileAtomically(Env& env, const std::string& dbname,
                           FileNumber number, const std::string& final_name,
                           const FileWriteFn& write,
                           const FileVerifyFn& verify);

// Re-opens the table file and checks it against expected: it opens with
// table_options, every entry is read back without error, the keys strictly
// increase, the number of entries equals expected.num_entries, the first and
// last keys equal expected.smallest and expected.largest, and the Bloom
// filter accepts every stored key. Corruption names the first mismatch. If
// OK, the index and filter that it read go to *indexes, unless that is null.
Status VerifyTableFile(Env& env, const std::string& fname,
                       const TableOptions& table_options, uint64_t file_size,
                       const FileMetaData& expected,
                       TableIndexes* indexes = nullptr);

// Writes every entry of iter (well-formed internal keys in increasing
// order) to the table file `number` in dbname, through WriteFileAtomically
// and VerifyTableFile. *meta is nullopt when iter is empty (nothing is
// written). On failure *meta is nullopt, no file is left behind and the
// caller's data (e.g. the MemTable) is untouched. indexes: as for
// VerifyTableFile.
Status BuildTable(Env& env, const std::string& dbname,
                  const TableOptions& table_options, Iterator* iter,
                  FileNumber number, std::optional<FileMetaData>* meta,
                  TableIndexes* indexes = nullptr);

// Flushes a MemTable: BuildTable over its entries with the engine's table
// options (TableOptions::ForEngine with the MemTable's comparator).
Status FlushMemTable(Env& env, const std::string& dbname,
                     const Options& options, const MemTable& mem,
                     FileNumber number, std::optional<FileMetaData>* meta,
                     TableIndexes* indexes = nullptr);

}  // namespace lsm
