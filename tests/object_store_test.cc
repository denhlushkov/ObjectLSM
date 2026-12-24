// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The object store contract (lsm/object_store.h), checked against each
// implementation: in memory, in a local directory, a disk cache in front of
// a store, and S3 when configured. Then what only the local store shows (its
// files, several stores on one directory), and the fault-injecting store of
// tests/fault_object_store.h. The disk cache's own tests are in
// tests/cached_object_store_test.cc.
#include "lsm/object_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "fault_object_store.h"
#include "lsm/cached_object_store.h"
#include "lsm/env.h"
#include "s3_test_stores.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

namespace fs = std::filesystem;

using test::FaultInjectionObjectStore;
using test::ObjectOp;

// A fresh directory under the system's temporary directory.
fs::path NewTempDir(const std::string& tag) {
  static std::atomic<int> counter{0};
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  return fs::temp_directory_path() /
         ("lsm_objstore_" + tag + "_" + std::to_string(stamp) + "_" +
          std::to_string(counter++));
}

std::vector<std::string> Keys(const std::vector<ObjectInfo>& objects) {
  std::vector<std::string> keys;
  for (const ObjectInfo& o : objects) {
    keys.push_back(o.key);
  }
  return keys;
}

// ===========================================================================
// The contract, for each implementation
// ===========================================================================

class ObjectStoreContractTest : public ::testing::TestWithParam<std::string> {
 protected:
  void SetUp() override {
    if (GetParam() == "memory") {
      store_ = NewMemObjectStore();
    } else if (GetParam() == "local") {
      dir_ = NewTempDir("contract");
      ASSERT_OK(NewLocalObjectStore(dir_.generic_string(), &store_));
    } else if (GetParam() == "cached") {
      // Every key cached, in chunks of 4 KiB and at most 64 KiB of them:
      // reads cross chunks, and chunks are evicted.
      base_ = NewMemObjectStore();
      cache_env_ = NewMemEnv();
      DiskCacheOptions cache;
      cache.env = cache_env_.get();
      cache.dir = "/cache";
      cache.capacity = 64 << 10;
      cache.chunk_size = 4 << 10;
      cache.cacheable = [](const std::string&) { return true; };
      std::unique_ptr<CachedObjectStore> cached;
      ASSERT_OK(NewCachedObjectStore(base_.get(), cache, &cached));
      store_ = std::move(cached);
    } else {
      // Parts of 1 MiB: the large objects below are multipart uploads.
      ASSERT_OK(test::OpenS3TestStore(GetParam(), 1 << 20, &s3_));
      store_ = std::move(s3_.store);
    }
  }

  void TearDown() override {
    store_.reset();
    if (!dir_.empty()) {
      std::error_code ec;
      fs::remove_all(dir_, ec);
    }
  }

  std::string GetOrDie(const std::string& key) {
    std::string data;
    EXPECT_OK(store_->Get(key, &data)) << key;
    return data;
  }

  std::vector<std::string> ListKeys(const std::string& prefix,
                                    const std::string& start_after = "") {
    std::vector<ObjectInfo> objects;
    EXPECT_OK(store_->List(prefix, start_after, &objects));
    return Keys(objects);
  }

  std::unique_ptr<ObjectStore> base_;  // under the cache
  std::unique_ptr<Env> cache_env_;
  std::unique_ptr<ObjectStore> store_;
  fs::path dir_;
  test::S3TestStore s3_;
};

std::vector<std::string> ContractBackends() {
  std::vector<std::string> backends = {"memory", "local", "cached"};
  for (const std::string& kind : test::S3TestStoreKinds()) {
    backends.push_back(kind);
  }
  return backends;
}

INSTANTIATE_TEST_SUITE_P(Backends, ObjectStoreContractTest,
                         ::testing::ValuesIn(ContractBackends()),
                         [](const auto& param) {
                           std::string name = param.param;
                           std::replace(name.begin(), name.end(), '-', '_');
                           return name;
                         });

// ----------------------------------------------------- writing and reading

TEST_P(ObjectStoreContractTest, PutThenGetReturnsTheBytes) {
  static constexpr char kBytes[] = "binary\0data\xff\x80 ok";
  const std::string data(kBytes, sizeof(kBytes) - 1);
  ASSERT_EQ(data.size(), 16u);
  ASSERT_OK(store_->Put("k", data));
  EXPECT_EQ(GetOrDie("k"), data);
}

TEST_P(ObjectStoreContractTest, EmptyObjectExists) {
  ASSERT_OK(store_->Put("empty", ""));
  EXPECT_EQ(GetOrDie("empty"), "");
  uint64_t size = 7;
  ASSERT_OK(store_->GetSize("empty", &size));
  EXPECT_EQ(size, 0u);
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_->List("", "", &objects));
  EXPECT_EQ(objects, (std::vector<ObjectInfo>{{"empty", 0}}));
}

TEST_P(ObjectStoreContractTest, PutReplacesTheObject) {
  ASSERT_OK(store_->Put("k", "first version, the longer one"));
  ASSERT_OK(store_->Put("k", "second"));
  EXPECT_EQ(GetOrDie("k"), "second");
  EXPECT_EQ(ListKeys(""), std::vector<std::string>{"k"});
}

TEST_P(ObjectStoreContractTest, MissingObjectIsNotFoundAndOutputsAreEmpty) {
  std::string data = "stale";
  EXPECT_NOT_FOUND(store_->Get("missing", &data));
  EXPECT_EQ(data, "");
  data = "stale";
  EXPECT_NOT_FOUND(store_->GetRange("missing", 0, 10, &data));
  EXPECT_EQ(data, "");
  uint64_t size = 7;
  EXPECT_NOT_FOUND(store_->GetSize("missing", &size));
  EXPECT_EQ(size, 0u);
  EXPECT_NOT_FOUND(store_->Get("a/missing", &data));
}

