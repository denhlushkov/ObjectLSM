// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// F-02: the WAL reader on arbitrary bytes.
//
// Oracle: the decoder of wal_model.h, which shares no code with the reader.
// Both find the same records and the same end: clean, torn (OK), damaged
// (Corruption) or another version (NotSupported); the writes of each batch
// too. And the records, encoded again by the writer's code, are exactly the
// first valid_bytes() bytes of the input.
#include <memory>
#include <string>
#include <vector>

#include "fuzz_util.h"
#include "lsm/env.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"
#include "wal_model.h"

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  std::vector<std::string> seeds = {""};
  std::string log;
  wal::EncodeFileHeader(&log);
  seeds.push_back(log);
  wal::EncodeRecord(wal::RecordType::kPut, "key", "value", &log);
  wal::EncodeRecord(wal::RecordType::kDelete, "key", "", &log);
  wal::EncodeRecord(wal::RecordType::kPut, "", "", &log);
  seeds.push_back(log);
  wal::EncodeRecord(wal::RecordType::kPut, std::string(130, 'k'),
                    std::string(300, 'v'), &log);
  seeds.push_back(log);
  std::string batch = wal::EmptyBatch();
  wal::AppendBatchEntry(wal::RecordType::kPut, "a", "1", &batch);
  wal::AppendBatchEntry(wal::RecordType::kDelete, "key", "", &batch);
  wal::EncodeRecord(wal::RecordType::kBatch, "", batch, &log);
  seeds.push_back(log);
  std::string version1 = log.substr(0, log.size() - 17 - batch.size());
  version1[4] = 1;
  seeds.push_back(version1);
  seeds.push_back(log.substr(0, log.size() - 7));  // torn tail
  seeds.push_back(log + std::string(20, '\0'));    // zero tail
  seeds.push_back(std::string(40, '\0'));          // nothing but zeros
  return seeds;
}

}  // namespace lsm::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace lsm;
  const std::string input(reinterpret_cast<const char*>(data), size);
  auto env = NewMemEnv();
  FUZZ_CHECK(WriteStringToFile(env.get(), input, "/f.log", false).ok());
  std::unique_ptr<SequentialFile> file;
  FUZZ_CHECK(env->NewSequentialFile("/f.log", &file).ok());

  const fuzz::WalModel model = fuzz::DecodeWal(input);
  wal::Reader reader(file.get());
  wal::Record record;
  std::string reencoded;
  if (model.valid_bytes > 0) {
    // The writer writes the newest version; the reader reads older ones too.
    wal::EncodeFileHeader(&reencoded);
    if (input[4] == 1) {
      reencoded[4] = 1;
    }
  }
  for (const auto& expected : model.records) {
    FUZZ_CHECK(reader.ReadRecord(&record));
    FUZZ_CHECK(static_cast<int>(record.type) == expected.type);
    FUZZ_CHECK(record.key == expected.key);
    FUZZ_CHECK(record.value == expected.value);
    if (record.type == wal::RecordType::kBatch) {
      std::vector<wal::BatchEntry> entries;
      FUZZ_CHECK(wal::ParseBatch(record.value, kDefaultEntryLimits, &entries) ==
                 nullptr);
      FUZZ_CHECK(entries.size() == expected.writes.size());
      for (size_t i = 0; i < entries.size(); ++i) {
        const auto& write = expected.writes[i];
        FUZZ_CHECK((entries[i].type == wal::RecordType::kDelete) ==
                   write.is_delete);
        FUZZ_CHECK(entries[i].key == write.key);
        FUZZ_CHECK(entries[i].value == write.value);
      }
    }
    wal::EncodeRecord(record.type, record.key, record.value, &reencoded);
  }
  FUZZ_CHECK(!reader.ReadRecord(&record));
  FUZZ_CHECK(!reader.ReadRecord(&record));  // the end is final
  FUZZ_CHECK(reader.valid_bytes() == model.valid_bytes);
  FUZZ_CHECK(reencoded == input.substr(0, model.valid_bytes));

  const Status& s = reader.status();
  switch (model.end) {
    case fuzz::WalModel::End::kClean:
      FUZZ_CHECK(reader.end() == wal::LogEnd::kClean && s.ok());
      break;
    case fuzz::WalModel::End::kTorn:
      FUZZ_CHECK(reader.end() == wal::LogEnd::kTornTail && s.ok());
      break;
    case fuzz::WalModel::End::kDamaged:
      FUZZ_CHECK(reader.end() == wal::LogEnd::kCorruption && s.is_corruption());
      break;
    case fuzz::WalModel::End::kOtherVersion:
      FUZZ_CHECK(reader.end() == wal::LogEnd::kNotSupported &&
                 s.is_not_supported());
      break;
  }
  return 0;
}
