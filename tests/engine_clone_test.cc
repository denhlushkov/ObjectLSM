// Clones (StorageEngine::CloneCheckpoint; docs/OBJECT_STORE.md 8.4): a new
// database that starts with a checkpoint of another one, reads its tables
// where they are, and keeps them there through a checkpoint of its own,
// which it deletes once it uses none of them any more.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "db/object_log.h"
#include "engine_fixtures.h"
#include "fault_object_store.h"
#include "lsm/db.h"
#include "lsm/object_store.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm {
namespace {

using test::FaultInjectionObjectStore;
using test::KVMap;
using test::ObjectOp;
using test::ScanAll;

// Waits up to ten seconds for what a background thread does.
bool Eventually(const std::function<bool()>& done) {
  for (int i = 0; i < 1000 && !done(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

class CloneTest : public ::testing::Test {
 protected:
  CloneTest()
      : store_(NewMemObjectStore()),
        faults_(store_.get()),
        clone_faults_(store_.get()) {}

  // A writer of the database at prefix, which deletes garbage at once.
  Options OptionsAt(const std::string& prefix) {
    Options options = test::SmallOptions(nullptr);
    options.object_store = &faults_;
    options.object_prefix = prefix;
    options.wal_upload_interval_ms = 0;
    options.object_gc_delay_ms = 0;
    test::TurnOffAutomaticCompaction(&options);
    return options;
  }
  std::unique_ptr<StorageEngine> Open(const std::string& prefix) {
    std::unique_ptr<StorageEngine> db;
    EXPECT_OK(StorageEngine::Open("", OptionsAt(prefix), &db));
    return db;
  }
  Status Clone(const std::string& source, const std::string& checkpoint,
               const std::string& prefix) {
    Options options = OptionsAt(prefix);
    options.object_store = &clone_faults_;
    return StorageEngine::CloneCheckpoint(options, source, checkpoint);
  }

  // n writes into db, a fifth of them deletes, recorded in *model.
  static void Write(StorageEngine* db, KVMap* model, int n, uint64_t seed,
                    const std::string& tag = "") {
    Random rnd(seed);
    for (int i = 0; i < n; ++i) {
      const std::string key = test::NumberKey(rnd.Uniform(n));
      if (rnd.OneIn(5)) {
        ASSERT_OK(db->Delete(key));
        model->erase(key);
      } else {
        const std::string value = tag + test::RandomString(&rnd, 40);
        ASSERT_OK(db->Put(key, value));
        (*model)[key] = value;
      }
    }
  }

  std::vector<std::string> Checkpoints(const std::string& prefix) {
    std::vector<std::string> names;
    std::vector<ObjectInfo> list;
    EXPECT_OK(store_->List(prefix + "checkpoint/", "", &list));
    for (const ObjectInfo& object : list) {
      names.push_back(object.key.substr(prefix.size() + 11));
    }
    return names;
  }
  // The anchors in prefix: the checkpoints that clones made.
  size_t Anchors(const std::string& prefix) {
    const auto names = Checkpoints(prefix);
    return std::count_if(names.begin(), names.end(), [](const auto& name) {
      return name.starts_with("clone-");
    });
  }
  size_t TableObjects(const std::string& prefix) {
    std::vector<ObjectInfo> list;
    EXPECT_OK(store_->List(prefix + "sst/", "", &list));
    return list.size();
  }

  std::unique_ptr<ObjectStore> store_;
  FaultInjectionObjectStore faults_;
  // Of CloneCheckpoint alone, which no thread of an engine uses.
  FaultInjectionObjectStore clone_faults_;
};

TEST_F(CloneTest, StartsWithTheCheckpointAndGoesItsOwnWay) {
  auto source = Open("p/");
  KVMap source_model;
  Write(source.get(), &source_model, 300, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  const KVMap at_a = source_model;
  const size_t source_tables = TableObjects("p/");
  const uint64_t sequence = source->GetStats().last_sequence;

  ASSERT_OK(Clone("p/", "a", "c/"));
  EXPECT_EQ(TableObjects("c/"), 0u) << "no table is copied";
  EXPECT_EQ(Anchors("p/"), 1u);
  auto clone = Open("c/");
  EXPECT_EQ(ScanAll(clone.get()), at_a);
  EXPECT_EQ(clone->GetStats().last_sequence, sequence);
  ASSERT_OK(clone->CheckInvariants());

  KVMap clone_model = at_a;
  Write(clone.get(), &clone_model, 300, 2, "clone");
  Write(source.get(), &source_model, 300, 3, "source");
  EXPECT_EQ(ScanAll(clone.get()), clone_model);
  EXPECT_EQ(ScanAll(source.get()), source_model);
  clone = Open("c/");  // the next writer reads the tables where they are
  EXPECT_EQ(ScanAll(clone.get()), clone_model);

  // Once its compaction replaced them, and their garbage is due, the clone
  // lets the source's tables go, which it never deletes.
  ASSERT_OK(clone->CompactAll());
  EXPECT_TRUE(Eventually([&] { return Anchors("p/") == 0; }));
  EXPECT_GE(TableObjects("p/"), source_tables);
  EXPECT_EQ(ScanAll(clone.get()), clone_model);
  ASSERT_OK(clone->CheckInvariants());
  ASSERT_OK(source->CheckInvariants());
  clone = Open("c/");
  EXPECT_EQ(ScanAll(clone.get()), clone_model);
}

// The source deletes the checkpoint and compacts: the anchor keeps the
// tables for the clone.
TEST_F(CloneTest, SourceKeepsTheTablesForTheClone) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 300, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  const KVMap at_a = model;
  ASSERT_OK(Clone("p/", "a", "c/"));
  ASSERT_OK(source->DeleteCheckpoint("a"));  // finds the anchor
  Write(source.get(), &model, 300, 2);
  ASSERT_OK(source->CompactAll());
  ASSERT_OK(source->Close());  // deletes the garbage that is due
  source = Open("p/");
  Write(source.get(), &model, 100, 3);
  ASSERT_OK(source->CompactAll());
  ASSERT_OK(source->Close());

  auto clone = Open("c/");
  EXPECT_EQ(ScanAll(clone.get()), at_a);
  // Once it lets them go, the source's next Open deletes them.
  ASSERT_OK(clone->CompactAll());
  EXPECT_TRUE(Eventually([&] { return Anchors("p/") == 0; }));
  source = Open("p/");
  const EngineStats stats = source->GetStats();
  EXPECT_EQ(TableObjects("p/"), stats.level0_files + stats.level1_files);
  EXPECT_EQ(ScanAll(source.get()), model);
}

// A clone of a clone has two origins: an anchor in each keeps its tables,
// also once the clone between them let the first one go.
TEST_F(CloneTest, CloneOfACloneKeepsTablesInEachOrigin) {
  auto p = Open("p/");
  KVMap model;
  Write(p.get(), &model, 300, 1);
  ASSERT_OK(p->CreateCheckpoint("a"));
  ASSERT_OK(Clone("p/", "a", "c/"));
  auto c = Open("c/");
  Write(c.get(), &model, 100, 2, "c");
  ASSERT_OK(c->CreateCheckpoint("b"));  // tables of p and of c
  const KVMap at_b = model;
  ASSERT_OK(Clone("c/", "b", "d/"));
  EXPECT_EQ(Anchors("p/"), 2u);
  EXPECT_EQ(Anchors("c/"), 1u);

  // c compacts and deletes b: the anchor of d in c, a copy of b, still
  // uses tables of p, so c keeps its anchor there.
  Write(c.get(), &model, 100, 3, "c");
  ASSERT_OK(c->CompactAll());
  ASSERT_OK(c->DeleteCheckpoint("b"));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_EQ(Anchors("p/"), 2u);

  // p and c go on and delete what they can; d still reads b.
  ASSERT_OK(p->DeleteCheckpoint("a"));
  ASSERT_OK(p->CompactAll());
  ASSERT_OK(p->Close());
  ASSERT_OK(c->Close());
  auto d = Open("d/");
  EXPECT_EQ(ScanAll(d.get()), at_b);
  ASSERT_OK(d->CheckInvariants());

  // d compacts: it lets both go. c learns of it when it lists its
  // checkpoints, at Open here, and lets p go.
  ASSERT_OK(d->CompactAll());
  EXPECT_TRUE(
      Eventually([&] { return Anchors("p/") == 1 && Anchors("c/") == 0; }));
  EXPECT_EQ(ScanAll(d.get()), at_b);
  c = Open("c/");
  EXPECT_TRUE(Eventually([&] { return Anchors("p/") == 0; }));
}

// d, a clone of c that is a clone of p, replaces the tables of c but not
// those of p, and lets c go; then c lets p go. d's own anchor in p keeps
// the tables of p that it still reads.
TEST_F(CloneTest, CloneOfACloneHasItsOwnAnchorInTheFirstOrigin) {
  auto write_range = [](StorageEngine* db, KVMap* model, char range, int n,
                        const std::string& value) {
    for (int i = 0; i < n; ++i) {
      const std::string key = range + test::NumberKey(i);
      ASSERT_OK(db->Put(key, value));
      (*model)[key] = value;
    }
  };
  auto p = Open("p/");
  KVMap model;
  write_range(p.get(), &model, 'a', 200, std::string(40, 'p'));
  ASSERT_OK(p->CompactAll());  // Level 1, "a..."
  ASSERT_OK(p->CreateCheckpoint("a"));
  ASSERT_OK(Clone("p/", "a", "c/"));
  auto c = Open("c/");
  write_range(c.get(), &model, 'z', 200, std::string(40, 'c'));
  ASSERT_OK(c->CreateCheckpoint("b"));  // Level 0 of c, "z..."
  ASSERT_OK(Clone("c/", "b", "d/"));
  auto d = Open("d/");
  // Twice, so that the tables of c are rewritten, not only moved: the
  // tables of p, apart, stay.
  for (int round = 0; round < 2; ++round) {
    write_range(d.get(), &model, 'z', 200, "d" + std::to_string(round));
    ASSERT_OK(d->CompactAll());
  }
  EXPECT_TRUE(Eventually([&] { return Anchors("c/") == 0; }));
  EXPECT_EQ(Anchors("p/"), 2u);

  // c replaces the tables of p and deletes b: it lists the checkpoints,
  // finds the anchor of d gone, and lets p go.
  KVMap of_c;
  write_range(c.get(), &of_c, 'a', 200, "c");
  ASSERT_OK(c->CompactAll());
  ASSERT_OK(c->DeleteCheckpoint("b"));
  EXPECT_TRUE(Eventually([&] { return Anchors("p/") == 1; }));
  ASSERT_OK(p->DeleteCheckpoint("a"));
  write_range(p.get(), &model, 'a', 200, std::string(40, 'q'));
  ASSERT_OK(p->CompactAll());
  ASSERT_OK(p->Close());
  ASSERT_OK(d->Close());
  d = Open("d/");
  KVMap expected;
  for (const auto& [key, value] : model) {
    expected[key] = key[0] == 'a' ? std::string(40, 'p') : value;
  }
  EXPECT_EQ(ScanAll(d.get()), expected);
  ASSERT_OK(d->CheckInvariants());
}

TEST_F(CloneTest, ReplicasReadACloneAndItsCheckpoints) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 300, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  ASSERT_OK(Clone("p/", "a", "c/"));

  Options options = OptionsAt("c/");
  options.read_only = true;
  options.replica_refresh_ms = 0;
  std::unique_ptr<StorageEngine> replica;
  ASSERT_OK(StorageEngine::Open("", options, &replica));  // before any Open
  EXPECT_EQ(ScanAll(replica.get()), model);

  auto clone = Open("c/");
  Write(clone.get(), &model, 200, 2, "clone");
  ASSERT_OK(clone->FlushMemTable());
  ASSERT_OK(clone->CreateCheckpoint("b"));
  const KVMap at_b = model;
  Write(clone.get(), &model, 100, 3, "clone");
  ASSERT_OK(clone->Sync());
  ASSERT_OK(replica->Refresh());
  EXPECT_EQ(ScanAll(replica.get()), model);

  options.checkpoint = "b";
  std::unique_ptr<StorageEngine> at_checkpoint;
  ASSERT_OK(StorageEngine::Open("", options, &at_checkpoint));
  EXPECT_EQ(ScanAll(at_checkpoint.get()), at_b);
}

TEST_F(CloneTest, ArgumentsAreChecked) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 50, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));