TEST_P(ObjectStoreContractTest, GetRangeIsShortOnlyAtTheEnd) {
  ASSERT_OK(store_->Put("k", "0123456789"));
  const struct {
    uint64_t offset;
    size_t n;
    const char* want;
  } kCases[] = {
      {0, 10, "0123456789"}, {0, 4, "0123"}, {3, 4, "3456"},
      {7, 10, "789"},        {9, 1, "9"},    {5, 0, ""},
      {10, 5, ""},           {11, 5, ""},    {uint64_t{1} << 40, 5, ""},
  };
  for (const auto& c : kCases) {
    std::string data = "stale";
    ASSERT_OK(store_->GetRange("k", c.offset, c.n, &data));
    EXPECT_EQ(data, c.want) << "offset " << c.offset << " n " << c.n;
  }
}

TEST_P(ObjectStoreContractTest, GetSizeCountsTheBytes) {
  ASSERT_OK(store_->Put("k", std::string(12345, 'x')));
  uint64_t size = 0;
  ASSERT_OK(store_->GetSize("k", &size));
  EXPECT_EQ(size, 12345u);
}

TEST_P(ObjectStoreContractTest, LargeObjectReadsBackFromEveryRange) {
  Random rnd(301);
  const std::string data = test::RandomString(&rnd, 3 << 20);
  ASSERT_OK(store_->Put("big", data));
  EXPECT_EQ(GetOrDie("big"), data);
  for (int i = 0; i < 50; ++i) {
    const uint64_t offset = rnd.Uniform(data.size());
    const size_t n = rnd.Uniform(1 << 16);
    std::string part;
    ASSERT_OK(store_->GetRange("big", offset, n, &part));
    EXPECT_EQ(part, data.substr(offset, n)) << "offset " << offset;
  }
}

// ---------------------------------------------------------------- writers

TEST_P(ObjectStoreContractTest, WriterPublishesOnlyOnClose) {
  std::unique_ptr<ObjectWriter> writer;
  ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
  ASSERT_OK(writer->Append("hello"));
  std::string data;
  EXPECT_NOT_FOUND(store_->Get("k", &data));
  EXPECT_TRUE(ListKeys("").empty());
  ASSERT_OK(writer->Close());
  EXPECT_EQ(GetOrDie("k"), "hello");
}

TEST_P(ObjectStoreContractTest, WriterJoinsItsAppends) {
  std::unique_ptr<ObjectWriter> writer;
  ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
  std::string want;
  for (int i = 0; i < 100; ++i) {
    const std::string piece = std::to_string(i) + ",";
    ASSERT_OK(writer->Append(piece));
    want += piece;
  }
  ASSERT_OK(writer->Append(""));
  ASSERT_OK(writer->Close());
  EXPECT_EQ(GetOrDie("k"), want);
}

TEST_P(ObjectStoreContractTest, AbandonedWriterPublishesNothing) {
  ASSERT_OK(store_->Put("k", "old"));
  {
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
    ASSERT_OK(writer->Append("new"));
  }
  {
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("other", WriteMode::kIfAbsent, &writer));
    ASSERT_OK(writer->Append("x"));
  }
  EXPECT_EQ(GetOrDie("k"), "old");
  EXPECT_EQ(ListKeys(""), std::vector<std::string>{"k"});
}

TEST_P(ObjectStoreContractTest, ClosedWriterRefusesAppendsAndRepeatsItsAnswer) {
  std::unique_ptr<ObjectWriter> writer;
  ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
  ASSERT_OK(writer->Append("a"));
  ASSERT_OK(writer->Close());
  EXPECT_IO_ERROR(writer->Append("b"));
  EXPECT_OK(writer->Close());
  EXPECT_EQ(GetOrDie("k"), "a");

  ASSERT_OK(store_->NewWriter("k", WriteMode::kIfAbsent, &writer));
  EXPECT_ALREADY_EXISTS(writer->Close());
  EXPECT_ALREADY_EXISTS(writer->Close());
  EXPECT_IO_ERROR(writer->Append("c"));
}

// ------------------------------------------------------ conditional writes

TEST_P(ObjectStoreContractTest, IfAbsentCreatesANewObject) {
  ASSERT_OK(store_->Put("k", "v", WriteMode::kIfAbsent));
  EXPECT_EQ(GetOrDie("k"), "v");
}

TEST_P(ObjectStoreContractTest, IfAbsentRefusesATakenKeyAndChangesNothing) {
  ASSERT_OK(store_->Put("k", "first"));
  EXPECT_ALREADY_EXISTS(store_->Put("k", "second", WriteMode::kIfAbsent));
  EXPECT_EQ(GetOrDie("k"), "first");
  EXPECT_EQ(ListKeys(""), std::vector<std::string>{"k"});
}

TEST_P(ObjectStoreContractTest, IfAbsentIsDecidedWhenTheWriterCloses) {
  std::unique_ptr<ObjectWriter> late;
  ASSERT_OK(store_->NewWriter("k", WriteMode::kIfAbsent, &late));
  ASSERT_OK(late->Append("late"));
  ASSERT_OK(store_->Put("k", "early", WriteMode::kIfAbsent));
  EXPECT_ALREADY_EXISTS(late->Close());
  EXPECT_EQ(GetOrDie("k"), "early");
}

// The same for objects that a real S3 service takes in parts, of 5 MiB at
// least: the complete of the upload decides, not its start.
TEST_P(ObjectStoreContractTest, IfAbsentIsDecidedForLargeObjectsToo) {
  constexpr size_t kSize = size_t{6} << 20;
  std::unique_ptr<ObjectWriter> writers[3];
  for (int i = 0; i < 3; ++i) {
    ASSERT_OK(store_->NewWriter(i < 2 ? "large" : "small", WriteMode::kIfAbsent,
                                &writers[i]));
    ASSERT_OK(
        writers[i]->Append(std::string(kSize, static_cast<char>('a' + i))));
  }
  ASSERT_OK(store_->Put("small", "early", WriteMode::kIfAbsent));
  EXPECT_ALREADY_EXISTS(writers[2]->Close());
  EXPECT_EQ(GetOrDie("small"), "early");
  ASSERT_OK(writers[1]->Close());
  EXPECT_ALREADY_EXISTS(writers[0]->Close());
  EXPECT_TRUE(GetOrDie("large") == std::string(kSize, 'b'));
  EXPECT_ALREADY_EXISTS(store_->Put("large", "x", WriteMode::kIfAbsent));
}

