// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Properties of the whole engine, through its public API (design doc, level
// L2). The generators are in generators.h; replay a failure with
// RC_PARAMS="seed=<seed>".
#include <gtest/gtest.h>
#include <rapidcheck.h>
#include <rapidcheck/gtest.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "generators.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "lsm/write_batch.h"
#include "test_util.h"

namespace lsm {
namespace {

using test::AlphabetKeys;
using test::AnyKey;
using test::Full;
using test::Op;

constexpr const char* kDb = "/db";

// A std::map in the order of the engine's comparator.
struct KeyOrder {
  const Comparator* comparator = BytewiseComparator();
  bool operator()(const std::string& a, const std::string& b) const {
    return comparator->Compare(a, b) < 0;
  }
};
using Model = std::map<std::string, std::string, KeyOrder>;
using Entries = std::vector<std::pair<std::string, std::string>>;

Entries ToEntries(const Model& model) { return {model.begin(), model.end()}; }

// The entries in the order in which the iterator returns them: a wrong order
// is not hidden.
Entries Drain(Iterator* it) {
  Entries out;
  for (; it->Valid(); it->Next()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  RC_ASSERT(it->status().ok());
  return out;
}

Entries ScanAll(StorageEngine* db) {
  auto it = db->NewIterator();
  it->SeekToFirst();
  return Drain(it.get());
}

// The entries of the model in [start, end).
Entries ModelRange(const Model& model, const std::string& start,
                   const std::string& end) {
  Entries out;
  for (auto it = model.lower_bound(start);
       it != model.end() && model.key_comp()(it->first, end); ++it) {
    out.push_back(*it);
  }
  return out;
}

void Apply(StorageEngine* db, const Op& op, Model* model) {
  if (op.is_delete) {
    RC_ASSERT(db->Delete(op.key).ok());
    model->erase(op.key);
  } else {
    RC_ASSERT(db->Put(op.key, op.value).ok());
    model->insert_or_assign(op.key, op.value);
  }
}

void CheckGet(StorageEngine* db, const Model& model, const std::string& key) {
  std::string value;
  const Status s = db->Get(key, &value);
  const auto it = model.find(key);
  if (it == model.end()) {
    RC_ASSERT(s.is_not_found());
  } else {
    RC_ASSERT(s.ok());
    RC_ASSERT(value == it->second);
  }
}

// Where a database lives: a third of the runs keep its tables in an object
// store, and another third all of it (a diskless database).
struct Storage {
  std::unique_ptr<ObjectStore> store;  // null: files only
  bool diskless = false;
  std::string path() const { return diskless ? "" : kDb; }
};

Storage AnyStorage() {
  const int kind = *rc::gen::inRange(0, 3);
  Storage storage;
  if (kind > 0) {
    storage.store = NewMemObjectStore();
  }
  storage.diskless = kind == 2;
  return storage;
}

// Small files and buffers, so that a history of some dozens of operations
// passes through every part of the engine.
// With a store, the tables are objects in it. Half of the runs of a diskless
// database wait for the upload of each write (sync_wal); the others upload
// the WAL groups at once or after a few milliseconds.
Options AnyOptions(Env* env, const Storage& storage) {
  Options options;
  options.env = env;
  if (storage.store != nullptr) {
    options.object_store = storage.store.get();
    options.object_prefix = "db/";
  }
  if (storage.diskless) {
    options.sync_wal = *rc::gen::arbitrary<bool>();
    // With sync_wal every write waits for the interval: none keeps runs short.
    options.wal_upload_interval_ms =
        options.sync_wal ? 0 : *rc::gen::element(0, 1, 5);
    // Garbage goes at once, or after the next flushes and compactions.
    options.object_gc_delay_ms = *rc::gen::element(0, 1, 20);
  }
  options.write_buffer_size = *Full(rc::gen::inRange<size_t>(1024, 8192));
  options.block_size = *Full(rc::gen::inRange<size_t>(16, 512));
  options.block_restart_interval = *Full(rc::gen::inRange(1, 17));
  options.compression = *test::AnyCompression();
  options.bloom_bits_per_key = *Full(rc::gen::inRange(0, 16));
  options.target_file_size = *Full(rc::gen::inRange<size_t>(64, 4096));
  options.block_cache_capacity =
      *rc::gen::element(size_t{0}, size_t{1} << 10, size_t{1} << 20);
  options.cache_shard_bits = *Full(rc::gen::inRange(0, 3));
  options.max_open_files = *Full(rc::gen::inRange(1, 10));
  options.level0_compaction_trigger = *Full(rc::gen::inRange(2, 5));
  options.level0_stop_writes_trigger = options.level0_compaction_trigger + 1;
  // Small levels, so that short runs reach the deeper ones.
  options.level1_size = *Full(rc::gen::inRange<size_t>(1, 8192));
  options.level_size_multiplier = *Full(rc::gen::inRange(2, 5));
  options.max_background_compactions = *Full(rc::gen::inRange(1, 5));
  return options;
}

// P-04: a compaction does not change what a scan returns.
RC_GTEST_PROP(EngineProperty, P04_ScanIsTheSameAfterCompaction,
              (const std::vector<Op>& ops)) {
  auto env = NewMemEnv();
  const Storage storage = AnyStorage();
  Options options = AnyOptions(env.get(), storage);
  options.level0_compaction_trigger = 1000;  // compact only when asked
  options.level0_stop_writes_trigger = 1001;
  const int flush_every = *Full(rc::gen::inRange(1, 30));
  std::unique_ptr<StorageEngine> db;
  RC_ASSERT(StorageEngine::Open(storage.path(), options, &db).ok());
  Model model;
  for (size_t i = 0; i < ops.size(); ++i) {
    Apply(db.get(), ops[i], &model);
    if ((i + 1) % static_cast<size_t>(flush_every) == 0) {
      RC_ASSERT(db->FlushMemTable().ok());
    }
  }
  const Entries before = ScanAll(db.get());
  RC_ASSERT(before == ToEntries(model));
  RC_ASSERT(db->CompactAll().ok());
  RC_ASSERT(db->GetStats().level0_files == 0u);
  RC_ASSERT(db->CheckInvariants().ok());
  RC_ASSERT(ScanAll(db.get()) == before);
  for (const auto& key : AlphabetKeys()) {
    CheckGet(db.get(), model, key);
  }
}

// Any sequence of calls, with any options and any of three orders of keys:
// each read returns what a std::map returns, an iterator keeps to the moment
// at which it was made, and a reopen changes nothing.
struct Step {
  enum Kind {
    kPut,
    kDelete,
    kGet,
    kScan,
    kSeek,
    kFlush,
    kCompact,
    kReopen,
    kPinIterator,
    kBatch
  };
  Kind kind;
  std::string key;
  std::string other;       // end of a scan, or value
  std::vector<Op> writes;  // of a batch
};

rc::Gen<Step> AnyStep() {
  // Mostly keys of the small alphabet: they meet each other.
  const auto key = [] {
    return rc::gen::weightedOneOf<std::string>(
        {{4, test::AlphabetKey()}, {1, AnyKey()}});
  };
  auto step = [&](Step::Kind kind, rc::Gen<std::string> other) {
    return rc::gen::build<Step>(rc::gen::set(&Step::kind, rc::gen::just(kind)),
                                rc::gen::set(&Step::key, key()),
                                rc::gen::set(&Step::other, std::move(other)));
  };
  const auto none = rc::gen::just(std::string());
  const auto batch = rc::gen::build<Step>(
      rc::gen::set(&Step::kind, rc::gen::just(Step::kBatch)),
      rc::gen::set(&Step::writes, rc::gen::arbitrary<std::vector<Op>>()));
  return rc::gen::weightedOneOf<Step>({{12, step(Step::kPut, test::Value())},
                                       {4, step(Step::kDelete, none)},
                                       {3, step(Step::kGet, none)},
                                       {3, step(Step::kScan, key())},
                                       {2, step(Step::kSeek, none)},
                                       {3, step(Step::kFlush, none)},
                                       {1, step(Step::kCompact, none)},
                                       {1, step(Step::kReopen, none)},
                                       {1, step(Step::kPinIterator, none)},
                                       {3, batch}});
}

RC_GTEST_PROP(EngineProperty, AnySequenceOfCallsMatchesTheModel, ()) {
  static const test::ReverseComparator reverse;
  static const test::CaseFoldComparator case_fold;
  auto env = NewMemEnv();
  const Storage storage = AnyStorage();
  Options options = AnyOptions(env.get(), storage);
  options.comparator = *rc::gen::element<const Comparator*>(
      BytewiseComparator(), &reverse, &case_fold);
  const auto steps = *rc::gen::container<std::vector<Step>>(AnyStep());

  std::unique_ptr<StorageEngine> db;
  RC_ASSERT(StorageEngine::Open(storage.path(), options, &db).ok());
  Model model(KeyOrder{options.comparator});
  std::unique_ptr<Iterator> pinned;
  Entries at_pin;
  auto check_pinned = [&] {
    if (pinned) {
      pinned->SeekToFirst();
      RC_ASSERT(Drain(pinned.get()) == at_pin);
    }
  };
  int reopens = 0;
  int batches = 0;
  for (const Step& step : steps) {
    switch (step.kind) {
      case Step::kPut:
        // A key that is equal to a stored one replaces it, spelling included.
        model.erase(step.key);
        Apply(db.get(), Op{false, step.key, step.other}, &model);
        break;
      case Step::kDelete:
        Apply(db.get(), Op{true, step.key, ""}, &model);
        break;
      case Step::kGet:
        CheckGet(db.get(), model, step.key);
        break;
      case Step::kScan: {
        auto it = db->Scan(step.key, step.other);
        RC_ASSERT(Drain(it.get()) == ModelRange(model, step.key, step.other));
        break;
      }
      case Step::kSeek: {
        auto it = db->NewIterator();
        it->Seek(step.key);
        RC_ASSERT(Drain(it.get()) ==
                  Entries(model.lower_bound(step.key), model.end()));
        break;
      }
      case Step::kFlush:
        RC_ASSERT(db->FlushMemTable().ok());
        break;
      case Step::kCompact:
        RC_ASSERT(db->CompactAll().ok());
        break;
      case Step::kReopen:
        check_pinned();
        pinned.reset();
        RC_ASSERT(db->Close().ok());
        db.reset();
        RC_ASSERT(StorageEngine::Open(storage.path(), options, &db).ok());
        ++reopens;
        break;
      case Step::kPinIterator:
        check_pinned();
        pinned = db->NewIterator();
        at_pin = ToEntries(model);
        break;
      case Step::kBatch: {
        WriteBatch batch;
        for (const Op& op : step.writes) {
          RC_ASSERT((op.is_delete ? batch.Delete(op.key)
                                  : batch.Put(op.key, op.value))
                        .ok());
        }
        RC_ASSERT(db->Write(batch).ok());
        for (const Op& op : step.writes) {
          model.erase(op.key);
          if (!op.is_delete) {
            model.emplace(op.key, op.value);
          }
        }
        ++batches;
        break;
      }
    }
  }
  check_pinned();
  RC_ASSERT(ScanAll(db.get()) == ToEntries(model));
  for (const auto& [key, value] : model) {
    CheckGet(db.get(), model, key);
  }
  RC_ASSERT(db->CheckInvariants().ok());
  const EngineStats stats = db->GetStats();
  RC_CLASSIFY(reopens > 0, "reopened");
  RC_CLASSIFY(batches > 0, "wrote a batch");
  RC_CLASSIFY(stats.compactions > 0, "compacted since the last open");
  RC_CLASSIFY(stats.level1_files > 1, "several Level-1 tables");
  RC_CLASSIFY(stats.levels[2].files > 0, "a table in Level 2");
  RC_CLASSIFY(std::any_of(stats.levels.begin() + 3, stats.levels.end(),
                          [](const auto& level) { return level.files > 0; }),
              "a table in Level 3 or deeper");
  RC_CLASSIFY(std::any_of(model.begin(), model.end(),
                          [](const auto& e) { return e.first.size() >= 128; }),
              "a key of 128 bytes or more");
}

// ------------------------------------------------ with concurrent threads

// The writes of one thread to its own keys: the ops, again and again.
// Write n (1, 2, ...) has the value "n:..." or is a delete.
class History {
 public:
  History(const std::vector<Op>& ops, int writes) : writes_(writes) {
    for (int n = 1; n <= writes; ++n) {
      const Op& op = OpOf(ops, n);
      versions_[op.key].emplace_back(
          n, op.is_delete ? std::nullopt : std::optional(ValueOf(op, n)));
    }
  }
  int writes() const { return writes_; }
  static const Op& OpOf(const std::vector<Op>& ops, int n) {
    return ops[static_cast<size_t>(n - 1) % ops.size()];
  }
  static std::string ValueOf(const Op& op, int n) {
    return std::to_string(n) + ":" + op.value.substr(0, 200);
  }

  // The value of key after the first n writes; nothing if it is absent.
  std::optional<std::string> After(int n, const std::string& key) const {
    const auto it = versions_.find(key);
    if (it == versions_.end()) {
      return std::nullopt;
    }
    const auto next = std::upper_bound(
        it->second.begin(), it->second.end(), n,
        [](int wanted, const auto& version) { return wanted < version.first; });
    return next == it->second.begin() ? std::nullopt : std::prev(next)->second;
  }
  // Every key that is ever written, in order.
  std::vector<std::string> Keys() const {
    std::vector<std::string> keys;
    for (const auto& [key, versions] : versions_) {
      keys.push_back(key);
    }
    return keys;
  }

 private:
  int writes_;
  std::map<std::string, std::vector<std::pair<int, std::optional<std::string>>>>
      versions_;
};

struct Writer {
  Writer(std::vector<Op> writer_ops, int writes)
      : ops(std::move(writer_ops)), history(ops, writes) {}
  const std::vector<Op> ops;
  const History history;
  std::atomic<int> started{0};   // writes whose call has begun
  std::atomic<int> finished{0};  // writes whose call has returned
};

// Runs two writers, each on its own keys, `read` in many threads, and a
// thread that flushes and compacts, all at once. read(i) checks one read and
// returns what is wrong, or "". There are more threads than processors, so the
// system can stop a reader at any point for long enough that a compaction
// passes.
void RunConcurrently(StorageEngine* db, Writer (&writers)[2],
                     const std::function<std::string(size_t)>& read) {
  std::mutex mu;
  std::string failure;
  std::atomic<bool> stop{false};
  auto fail = [&](const std::string& message) {
    std::lock_guard<std::mutex> lock(mu);
    if (failure.empty()) {
      failure = message;
    }
    stop = true;
  };
  std::atomic<int> writing{2};
  std::vector<std::thread> threads;
  for (Writer& writer : writers) {
    threads.emplace_back([&] {
      for (int n = 1; n <= writer.history.writes() && !stop; ++n) {
        const Op& op = History::OpOf(writer.ops, n);
        writer.started = n;
        const Status s = op.is_delete
                             ? db->Delete(op.key)
                             : db->Put(op.key, History::ValueOf(op, n));
        if (!s.ok()) {
          fail("write: " + s.to_string());
        }
        writer.finished = n;
      }
      --writing;
    });
  }
  const size_t readers = std::max(2u, std::thread::hardware_concurrency());
  for (size_t r = 0; r < readers; ++r) {
    threads.emplace_back([&, r] {
      for (size_t i = r; writing > 0 && !stop; ++i) {
        const std::string wrong = read(i);
        if (!wrong.empty()) {
          fail(wrong);
        }
      }
    });
  }
  threads.emplace_back([&] {
    for (int i = 0; writing > 0 && !stop; ++i) {
      const Status s = i % 4 == 0 ? db->FlushMemTable() : db->CompactAll();
      if (!s.ok()) {
        fail("flush or compaction: " + s.to_string());
      }
    }
  });
  for (auto& t : threads) {
    t.join();
  }
  if (!failure.empty()) {
    // Printed at once as well: RapidCheck prints it only after it has tried to
    // find a smaller case, which takes long when the failure needs a race.
    static std::once_flag printed;
    std::call_once(printed,
                   [&] { std::cerr << "first failure: " << failure << "\n"; });
    RC_FAIL(failure);
  }
}

// The histories of the two writers: every second key of the alphabet belongs
// to the one, the rest to the other, so a scan mixes their keys. Half of the
// writers have one or two keys, which they overwrite all the time.
std::vector<Op> OpsOfWriter(size_t w) {
  const size_t number_of_keys =
      *rc::gen::element(size_t{1}, size_t{2}, size_t{5}, size_t{15});
  std::vector<std::string> keys;
  for (size_t i = w; keys.size() < number_of_keys; i += 2) {
    keys.push_back(AlphabetKeys()[i]);
  }
  return *rc::gen::nonEmpty(
      rc::gen::container<std::vector<Op>>(rc::gen::build<Op>(
          rc::gen::set(&Op::is_delete,
                       rc::gen::element(true, false, false, false)),
          rc::gen::set(&Op::key, rc::gen::elementOf(keys)),
          rc::gen::set(&Op::value, test::Value()))));
}

constexpr int kConcurrentWrites = 500;  // of each writer

// P-02: after Delete(k) returned, Get(k) is NotFound until the next Put(k);
// in general, Get(k) returns the last write to k that returned before the
// call, or one that ran during the call.
RC_GTEST_PROP(EngineProperty, P02_ReadAfterDeleteWithConcurrentThreads, ()) {
  auto env = NewMemEnv();
  const Storage storage = AnyStorage();
  std::unique_ptr<StorageEngine> db;
  RC_ASSERT(
      StorageEngine::Open(storage.path(), AnyOptions(env.get(), storage), &db)
          .ok());
  Writer writers[2] = {{OpsOfWriter(0), kConcurrentWrites},
                       {OpsOfWriter(1), kConcurrentWrites}};
  std::vector<std::pair<const Writer*, std::string>> keys;
  for (const Writer& writer : writers) {
    for (const auto& key : writer.history.Keys()) {
      keys.emplace_back(&writer, key);
    }
  }
  std::atomic<int> absent{0};
  RunConcurrently(db.get(), writers, [&](size_t i) -> std::string {
    const auto& [writer, key] = keys[i % keys.size()];
    const int first = writer->finished;
    std::string value;
    const Status s = db->Get(key, &value);
    const int last = writer->started;
    if (!s.ok() && !s.is_not_found()) {
      return "Get: " + s.to_string();
    }
    const auto got = s.ok() ? std::optional(value) : std::nullopt;
    absent += s.ok() ? 0 : 1;
    for (int n = first; n <= last; ++n) {
      if (writer->history.After(n, key) == got) {
        return "";
      }
    }
    return "Get(" + key + ") returned " + got.value_or("NotFound") +
           " between writes " + std::to_string(first) + " and " +
           std::to_string(last) + "; expected " +
           writer->history.After(first, key).value_or("NotFound");
  });
  // The last word of each writer, and the same after a reopen.
  for (int round = 0; round < 2; ++round) {
    for (const auto& [writer, key] : keys) {
      std::string value;
      const Status s = db->Get(key, &value);
      RC_ASSERT(s.ok() || s.is_not_found());
      RC_ASSERT((s.ok() ? std::optional(value) : std::nullopt) ==
                writer->history.After(kConcurrentWrites, key));
    }
    RC_ASSERT(db->Close().ok());
    db.reset();
    RC_ASSERT(
        StorageEngine::Open(storage.path(), AnyOptions(env.get(), storage), &db)
            .ok());
  }
  RC_CLASSIFY(absent > 0, "some Get found nothing");
}

// P-03: a scan returns strictly increasing keys; and the entries of each
// writer are exactly its keys in the range after one of its writes: no write
// is missing that returned before the scan, and none is there without those
// before it.
RC_GTEST_PROP(EngineProperty, P03_StrictlyIncreasingKeysWithConcurrentThreads,
              ()) {
  auto env = NewMemEnv();
  const Storage storage = AnyStorage();
  std::unique_ptr<StorageEngine> db;
  RC_ASSERT(
      StorageEngine::Open(storage.path(), AnyOptions(env.get(), storage), &db)
          .ok());
  Writer writers[2] = {{OpsOfWriter(0), kConcurrentWrites},
                       {OpsOfWriter(1), kConcurrentWrites}};
  const auto ranges = *rc::gen::nonEmpty(
      rc::gen::container<std::vector<std::pair<std::string, std::string>>>(
          rc::gen::pair(rc::gen::weightedOneOf<std::string>(
                            {{1, rc::gen::just(std::string())},
                             {1, test::AlphabetKey()}}),
                        rc::gen::weightedOneOf<std::string>(
                            {{1, rc::gen::just(std::string("c"))},
                             {1, test::AlphabetKey()}}))));
  std::atomic<int> long_scans{0};
  RunConcurrently(db.get(), writers, [&](size_t i) -> std::string {
    const std::string& start = ranges[i % ranges.size()].first;
    const std::string& end = ranges[i % ranges.size()].second;
    const int first[2] = {writers[0].finished, writers[1].finished};
    auto it = db->Scan(start, end);
    const int last[2] = {writers[0].started, writers[1].started};
    std::map<std::string, std::string> got;
    std::string previous;
    for (; it->Valid(); it->Next()) {
      const std::string key(it->key());
      if (!got.empty() && key <= previous) {
        return "Scan returned " + key + " after " + previous;
      }
      if (key < start || key >= end) {
        return "Scan of [" + start + ", " + end + ") returned " + key;
      }
      previous = key;
      got.emplace(key, it->value());
    }
    if (!it->status().ok()) {
      return "Scan: " + it->status().to_string();
    }
    long_scans += got.size() > 3 ? 1 : 0;
    for (size_t w = 0; w < 2; ++w) {
      const std::vector<std::string> keys = writers[w].history.Keys();
      auto is_state = [&](int n) {
        return std::all_of(
            keys.begin(), keys.end(), [&](const std::string& key) {
              const auto found = got.find(key);
              const auto value = found == got.end()
                                     ? std::nullopt
                                     : std::optional(found->second);
              return value == (key >= start && key < end
                                   ? writers[w].history.After(n, key)
                                   : std::nullopt);
            });
      };
      bool some_state = false;
      for (int n = first[w]; n <= last[w] && !some_state; ++n) {
        some_state = is_state(n);
      }
      if (!some_state) {
        return "Scan of [" + start + ", " + end + "): the keys of writer " +
               std::to_string(w) + " are in no state between its writes " +
               std::to_string(first[w]) + " and " + std::to_string(last[w]);
      }
    }
    return "";
  });
  RC_ASSERT(db->CheckInvariants().ok());
  RC_CLASSIFY(long_scans > 0, "some scan returned more than 3 entries");
}

}  // namespace
}  // namespace lsm
