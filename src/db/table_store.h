// Tables in an object store (Options::object_store; docs/OBJECT_STORE.md,
// phase 3).
//
// The engine reaches all of its files through one Env. With an object store
// that Env is a table store Env: it passes every call to the Env of the
// options, except the calls on the tables of the database, which it maps to
// objects under the prefix:
//
//   <dbname>/000123.sst  <->  <prefix>sst/000123.sst
//
//   RenameFile(<dbname>/000123.tmp, <dbname>/000123.sst)
//                         uploads the local file in kIfAbsent mode, then
//                         removes it; a table that exists is not replaced
//                         (AlreadyExists)
//   NewRandomAccessFile   a file that reads ranges of the object. Opening it
//                         makes no request, so a missing object shows up as
//                         Corruption at the first read; the engine asks for
//                         the size first (TableFile::Open)
//   GetFileSize           GetSize
//   FileExists            GetSize succeeds
//   RemoveFile            Delete: OK also for a missing object
//   GetChildren(<dbname>) the files of the directory and the tables of the
//                         prefix
//
// A table is never written in place: NewWritableFile and NewAppendableFile
// on a table, NewSequentialFile on a table and a rename from a table fail
// with NotSupported. Everything else, among it the .tmp file that becomes a
// table, stays in the directory.
//
// <prefix>IDENTITY holds the id of the database that owns the prefix, which
// the manifest records as well (VersionEdit::table_store_id). Without it, two
// databases given one prefix would delete each other's tables, as files that
// their manifests do not name.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "format/dbformat.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm {

// Checks Options::object_prefix: empty or ending in "/", and short enough
// that every key of the database is a valid key. InvalidArgument otherwise.
Status CheckObjectPrefix(const std::string& prefix);

std::string TableObjectKey(const std::string& prefix, FileNumber number);
std::string IdentityObjectKey(const std::string& prefix);

// The tables of a clone that are another database's (docs/OBJECT_STORE.md
// 8.4): their keys, by their numbers in the clone. Thread-safe; the key of a
// number never changes once set.
class ExternalTableKeys {
 public:
  void Set(FileNumber number, const std::string& key);
  std::optional<std::string> Find(FileNumber number) const;

 private:
  mutable std::mutex mu_;
  std::map<FileNumber, std::string> keys_;
};

// An Env for the database in directory dbname, as described above. A table
// that external names is read at its key there, and never removed
// (NotSupported). base, store and external (if not null) must outlive it.
std::unique_ptr<Env> NewTableStoreEnv(
    Env* base, const std::string& dbname, ObjectStore* store,
    const std::string& prefix, const ExternalTableKeys* external = nullptr);

// A new random id of a database: 32 lowercase hexadecimal digits.
std::string NewDatabaseId();

// Makes sure that the prefix belongs to the database with this id, i.e. that
// <prefix>IDENTITY holds the id:
//  * it does: OK;
//  * it holds anything else: InvalidArgument, the prefix belongs to another
//    database;
//  * it is missing and the database has no tables: writes it in kIfAbsent
//    mode. That completes the creation of a database (VersionSet::Recover),
//    also one whose earlier attempt failed, or lost its answer, here. But
//    if the prefix holds tables, which no database owns then, and Open would
//    delete, InvalidArgument;
//  * it is missing and the database has tables: Corruption.
Status ClaimObjectPrefix(ObjectStore& store, const std::string& prefix,
                         const std::string& id, bool has_tables);

}  // namespace lsm