TEST_P(ObjectStoreContractTest, OverwriteIgnoresAnObjectAnIfAbsentWriteMade) {
  ASSERT_OK(store_->Put("k", "a", WriteMode::kIfAbsent));
  ASSERT_OK(store_->Put("k", "b", WriteMode::kOverwrite));
  EXPECT_EQ(GetOrDie("k"), "b");
}

TEST_P(ObjectStoreContractTest, RacingIfAbsentWritersHaveExactlyOneWinner) {
  constexpr int kThreads = 8;
  for (int round = 0; round < 20; ++round) {
    const std::string key = "race/" + std::to_string(round);
    std::atomic<int> ready{0};
    std::vector<Status> results(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&, t] {
        std::unique_ptr<ObjectWriter> writer;
        Status s = store_->NewWriter(key, WriteMode::kIfAbsent, &writer);
        if (s.ok()) {
          s = writer->Append("writer " + std::to_string(t));
        }
        ready.fetch_add(1);
        while (ready.load() < kThreads) {
          std::this_thread::yield();
        }
        if (s.ok()) {
          s = writer->Close();
        }
        results[t] = s;
      });
    }
    for (std::thread& t : threads) {
      t.join();
    }
    int winner = -1;
    for (int t = 0; t < kThreads; ++t) {
      if (results[t].ok()) {
        EXPECT_EQ(winner, -1) << "two winners in round " << round;
        winner = t;
      } else {
        EXPECT_ALREADY_EXISTS(results[t]);
      }
    }
    ASSERT_NE(winner, -1) << "no winner in round " << round;
    EXPECT_EQ(GetOrDie(key), "writer " + std::to_string(winner));
  }
}

// --------------------------------------------------------------- deleting

TEST_P(ObjectStoreContractTest, DeleteRemovesTheObject) {
  ASSERT_OK(store_->Put("a", "1"));
  ASSERT_OK(store_->Put("b", "2"));
  ASSERT_OK(store_->Delete("a"));
  std::string data;
  EXPECT_NOT_FOUND(store_->Get("a", &data));
  EXPECT_EQ(ListKeys(""), std::vector<std::string>{"b"});
}

TEST_P(ObjectStoreContractTest, DeleteOfAMissingObjectSucceeds) {
  EXPECT_OK(store_->Delete("never"));
  EXPECT_OK(store_->Delete("never/was/here"));
  ASSERT_OK(store_->Put("k", "v"));
  ASSERT_OK(store_->Delete("k"));
  EXPECT_OK(store_->Delete("k"));
}

TEST_P(ObjectStoreContractTest, DeleteManyRemovesTheObjectsAndNoOther) {
  std::vector<std::string> keys;
  for (int i = 0; i < 20; ++i) {
    keys.push_back("d/" + test::NumberKey(i));
    ASSERT_OK(store_->Put(keys.back(), "v"));
  }
  // What XML escapes, and what it cannot hold at all (U+FFFE, U+FFFF).
  for (const char* key : {"d/a&b<c>\"d'", "d/ space ", "d/\xef\xbf\xbe",
                          "d/\xef\xbf\xbf", "d/\xe6\x97\xa5"}) {
    keys.push_back(key);
    ASSERT_OK(store_->Put(key, "v"));
  }
  ASSERT_OK(store_->Put("d", "stays"));
  ASSERT_OK(store_->Put("d/a", "stays"));
  // Missing objects and a key named twice are no errors.
  keys.push_back("d/never");
  keys.push_back(keys.front());
  std::vector<std::string> failed = {"stale"};
  ASSERT_OK(store_->DeleteMany(keys, &failed));
  EXPECT_TRUE(failed.empty());
  EXPECT_EQ(ListKeys(""), (std::vector<std::string>{"d", "d/a"}));
  std::string data;
  EXPECT_NOT_FOUND(store_->Get(keys.front(), &data));
  ASSERT_OK(store_->DeleteMany(keys, nullptr));
  ASSERT_OK(store_->DeleteMany({}, &failed));
  ASSERT_OK(store_->DeleteMany({"d"}, &failed));
  EXPECT_EQ(ListKeys(""), std::vector<std::string>{"d/a"});
}

TEST_P(ObjectStoreContractTest, DeleteManyWithAnInvalidKeyDeletesNothing) {
  ASSERT_OK(store_->Put("a", "1"));
  ASSERT_OK(store_->Put("b", "2"));
  const std::vector<std::string> keys = {"a", "", "b"};
  std::vector<std::string> failed;
  EXPECT_INVALID_ARGUMENT(store_->DeleteMany(keys, &failed));
  EXPECT_EQ(failed, keys);
  EXPECT_INVALID_ARGUMENT(store_->DeleteMany({"a\n"}, nullptr));
  EXPECT_EQ(ListKeys(""), (std::vector<std::string>{"a", "b"}));
}

TEST_P(ObjectStoreContractTest, DeletedKeyIsFreeForIfAbsent) {
  ASSERT_OK(store_->Put("k", "old", WriteMode::kIfAbsent));
  ASSERT_OK(store_->Delete("k"));
  ASSERT_OK(store_->Put("k", "new", WriteMode::kIfAbsent));
  EXPECT_EQ(GetOrDie("k"), "new");
}

// ---------------------------------------------------------------- listing