  Options no_store = OptionsAt("c/");
  no_store.object_store = nullptr;
  EXPECT_INVALID_ARGUMENT(StorageEngine::CloneCheckpoint(no_store, "p/", "a"));
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a", "p/"));
  EXPECT_INVALID_ARGUMENT(Clone("p/", "missing", "c/"));
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a/b", "c/"));
  EXPECT_INVALID_ARGUMENT(Clone("p", "a", "c/"));
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a", "c"));

  // A prefix that holds a database.
  ASSERT_OK(Clone("p/", "a", "c/"));
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a", "c/"));
  auto other = Open("o/");
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a", "o/"));
  EXPECT_EQ(Anchors("p/"), 1u) << "a failed clone leaves no anchor";
}

// A checkpoint deleted after the clone read it: the anchor may have come
// too late for its writer to see it, so the clone fails.
TEST_F(CloneTest, CheckpointDeletedWhileItIsClonedFailsTheClone) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 100, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  bool deleted = false;
  clone_faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kWrite && key.starts_with("p/checkpoint/clone-") &&
        !deleted) {
      deleted = true;
      EXPECT_OK(store_->Delete("p/checkpoint/a"));
    }
  });
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a", "c/"));
  EXPECT_TRUE(deleted);
  EXPECT_EQ(Anchors("p/"), 0u);
  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("c/", "", &list));
  EXPECT_TRUE(list.empty());
}

