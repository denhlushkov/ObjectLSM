// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// F-02 end to end: StorageEngine::Open replaying an arbitrary WAL file.
//
// Oracle, with the decoder of wal_model.h as the reference: if the log is
// damaged, Open fails with Corruption, and with NotSupported if it has
// another format version; otherwise Open succeeds, the engine holds exactly
// the records of the log (applied in order), and it still holds them after
// another Close and Open (they are in tables then).
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "fuzz_util.h"
#include "lsm/db.h"
#include "lsm/env.h"
#include "wal/log_format.h"
#include "wal_model.h"

namespace {

constexpr const char* kDb = "/db";

struct BaseDatabase {
  std::map<std::string, std::string> files;  // name -> contents
  std::string wal_name;
};

// An empty database after one session: CURRENT, a manifest and the empty
// WAL of that session.
const BaseDatabase& Base() {
  static const BaseDatabase base = [] {
    BaseDatabase b;
    auto env = lsm::NewMemEnv();
    lsm::Options options;
    options.env = env.get();
    std::unique_ptr<lsm::StorageEngine> db;
    FUZZ_CHECK(lsm::StorageEngine::Open(kDb, options, &db).ok());
    FUZZ_CHECK(db->Close().ok());
    db.reset();
    std::vector<std::string> names;
    FUZZ_CHECK(env->GetChildren(kDb, &names).ok());
    for (const auto& name : names) {
      std::string contents;
      FUZZ_CHECK(lsm::ReadFileToString(env.get(), std::string(kDb) + "/" + name,
                                       &contents)
                     .ok());
      if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
        b.wal_name = name;
      } else {
        b.files[name] = contents;
      }
    }
    FUZZ_CHECK(!b.wal_name.empty());
    return b;
  }();
  return base;
}

std::map<std::string, std::string> Contents(lsm::StorageEngine* db) {
  std::map<std::string, std::string> out;
  auto it = db->NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.emplace(std::string(it->key()), std::string(it->value()));
  }
  FUZZ_CHECK(it->status().ok());
  return out;
}

}  // namespace

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  std::string log;
  wal::EncodeFileHeader(&log);
  wal::EncodeRecord(wal::RecordType::kPut, "a", "1", &log);
  wal::EncodeRecord(wal::RecordType::kPut, "b", std::string(150, 'x'), &log);
  wal::EncodeRecord(wal::RecordType::kDelete, "a", "", &log);
  wal::EncodeRecord(wal::RecordType::kPut, "", "empty key", &log);
  std::string batch = wal::EmptyBatch();
  wal::AppendBatchEntry(wal::RecordType::kPut, "c", "3", &batch);
  wal::AppendBatchEntry(wal::RecordType::kDelete, "b", "", &batch);
  wal::AppendBatchEntry(wal::RecordType::kPut, "c", "4", &batch);
  wal::EncodeRecord(wal::RecordType::kBatch, "", batch, &log);
  return {"", log, log.substr(0, log.size() - 3)};
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  const std::string wal(reinterpret_cast<const char*>(data), size);
  const BaseDatabase& base = Base();
  auto env = NewMemEnv();
  FUZZ_CHECK(env->CreateDir(kDb).ok());
  for (const auto& [name, contents] : base.files) {
    FUZZ_CHECK(WriteStringToFile(env.get(), contents,
                                 std::string(kDb) + "/" + name, false)
                   .ok());
  }
  const std::string wal_path = std::string(kDb) + "/" + base.wal_name;
  FUZZ_CHECK(WriteStringToFile(env.get(), wal, wal_path, false).ok());

  const fuzz::WalModel model = fuzz::DecodeWal(wal);
  std::map<std::string, std::string> expected;
  for (const auto& record : model.records) {
    for (const auto& write : record.writes) {
      if (write.is_delete) {
        expected.erase(write.key);
      } else {
        expected[write.key] = write.value;
      }
    }
  }

  Options options;
  options.env = env.get();
  options.write_buffer_size = kMinWriteBufferSize;  // flushes during recovery
  std::unique_ptr<StorageEngine> db;
  const Status opened = StorageEngine::Open(kDb, options, &db);
  if (model.end == fuzz::WalModel::End::kDamaged) {
    FUZZ_CHECK(opened.is_corruption());
    return 0;
  }
  if (model.end == fuzz::WalModel::End::kOtherVersion) {
    FUZZ_CHECK(opened.is_not_supported());
    return 0;
  }
  FUZZ_CHECK(opened.ok());
  FUZZ_CHECK(Contents(db.get()) == expected);
  FUZZ_CHECK(db->CheckInvariants().ok());
  FUZZ_CHECK(db->Close().ok());
  db.reset();
  FUZZ_CHECK(StorageEngine::Open(kDb, options, &db).ok());
  FUZZ_CHECK(Contents(db.get()) == expected);
  return 0;
}