TEST_P(ObjectStoreContractTest, ListReturnsKeysInByteOrderWithSizes) {
  const std::vector<std::string> keys = {
      "b", "a", "B", "a/b", "a/a", "ab", "a-", "\xd0\xba", "Z/z", "a/b/c"};
  for (const std::string& key : keys) {
    ASSERT_OK(store_->Put(key, std::string(key.size() * 3, 'v')));
  }
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_->List("", "", &objects));
  std::vector<std::string> sorted = keys;
  std::sort(sorted.begin(), sorted.end());
  EXPECT_EQ(Keys(objects), sorted);
  for (const ObjectInfo& o : objects) {
    EXPECT_EQ(o.size, o.key.size() * 3) << o.key;
  }
}

TEST_P(ObjectStoreContractTest, ListFiltersByPrefix) {
  for (const char* key :
       {"a", "a/x", "a/y/z", "a/yy", "ab/c", "b/a", "a/y", "a/"}) {
    ASSERT_OK(store_->Put(key, "v"));
  }
  EXPECT_EQ(ListKeys("a/"),
            (std::vector<std::string>{"a/", "a/x", "a/y", "a/y/z", "a/yy"}));
  EXPECT_EQ(ListKeys("a"), (std::vector<std::string>{"a", "a/", "a/x", "a/y",
                                                     "a/y/z", "a/yy", "ab/c"}));
  EXPECT_EQ(ListKeys("a/y"),
            (std::vector<std::string>{"a/y", "a/y/z", "a/yy"}));
  EXPECT_EQ(ListKeys("a/y/"), std::vector<std::string>{"a/y/z"});
  EXPECT_EQ(ListKeys("b"), std::vector<std::string>{"b/a"});
  EXPECT_EQ(ListKeys("a/y/z"), std::vector<std::string>{"a/y/z"});
  EXPECT_EQ(ListKeys("a/y/z/"), std::vector<std::string>{});
}

TEST_P(ObjectStoreContractTest, ListStartsAfterAKey) {
  for (const char* key : {"p/1", "p/2", "p/3", "q/1"}) {
    ASSERT_OK(store_->Put(key, "v"));
  }
  EXPECT_EQ(ListKeys("p/", "p/1"), (std::vector<std::string>{"p/2", "p/3"}));
  EXPECT_EQ(ListKeys("p/", "p/15"), (std::vector<std::string>{"p/2", "p/3"}));
  EXPECT_EQ(ListKeys("p/", "a"),
            (std::vector<std::string>{"p/1", "p/2", "p/3"}));
  EXPECT_EQ(ListKeys("p/", "p/3"), std::vector<std::string>{});
  EXPECT_EQ(ListKeys("p/", "z"), std::vector<std::string>{});
  EXPECT_EQ(ListKeys("", "p/3"), std::vector<std::string>{"q/1"});
}

TEST_P(ObjectStoreContractTest, ListOfAnAbsentPrefixIsEmpty) {
  ASSERT_OK(store_->Put("x/1", "v"));
  std::vector<ObjectInfo> objects = {{"stale", 1}};
  ASSERT_OK(store_->List("y/", "", &objects));
  EXPECT_TRUE(objects.empty());
  ASSERT_OK(store_->List("x/1/2/3/", "", &objects));
  EXPECT_TRUE(objects.empty());
}

TEST_P(ObjectStoreContractTest, ManyObjectsUnderManyPrefixes) {
  std::vector<std::string> all;
  for (int dir = 0; dir < 5; ++dir) {
    for (int i = 0; i < 40; ++i) {
      const std::string key =
          "d" + std::to_string(dir) + "/" + std::to_string(i);
      ASSERT_OK(store_->Put(key, key));
      all.push_back(key);
    }
  }
  std::sort(all.begin(), all.end());
  EXPECT_EQ(ListKeys(""), all);
  EXPECT_EQ(ListKeys("d3/").size(), 40u);
  EXPECT_EQ(ListKeys("d3/1").size(), 11u);  // 1, 10..19
}

// -------------------------------------------------------------------- keys

TEST_P(ObjectStoreContractTest, KeysDifferingOnlyInCaseAreDistinct) {
  ASSERT_OK(store_->Put("Key", "1"));
  ASSERT_OK(store_->Put("key", "2"));
  ASSERT_OK(store_->Put("KEY", "3", WriteMode::kIfAbsent));
  EXPECT_EQ(GetOrDie("Key"), "1");
  EXPECT_EQ(GetOrDie("key"), "2");
  EXPECT_EQ(GetOrDie("KEY"), "3");
  EXPECT_EQ(ListKeys(""), (std::vector<std::string>{"KEY", "Key", "key"}));
}

TEST_P(ObjectStoreContractTest, UnusualKeysRoundTrip) {
  // Names Windows reserves or alters, path syntax, the escape character.
  std::vector<std::string> keys = {
      "con",   "nul.txt", "COM1", "a.",      "a ",
      " a",    ".",       "..",   "a/./b",   "a/../b",
      "/lead", "trail/",  "a//b", "%41",     "x%",
      "%",     "a\\b",    "c:d",  "*?<>|\"", "\xe6\x97\xa5/\xf0\x9f\x98\x80",
  };
  if (GetParam() == "s3-remote") {
    // Services other than Amazon S3 may refuse keys with path syntax.
    std::erase_if(keys, [](const std::string& k) {
      return k == "." || k == ".." || k.find("/.") != std::string::npos ||
             k.find("//") != std::string::npos || k.front() == '/' ||
             k.back() == '/';
    });
  }
  for (const std::string& key : keys) {
    ASSERT_OK(store_->Put(key, "value of " + key)) << key;
  }
  for (const std::string& key : keys) {
    EXPECT_EQ(GetOrDie(key), "value of " + key);
  }
  std::vector<std::string> sorted = keys;
  std::sort(sorted.begin(), sorted.end());
  EXPECT_EQ(ListKeys(""), sorted);
}