// A failed write of the anchor leaves nothing, also when its answer was
// lost and it took effect.
TEST_F(CloneTest, FailedAnchorLeavesNothing) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 100, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  bool armed = false;
  clone_faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (armed && op == ObjectOp::kWrite &&
        key.starts_with("p/checkpoint/clone-")) {
      armed = false;
      clone_faults_.SetFailing(ObjectOp::kWrite, true);
      clone_faults_.SetFailing(ObjectOp::kRead, true);  // nobody can tell
    }
  });
  for (const bool lose : {false, true}) {
    clone_faults_.SetLoseAnswers(lose);
    armed = true;
    EXPECT_IO_ERROR(Clone("p/", "a", "c/"));
    clone_faults_.ClearFaults();
    EXPECT_EQ(Anchors("p/"), 0u) << lose;
  }
  ASSERT_OK(Clone("p/", "a", "c/"));
  auto clone = Open("c/");
  EXPECT_EQ(ScanAll(clone.get()), model);
}

// What CloneCheckpoint checks before it writes: the comparator, a prefix of
// an origin of the source, a prefix whose IDENTITY is of a database with a
// directory, and the anchor of the source in its origin. None of them
// leaves an object.
TEST_F(CloneTest, CloneThatCannotBeMadeWritesNothing) {
  auto p = Open("p/");
  KVMap model;
  Write(p.get(), &model, 100, 1);
  ASSERT_OK(p->CreateCheckpoint("a"));
  ASSERT_OK(Clone("p/", "a", "c/"));
  auto c = Open("c/");
  Write(c.get(), &model, 50, 2, "c");
  ASSERT_OK(c->CreateCheckpoint("b"));  // tables of p and of c
  ASSERT_EQ(Anchors("p/"), 1u);
  auto nothing_written = [&](const std::string& what) {
    EXPECT_EQ(Anchors("p/"), 1u) << what;
    EXPECT_EQ(Anchors("c/"), 0u) << what;
    std::vector<ObjectInfo> list;
    ASSERT_OK(store_->List("d/", "", &list));
    EXPECT_EQ(list.size(), 0u) << what;
  };

  test::ReverseComparator reverse;
  Options options = OptionsAt("d/");
  options.object_store = &clone_faults_;
  options.comparator = &reverse;
  EXPECT_INVALID_ARGUMENT(StorageEngine::CloneCheckpoint(options, "c/", "b"));
  nothing_written("comparator");

  EXPECT_INVALID_ARGUMENT(Clone("c/", "b", "p/"));
  nothing_written("prefix of an origin");

  ASSERT_OK(store_->Put("d/IDENTITY", "0123456789abcdef"));
  EXPECT_INVALID_ARGUMENT(Clone("c/", "b", "d/"));
  ASSERT_OK(store_->Delete("d/IDENTITY"));
  nothing_written("a database with a directory");

  std::string anchor;
  for (const std::string& name : Checkpoints("p/")) {
    if (name.starts_with("clone-")) {
      anchor = "p/checkpoint/" + name;
    }
  }
  std::string data;
  ASSERT_OK(store_->Get(anchor, &data));
  ASSERT_OK(store_->Delete(anchor));
  const Status s = Clone("c/", "b", "d/");
  EXPECT_CORRUPTION(s);
  EXPECT_NE(s.message().find(anchor), std::string::npos) << s.to_string();
  ASSERT_OK(store_->Put(anchor, data));
  nothing_written("anchor in the origin");

  ASSERT_OK(Clone("c/", "b", "d/"));
  auto d = Open("d/");
  EXPECT_EQ(ScanAll(d.get()), model);
}

