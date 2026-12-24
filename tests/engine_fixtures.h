// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What the engine tests share: the fixture, comparison with a std::map model,
// and the files of a database as plain data.
#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db/filename.h"
#include "fault_env.h"
#include "format/dbformat.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "test_util.h"

namespace lsm::test {

using KVMap = std::map<std::string, std::string>;
using Entries = std::vector<std::pair<std::string, std::string>>;
using FileImage = std::map<std::string, std::string>;  // name -> contents

inline constexpr const char* kDb = "/db";

// The objects of a store as plain data: key -> contents.
using Objects = std::map<std::string, std::string>;

inline Objects SaveObjects(ObjectStore* store) {
  std::vector<ObjectInfo> list;
  EXPECT_OK(store->List("", "", &list));
  Objects objects;
  for (const auto& o : list) {
    std::string data;
    if (store->Get(o.key, &data).ok()) {  // may be deleted meanwhile
      objects[o.key] = std::move(data);
    }
  }
  return objects;
}

inline std::unique_ptr<ObjectStore> LoadObjects(const Objects& objects) {
  auto store = NewMemObjectStore();
  for (const auto& [key, data] : objects) {
    EXPECT_OK(store->Put(key, data));
  }
  return store;
}

// The value, "NOT_FOUND", or "ERROR: <status>".
inline std::string GetString(StorageEngine* db, std::string_view key) {
  if (db == nullptr) {
    return "ERROR: the database is not open";
  }
  std::string value;
  const Status s = db->Get(key, &value);
  if (s.is_not_found()) {
    return "NOT_FOUND";
  }
  if (!s.ok()) {
    return "ERROR: " + s.to_string();
  }
  return value;
}

template <typename Map>
std::string Expected(const Map& model, const std::string& key) {
  const auto it = model.find(key);
  return it == model.end() ? "NOT_FOUND" : it->second;
}

// Entries from the iterator's current position to its end, in the order in
// which the iterator returns them.
inline Entries CollectEntries(Iterator* it) {
  Entries out;
  for (; it->Valid(); it->Next()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  EXPECT_OK(it->status());
  return out;
}

// The same for the bytewise order, as a map. Fails unless the keys strictly
// increase: the map alone would hide a wrong order.
inline KVMap Collect(Iterator* it) {
  const Entries entries = CollectEntries(it);
  for (size_t i = 1; i < entries.size(); ++i) {
    EXPECT_LT(entries[i - 1].first, entries[i].first) << "entry " << i;
  }
  return KVMap(entries.begin(), entries.end());
}

inline KVMap ScanAll(StorageEngine* db) {
  auto it = db->NewIterator();
  it->SeekToFirst();
  return Collect(it.get());
}

inline KVMap ScanRange(StorageEngine* db, std::string_view start,
                       std::string_view end) {
  auto it = db->Scan(start, end);
  return Collect(it.get());
}

inline KVMap ModelRange(const KVMap& model, const std::string& start,
                        const std::string& end) {
  if (end <= start) {
    return {};
  }
  return KVMap(model.lower_bound(start), model.lower_bound(end));
}

inline FileImage SaveFiles(Env* env, const std::string& dir) {
  FileImage files;
  for (const auto& name : ListDir(env, dir)) {
    EXPECT_OK(ReadFileToString(env, dir + "/" + name, &files[name]));
  }
  return files;
}

inline void LoadFiles(Env* env, const std::string& dir,
                      const FileImage& files) {
  ASSERT_OK(env->CreateDir(dir));
  for (const auto& [name, contents] : files) {
    ASSERT_OK(WriteStringToFile(env, contents, dir + "/" + name, false));
  }
}

// The names of the database's files of one type, oldest first.
inline std::vector<std::string> FilesOfType(Env* env, FileType wanted) {
  std::vector<std::string> names;
  for (const auto& name : ListDir(env, kDb)) {  // sorted; numbers are padded
    FileNumber number;
    FileType type;
    if (ParseFileName(name, &number, &type) && type == wanted) {
      names.push_back(name);
    }
  }
  return names;
}

inline std::string NewestLog(Env* env) {
  const auto logs = FilesOfType(env, FileType::kWalFile);
  return logs.empty() ? "" : std::string(kDb) + "/" + logs.back();
}

// The tables of all levels.
inline size_t LiveTables(const EngineStats& stats) {
  size_t tables = 0;
  for (const EngineStats::Level& level : stats.levels) {
    tables += level.files;
  }
  return tables;
}

// Small buffers and files: a short workload flushes and compacts often, and
// reaches several levels.
inline Options SmallOptions(Env* env) {
  Options options;
  options.env = env;
  options.write_buffer_size = 1024;
  options.block_size = 1024;
  options.level0_compaction_trigger = 2;
  options.level0_stop_writes_trigger = 3;
  options.target_file_size = 2048;
  options.level1_size = 4096;
  options.level_size_multiplier = 3;
  return options;
}

// Compactions run only when CompactAll asks for them.
inline void TurnOffAutomaticCompaction(Options* options) {
  options->level0_compaction_trigger = 1000;
  options->level0_stop_writes_trigger = 1001;
  options->level1_size = SIZE_MAX;
}

// Holds every read of a data block at the start of a table (offset 0) until
// Open(), e.g. to keep a compaction from finishing.
class TableReadGate {
 public:
  explicit TableReadGate(FaultInjectionEnv* env) {
    env->SetReadHook(
        [state = state_](const std::string& fname, uint64_t offset) {
          if (!fname.ends_with(".sst") || offset != 0) {
            return;  // Table::Open reads the footer, the index and the filter
          }
          std::unique_lock<std::mutex> lock(state->mu);
          state->held = true;
          state->cv.notify_all();
          state->cv.wait(lock, [&] { return state->open; });
        });
  }
  ~TableReadGate() { Open(); }

  // Waits until a read is held; false after 30 seconds.
  bool WaitUntilHeld() {
    std::unique_lock<std::mutex> lock(state_->mu);
    return state_->cv.wait_for(lock, std::chrono::seconds(30),
                               [this] { return state_->held; });
  }
  void Open() {
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      state_->open = true;
    }
    state_->cv.notify_all();
  }

 private:
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool held = false;
    bool open = false;
  };
  const std::shared_ptr<State> state_ = std::make_shared<State>();
};

class EngineTest : public ::testing::Test {
 protected:
  EngineTest() : env_(NewMemEnv()), fault_(env_.get()) {
    options_.env = env_.get();
    options_.write_buffer_size = 64 * 1024;
  }

  Status TryOpen() {
    db_.reset();
    return StorageEngine::Open(kDb, options_, &db_);
  }
  void Open() { ASSERT_OK(TryOpen()); }
  void Reopen() {
    if (db_) {
      ASSERT_OK(db_->Close());
    }
    Open();
  }
  std::string Get(std::string_view key) { return GetString(db_.get(), key); }
  std::vector<std::string> Files() { return ListDir(env_.get(), kDb); }
  int CountFiles(FileType wanted) {
    return static_cast<int>(FilesOfType(env_.get(), wanted).size());
  }

  std::unique_ptr<Env> env_;  // declared first: destroyed after db_
  FaultInjectionEnv fault_;   // over env_; used when options_.env is set to it
  Options options_;
  std::unique_ptr<StorageEngine> db_;
};

}  // namespace lsm::test