TEST_P(ObjectStoreContractTest, AKeyAndKeysBelowItCoexist) {
  ASSERT_OK(store_->Put("a", "1"));
  ASSERT_OK(store_->Put("a/b", "2"));
  ASSERT_OK(store_->Put("a/b/c", "3"));
  EXPECT_EQ(GetOrDie("a"), "1");
  EXPECT_EQ(GetOrDie("a/b"), "2");
  EXPECT_EQ(GetOrDie("a/b/c"), "3");
  ASSERT_OK(store_->Delete("a/b"));
  EXPECT_EQ(ListKeys(""), (std::vector<std::string>{"a", "a/b/c"}));
}

TEST_P(ObjectStoreContractTest, LongestKeyIsAccepted) {
  if (GetParam() == "s3-remote") {
    GTEST_SKIP() << "the remote store puts a prefix in front of each key";
  }
#if defined(_WIN32)
  if (GetParam() == "local") {
    GTEST_SKIP() << "the local store refuses paths beyond MAX_PATH; see "
                    "LocalObjectStoreTest.PathsBeyondMaxPathAreRefused";
  }
#endif
  std::string key;
  while (key.size() < kMaxObjectKeySize) {
    key +=
        std::string(std::min<size_t>(63, kMaxObjectKeySize - key.size()), 'k');
    if (key.size() < kMaxObjectKeySize) {
      key += '/';
    }
  }
  ASSERT_EQ(key.size(), kMaxObjectKeySize);
  ASSERT_OK(store_->Put(key, "v"));
  EXPECT_EQ(GetOrDie(key), "v");
  EXPECT_EQ(ListKeys(key.substr(0, 100)), std::vector<std::string>{key});
}

TEST_P(ObjectStoreContractTest, InvalidKeysAreRefusedAndChangeNothing) {
  const std::vector<std::string> bad = {
      "",
      std::string(kMaxObjectKeySize + 1, 'k'),
      "a\nb",
      std::string("a\0b", 3),
      "a\x7f",
      "\xff",              // not UTF-8 at all
      "\xc0\xaf",          // overlong "/"
      "\xed\xa0\x80",      // a surrogate
      "\xe2\x82",          // cut short
      "\xf4\x90\x80\x80",  // above U+10FFFF
  };
  for (const std::string& key : bad) {
    std::unique_ptr<ObjectWriter> writer;
    EXPECT_INVALID_ARGUMENT(
        store_->NewWriter(key, WriteMode::kOverwrite, &writer));
    EXPECT_EQ(writer, nullptr);
    std::string data;
    EXPECT_INVALID_ARGUMENT(store_->GetRange(key, 0, 1, &data));
    uint64_t size = 0;
    EXPECT_INVALID_ARGUMENT(store_->GetSize(key, &size));
    EXPECT_INVALID_ARGUMENT(store_->Delete(key));
    EXPECT_INVALID_ARGUMENT(store_->Put(key, "v"));
  }
  EXPECT_TRUE(ListKeys("").empty());
}

TEST_P(ObjectStoreContractTest, ListRefusesInvalidArguments) {
  std::vector<ObjectInfo> objects;
  EXPECT_INVALID_ARGUMENT(store_->List("a\nb", "", &objects));
  EXPECT_INVALID_ARGUMENT(store_->List("", "\xff", &objects));
  EXPECT_INVALID_ARGUMENT(
      store_->List(std::string(kMaxObjectKeySize + 1, 'p'), "", &objects));
}

// ------------------------------------------------------------ concurrency

TEST_P(ObjectStoreContractTest, ThreadsWritingTheirOwnKeysSeeTheirOwnData) {
  constexpr int kThreads = 4;
  std::vector<std::thread> threads;
  std::atomic<int> failures{0};
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 50; ++i) {
        const std::string key =
            "t" + std::to_string(t) + "/" + std::to_string(i);
        const std::string value = key + " = " + std::to_string(i * t);
        std::string read;
        if (!store_->Put(key, value).ok() || !store_->Get(key, &read).ok() ||
            read != value) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(ListKeys("").size(), size_t{kThreads} * 50);
}

TEST_P(ObjectStoreContractTest, ReaderSeesAWholeObjectWhileItIsReplaced) {
  constexpr size_t kSize = 64 << 10;
  ASSERT_OK(store_->Put("k", std::string(kSize, 'a')));
  std::atomic<bool> stop{false};
  std::atomic<int> torn{0};
  std::atomic<int> reads{0};
  std::thread reader([&] {
    while (!stop.load()) {
      std::string data;
      Status s = store_->Get("k", &data);
      if (!s.ok()) {
        continue;  // a replace may make a read fail; it must not tear it
      }
      reads.fetch_add(1);
      const size_t want =
          data.empty() ? 0 : (data[0] == 'a' ? kSize : kSize / 2);
      if (data.size() != want ||
          data.find_first_not_of(data[0]) != std::string::npos) {
        torn.fetch_add(1);
      }
    }
  });
  // Until the reader has read as well: in memory, 200 writes may be over
  // before its thread runs.
  const auto until =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (int i = 0; i < 200 || (reads.load() < 20 &&
                              std::chrono::steady_clock::now() < until);
       ++i) {
    const bool big = i % 2 == 0;
    EXPECT_OK(store_->Put(
        "k", std::string(big ? kSize : kSize / 2, big ? 'a' : 'b')));
  }
  stop.store(true);
  reader.join();
  EXPECT_EQ(torn.load(), 0);
  EXPECT_GT(reads.load(), 0);
}

// ===========================================================================
// CheckObjectKey
// ===========================================================================