// The checkpoint replaced by another state after the clone read it: the
// anchor holds the old one, so the clone fails, as for a deletion.
TEST_F(CloneTest, CheckpointReplacedWhileItIsClonedFailsTheClone) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 100, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  Write(source.get(), &model, 100, 2);
  ASSERT_OK(source->CreateCheckpoint("b"));
  std::string other;
  ASSERT_OK(store_->Get("p/checkpoint/b", &other));
  bool anchored = false;
  bool replaced = false;
  clone_faults_.SetHook([&](ObjectOp op, const std::string& key) {
    if (op == ObjectOp::kWrite && key.starts_with("p/checkpoint/clone-")) {
      anchored = true;
    }
    if (op == ObjectOp::kRead && key == "p/checkpoint/a" && anchored &&
        !replaced) {
      replaced = true;
      EXPECT_OK(store_->Put("p/checkpoint/a", other));
    }
  });
  EXPECT_INVALID_ARGUMENT(Clone("p/", "a", "c/"));
  EXPECT_TRUE(replaced);
  EXPECT_EQ(Anchors("p/"), 0u);
  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("c/", "", &list));
  EXPECT_TRUE(list.empty());
}

// Another database takes the prefix after the clone found it free. If it
// keeps its first manifest, the clone's is refused; if it deleted it
// already (no delay), the clone's goes in, and the clone finds the newer
// manifest of the other database. Either way the clone fails and deletes
// its anchor and its manifest.
TEST_F(CloneTest, DatabaseThatTakesThePrefixFirstFailsTheClone) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 100, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  for (const int delay : {0, 60000}) {
    const std::string prefix = "c" + std::to_string(delay) + "/";
    const std::string manifest = ManifestObjectKey(prefix, 1);
    std::unique_ptr<StorageEngine> other;
    clone_faults_.SetHook([&](ObjectOp op, const std::string& key) {
      if (op == ObjectOp::kWrite && key == manifest && !other) {
        Options options = OptionsAt(prefix);
        options.object_gc_delay_ms = delay;
        EXPECT_OK(StorageEngine::Open("", options, &other));
      }
    });
    EXPECT_INVALID_ARGUMENT(Clone("p/", "a", prefix)) << delay;
    clone_faults_.SetHook(nullptr);
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(Anchors("p/"), 0u) << delay;
    EXPECT_TRUE(ScanAll(other.get()).empty()) << delay;
    ASSERT_OK(other->Put("k", "v"));
    ASSERT_OK(other->Close());
    ASSERT_OK(StorageEngine::Open("", OptionsAt(prefix), &other));
    EXPECT_EQ(test::GetString(other.get(), "k"), "v") << delay;
  }
}

// A writer opens the clone as soon as its manifest is in: the newer
// manifest is of the clone, which succeeds.
TEST_F(CloneTest, CloneOpenedRightAfterItsManifestSucceeds) {
  auto source = Open("p/");
  KVMap model;
  Write(source.get(), &model, 100, 1);
  ASSERT_OK(source->CreateCheckpoint("a"));
  const std::string manifest = ManifestObjectKey("c/", 1);
  bool written = false;
  std::unique_ptr<StorageEngine> clone;
  clone_faults_.SetHook([&](ObjectOp op, const std::string& key) {
    written = written || (op == ObjectOp::kWrite && key == manifest);
    if (written && op == ObjectOp::kList && key == "c/manifest/" && !clone) {
      clone = Open("c/");
    }
  });
  ASSERT_OK(Clone("p/", "a", "c/"));
  clone_faults_.SetHook(nullptr);
  ASSERT_NE(clone, nullptr);
  EXPECT_EQ(ScanAll(clone.get()), model);
  EXPECT_EQ(Anchors("p/"), 1u);
}

}  // namespace
}  // namespace lsm