TEST(ObjectKeyTest, CheckObjectKeyFollowsTheContract) {
  EXPECT_OK(CheckObjectKey("a"));
  EXPECT_OK(CheckObjectKey("db/sst/000001.sst"));
  EXPECT_OK(CheckObjectKey("\xd0\xba\xd0\xbb\xd1\x8e\xd1\x87"));  // "ключ"
  EXPECT_OK(CheckObjectKey("\xf0\x9f\x98\x80"));
  EXPECT_OK(CheckObjectKey("\xef\xbf\xbf"));      // U+FFFF
  EXPECT_OK(CheckObjectKey("\xf4\x8f\xbf\xbf"));  // U+10FFFF
  EXPECT_OK(CheckObjectKey(std::string(kMaxObjectKeySize, 'k')));
  EXPECT_INVALID_ARGUMENT(CheckObjectKey(""));
  EXPECT_INVALID_ARGUMENT(
      CheckObjectKey(std::string(kMaxObjectKeySize + 1, 'k')));
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\t"));
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\x80"));
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\xe0\x80\xaf"));      // overlong
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\xf0\x80\x80\xaf"));  // overlong
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\xf5\x80\x80\x80"));
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\xf0\x9f\x98"));  // cut short
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\xc3"));          // cut short
  EXPECT_INVALID_ARGUMENT(CheckObjectKey("\xc3\x28"));  // not a continuation
}

// ===========================================================================
// The local store
// ===========================================================================

class LocalObjectStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = NewTempDir("local");
    ASSERT_OK(Open(&store_));
  }
  void TearDown() override {
    store_.reset();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  Status Open(std::unique_ptr<ObjectStore>* store) const {
    return NewLocalObjectStore(dir_.generic_string(), store);
  }

  size_t TempFileCount() const {
    size_t n = 0;
    for ([[maybe_unused]] const auto& entry :
         fs::directory_iterator(dir_ / "tmp")) {
      ++n;
    }
    return n;
  }

  fs::path dir_;
  std::unique_ptr<ObjectStore> store_;
};

TEST_F(LocalObjectStoreTest, ObjectsSurviveTheStore) {
  ASSERT_OK(store_->Put("db/a", "1"));
  ASSERT_OK(store_->Put("db/b", "2"));
  store_.reset();
  ASSERT_OK(Open(&store_));
  std::string data;
  ASSERT_OK(store_->Get("db/b", &data));
  EXPECT_EQ(data, "2");
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_->List("", "", &objects));
  EXPECT_EQ(Keys(objects), (std::vector<std::string>{"db/a", "db/b"}));
}

TEST_F(LocalObjectStoreTest, StoresOnOneDirectorySeeEachOther) {
  std::unique_ptr<ObjectStore> other;
  ASSERT_OK(Open(&other));
  ASSERT_OK(store_->Put("k", "from the first"));
  std::string data;
  ASSERT_OK(other->Get("k", &data));
  EXPECT_EQ(data, "from the first");
  EXPECT_ALREADY_EXISTS(other->Put("k", "x", WriteMode::kIfAbsent));
  ASSERT_OK(other->Delete("k"));
  EXPECT_NOT_FOUND(store_->Get("k", &data));
}

TEST_F(LocalObjectStoreTest, IfAbsentRaceAcrossStoresHasOneWinner) {
  constexpr int kStores = 6;
  std::vector<std::unique_ptr<ObjectStore>> stores(kStores);
  for (auto& s : stores) {
    ASSERT_OK(Open(&s));
  }
  for (int round = 0; round < 10; ++round) {
    const std::string key = "manifest/" + std::to_string(round);
    std::vector<Status> results(kStores);
    std::vector<std::thread> threads;
    for (int i = 0; i < kStores; ++i) {
      threads.emplace_back([&, i] {
        results[i] =
            stores[i]->Put(key, std::to_string(i), WriteMode::kIfAbsent);
      });
    }
    for (std::thread& t : threads) {
      t.join();
    }
    int winners = 0;
    for (const Status& s : results) {
      if (s.ok()) {
        ++winners;
      } else {
        EXPECT_ALREADY_EXISTS(s);
      }
    }
    EXPECT_EQ(winners, 1) << key;
  }
}

TEST_F(LocalObjectStoreTest, NoTemporaryFileOutlivesItsWriter) {
  ASSERT_OK(store_->Put("a", "1"));
  ASSERT_OK(store_->Put("a", "2"));
  ASSERT_OK(store_->Put("b", "1", WriteMode::kIfAbsent));
  EXPECT_ALREADY_EXISTS(store_->Put("b", "2", WriteMode::kIfAbsent));
  {
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("c", WriteMode::kOverwrite, &writer));
    ASSERT_OK(writer->Append("abandoned"));
    EXPECT_EQ(TempFileCount(), 1u);
  }
  EXPECT_EQ(TempFileCount(), 0u);
}

TEST_F(LocalObjectStoreTest, StaleTemporaryFilesAreRemovedWhenAStoreOpens) {
  const fs::path stale = dir_ / "tmp" / "stale.tmp";
  const fs::path fresh = dir_ / "tmp" / "fresh.tmp";
  ASSERT_OK(WriteStringToFile(Env::Default(), "x", stale.generic_string()));
  ASSERT_OK(WriteStringToFile(Env::Default(), "x", fresh.generic_string()));
  fs::last_write_time(stale,
                      fs::file_time_type::clock::now() - std::chrono::hours(2));
  std::unique_ptr<ObjectStore> other;
  ASSERT_OK(Open(&other));
  EXPECT_FALSE(fs::exists(stale));
  EXPECT_TRUE(fs::exists(fresh));  // perhaps a writer of another process
  std::vector<ObjectInfo> objects;
  ASSERT_OK(other->List("", "", &objects));
  EXPECT_TRUE(objects.empty());
}

TEST_F(LocalObjectStoreTest, NamesOnDiskAreEscaped) {
  ASSERT_OK(store_->Put("Con/a.B", "v"));
  EXPECT_TRUE(fs::is_regular_file(dir_ / "objects" / "%43on.d" / "a%2E%42.o"));
}

TEST_F(LocalObjectStoreTest, AKeyPartTooLongOnceEscapedIsRefused) {
#if !defined(_WIN32)  // there such paths are beyond MAX_PATH
  // "." is escaped to three bytes: 80 of them fit, 81 do not.
  ASSERT_OK(store_->Put(std::string(80, '.'), "v"));
  ASSERT_OK(store_->Put(std::string(kMaxLocalKeyPartSize, 'x') + "/y", "v"));
#endif
  std::string data;
  EXPECT_INVALID_ARGUMENT(store_->Put(std::string(81, '.'), "v"));
  EXPECT_INVALID_ARGUMENT(
      store_->Put("a/" + std::string(kMaxLocalKeyPartSize + 1, 'x'), "v"));
  EXPECT_INVALID_ARGUMENT(
      store_->Get(std::string(kMaxLocalKeyPartSize + 1, 'x'), &data));
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_->List(std::string(kMaxLocalKeyPartSize + 1, 'x') + "/", "",
                         &objects));
  EXPECT_TRUE(objects.empty());
}

TEST_F(LocalObjectStoreTest, PathsBeyondMaxPathAreRefused) {
#if defined(_WIN32)
  const std::string deep = std::string(100, 'd') + "/" + std::string(100, 'e') +
                           "/" + std::string(100, 'f');
  EXPECT_INVALID_ARGUMENT(store_->Put(deep, "v"));
  std::string data;
  EXPECT_INVALID_ARGUMENT(store_->Get(deep, &data));
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_->List(deep + "/", "", &objects));
  EXPECT_TRUE(objects.empty());
#else
  GTEST_SKIP() << "only Windows limits the length of a path";
#endif
}

TEST_F(LocalObjectStoreTest, StrayFilesAreNotListed) {
  ASSERT_OK(store_->Put("k", "v"));
  // Not one of these is a name the store gives an object: %61 escapes the
  // plain "a", %2e has a small hex digit, %4 is cut short, x.d is a file.
  for (const char* name :
       {"notes.txt", "A.o", "%2e.o", "%4.o", "%61.o", "x.d"}) {
    ASSERT_OK(WriteStringToFile(Env::Default(), "x",
                                (dir_ / "objects" / name).generic_string()));
  }
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_->List("", "", &objects));
  EXPECT_EQ(Keys(objects), std::vector<std::string>{"k"});
}

TEST_F(LocalObjectStoreTest, OpeningOnAFileFails) {
  const fs::path file = dir_ / "a-file";
  ASSERT_OK(WriteStringToFile(Env::Default(), "x", file.generic_string()));
  std::unique_ptr<ObjectStore> store;
  EXPECT_IO_ERROR(NewLocalObjectStore(file.generic_string(), &store));
  EXPECT_EQ(store, nullptr);
}

// ===========================================================================
// The fault-injecting store
// ===========================================================================

class FaultObjectStoreTest : public ::testing::Test {
 protected:
  std::unique_ptr<ObjectStore> base_ = NewMemObjectStore();
  FaultInjectionObjectStore store_{base_.get()};
};

TEST_F(FaultObjectStoreTest, FailNthCallFailsEachRequestOnce) {
  ASSERT_OK(base_->Put("k", "v"));
  // One request of each kind; fail each in turn.
  const auto run = [&]() -> Status {
    std::string data;
    uint64_t size = 0;
    std::vector<ObjectInfo> objects;
    Status s = store_.Put("w", "x");
    if (s.ok()) s = store_.Get("k", &data);
    if (s.ok()) s = store_.GetSize("k", &size);
    if (s.ok()) s = store_.List("", "", &objects);
    if (s.ok()) s = store_.Delete("w");
    return s;
  };
  for (uint64_t k = 1;; ++k) {
    store_.FailNthCall(k);
    const Status s = run();
    if (!store_.fault_injected()) {
      ASSERT_OK(s);
      EXPECT_EQ(k, 6u);  // five requests, then a run without a fault
      break;
    }
    EXPECT_IO_ERROR(s) << "request " << k;
  }
}

TEST_F(FaultObjectStoreTest, AFailedWriteThatWasDroppedChangesNothing) {
  store_.SetFailing(ObjectOp::kWrite, true);
  EXPECT_IO_ERROR(store_.Put("k", "v"));
  std::string data;
  EXPECT_NOT_FOUND(base_->Get("k", &data));
}

TEST_F(FaultObjectStoreTest, AFailedWriteWhoseAnswerWasLostTookEffect) {
  store_.SetLoseAnswers(true);
  store_.FailNthCall(1);
  EXPECT_IO_ERROR(store_.Put("manifest/1", "v", WriteMode::kIfAbsent));
  std::string data;
  ASSERT_OK(base_->Get("manifest/1", &data));
  EXPECT_EQ(data, "v");
  // The retry the contract warns about: its own first attempt took the key.
  EXPECT_ALREADY_EXISTS(store_.Put("manifest/1", "v", WriteMode::kIfAbsent));
}

TEST_F(FaultObjectStoreTest, AFailedDeleteWhoseAnswerWasLostTookEffect) {
  ASSERT_OK(base_->Put("k", "v"));
  store_.SetLoseAnswers(true);
  store_.SetFailing(ObjectOp::kDelete, true);
  EXPECT_IO_ERROR(store_.Delete("k"));
  std::string data;
  EXPECT_NOT_FOUND(base_->Get("k", &data));
  store_.SetLoseAnswers(false);
  ASSERT_OK(base_->Put("k", "v"));
  EXPECT_IO_ERROR(store_.Delete("k"));
  EXPECT_OK(base_->Get("k", &data));
}

TEST_F(FaultObjectStoreTest, DeleteManyIsOneRequestThatCanFail) {
  const std::vector<std::string> keys = {"a", "b", "c"};
  const auto put_all = [&] {
    for (const std::string& key : keys) {
      ASSERT_OK(base_->Put(key, "v"));
    }
  };
  std::vector<std::string> failed;
  std::vector<ObjectInfo> left;
  put_all();
  store_.FailNthCall(1);
  EXPECT_IO_ERROR(store_.DeleteMany(keys, &failed));
  EXPECT_EQ(failed, keys);
  ASSERT_OK(base_->List("", "", &left));
  EXPECT_EQ(Keys(left), keys);

  store_.SetLoseAnswers(true);
  store_.FailNthCall(1);
  EXPECT_IO_ERROR(store_.DeleteMany(keys, &failed));
  EXPECT_EQ(failed, keys);
  ASSERT_OK(base_->List("", "", &left));
  EXPECT_TRUE(left.empty());

  store_.ClearFaults();
  put_all();
  store_.SetUndeletable("b");
  EXPECT_IO_ERROR(store_.DeleteMany(keys, &failed));
  EXPECT_EQ(failed, std::vector<std::string>{"b"});
  ASSERT_OK(base_->List("", "", &left));
  EXPECT_EQ(Keys(left), std::vector<std::string>{"b"});
  EXPECT_EQ(store_.requests(ObjectOp::kDelete), 3u);
}

// The default of ObjectStore::DeleteMany, on a store that only has Delete.
TEST_F(FaultObjectStoreTest, DeleteManyByDefaultGoesOnAfterAnError) {
  class OnlyDelete final : public ObjectStore {
   public:
    explicit OnlyDelete(ObjectStore* target) : target_(target) {}
    Status NewWriter(const std::string& key, WriteMode mode,
                     std::unique_ptr<ObjectWriter>* result) override {
      return target_->NewWriter(key, mode, result);
    }
    Status GetRange(const std::string& key, uint64_t offset, size_t n,
                    std::string* data) override {
      return target_->GetRange(key, offset, n, data);
    }
    Status GetSize(const std::string& key, uint64_t* size) override {
      return target_->GetSize(key, size);
    }
    Status List(const std::string& prefix, const std::string& start_after,
                std::vector<ObjectInfo>* result) override {
      return target_->List(prefix, start_after, result);
    }
    Status Delete(const std::string& key) override {
      return target_->Delete(key);
    }

   private:
    ObjectStore* const target_;
  } plain(&store_);
  for (const char* key : {"a", "b", "c"}) {
    ASSERT_OK(base_->Put(key, "v"));
  }
  store_.SetUndeletable("a");
  std::vector<std::string> failed;
  const Status s = plain.DeleteMany({"a", "b", "c"}, &failed);
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("a: "), std::string::npos) << s.to_string();
  EXPECT_EQ(failed, std::vector<std::string>{"a"});
  EXPECT_EQ(store_.requests(ObjectOp::kDelete), 3u);
  std::vector<ObjectInfo> left;
  ASSERT_OK(base_->List("", "", &left));
  EXPECT_EQ(Keys(left), std::vector<std::string>{"a"});
}

TEST_F(FaultObjectStoreTest, FailedReadsLeaveTheirOutputsEmpty) {
  ASSERT_OK(base_->Put("k", "v"));
  store_.SetFailing(ObjectOp::kRead, true);
  store_.SetFailing(ObjectOp::kGetSize, true);
  store_.SetFailing(ObjectOp::kList, true);
  std::string data = "stale";
  EXPECT_IO_ERROR(store_.Get("k", &data));
  EXPECT_EQ(data, "");
  uint64_t size = 7;
  EXPECT_IO_ERROR(store_.GetSize("k", &size));
  EXPECT_EQ(size, 0u);
  std::vector<ObjectInfo> objects = {{"stale", 1}};
  EXPECT_IO_ERROR(store_.List("", "", &objects));
  EXPECT_TRUE(objects.empty());
  store_.ClearFaults();
  EXPECT_OK(store_.Get("k", &data));
}

TEST_F(FaultObjectStoreTest, RequestsAndBytesAreCounted) {
  ASSERT_OK(store_.Put("a", "12345"));
  ASSERT_OK(store_.Put("b", "123"));
  std::string data;
  ASSERT_OK(store_.GetRange("a", 1, 2, &data));
  ASSERT_OK(store_.Get("b", &data));
  uint64_t size = 0;
  ASSERT_OK(store_.GetSize("a", &size));
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_.List("", "", &objects));
  ASSERT_OK(store_.Delete("a"));
  EXPECT_EQ(store_.requests(ObjectOp::kWrite), 2u);
  EXPECT_EQ(store_.requests(ObjectOp::kRead), 2u);
  EXPECT_EQ(store_.requests(ObjectOp::kGetSize), 1u);
  EXPECT_EQ(store_.requests(ObjectOp::kList), 1u);
  EXPECT_EQ(store_.requests(ObjectOp::kDelete), 1u);
  EXPECT_EQ(store_.bytes_written(), 8u);
  EXPECT_EQ(store_.bytes_read(), 5u);
  store_.ResetCounters();
  EXPECT_EQ(store_.requests(ObjectOp::kWrite), 0u);
  EXPECT_EQ(store_.bytes_read(), 0u);
}

TEST_F(FaultObjectStoreTest, HookRunsBeforeEveryRequest) {
  std::vector<std::string> seen;
  store_.SetHook([&](ObjectOp op, const std::string& key) {
    seen.push_back(std::to_string(static_cast<int>(op)) + ":" + key);
  });
  ASSERT_OK(store_.Put("k", "v"));
  std::string data;
  ASSERT_OK(store_.Get("k", &data));
  std::vector<ObjectInfo> objects;
  ASSERT_OK(store_.List("p/", "", &objects));
  EXPECT_EQ(seen, (std::vector<std::string>{"0:k", "1:k", "3:p/"}));
}

TEST_F(FaultObjectStoreTest, HookCanLetAnotherWriterInFirst) {
  // Plays a second process that takes the key between this writer's open
  // and close: the close must lose.
  store_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kWrite) {
      base_->Put(key, "the other process", WriteMode::kIfAbsent).IgnoreError();
    }
  });
  EXPECT_ALREADY_EXISTS(store_.Put("manifest/7", "mine", WriteMode::kIfAbsent));
  std::string data;
  ASSERT_OK(base_->Get("manifest/7", &data));
  EXPECT_EQ(data, "the other process");
}

}  // namespace
}  // namespace lsm
