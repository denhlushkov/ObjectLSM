// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Compaction Engine (design doc, sections 2.1.4 and 9.2;
// docs/OBJECT_STORE.md 9): merges tables of one level and the tables of the
// next level that they overlap into new tables of the next level, with a
// K-way merge that drops obsolete versions and tombstones.
//
// For each user key only the newest version among the inputs is kept. An
// older version may still be in a level below the output, so a tombstone is
// dropped only if no table there covers its key. The Version that the
// compaction starts from tells: data moves only downwards, and a table that
// could bring an older version of a key into those levels meanwhile overlaps
// the compaction, so it is an input itself.
// Readers do not delay a compaction, and it does not know their sequence
// numbers. That is safe because a reader pins its tables first and takes its
// sequence number afterwards (DBImpl::PinSnapshot): the versions dropped here
// are still in the tables that it pinned.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "db/builder.h"
#include "db/version_set.h"
#include "lsm/env.h"
#include "lsm/iterator.h"
#include "lsm/options.h"
#include "sstable/table_options.h"

namespace lsm {

// When a level is compacted into the next one.
struct LevelLimits {
  int level0_trigger = 4;         // tables of Level 0
  uint64_t level1_size = 0;       // bytes
  uint64_t size_multiplier = 10;  // of each level below, to the one above it

  static LevelLimits Of(const Options& options);
  // The size that level (>= 1) should not exceed; without a limit for the
  // last one.
  uint64_t MaxBytes(int level) const;
};

// Tables of `level` go into the next level: upper and the tables that they
// overlap there, lower, are merged; moved go there as they are.
struct CompactionInputs {
  int level = 0;
  std::vector<std::shared_ptr<TableFile>> upper;  // of Level 0: newest first;
                                                  // else sorted by key
  std::vector<std::shared_ptr<TableFile>> lower;  // sorted by key
  std::vector<std::shared_ptr<TableFile>> moved;
};

// The compactions under way. A new one may share no table with them, and
// where it writes to the same level, its key range must be disjoint from
// theirs, or the outputs could overlap.
class RunningCompactions {
 public:
  explicit RunningCompactions(const Comparator* ucmp) : ucmp_(ucmp) {}

  bool empty() const { return running_.empty(); }
  bool Uses(const TableFile& table) const {
    return tables_.count(table.meta().number) > 0;
  }
  // Whether one that takes tables of this level runs.
  bool RunsFrom(int level) const;
  bool Allows(const CompactionInputs& inputs) const;

  // REQUIRES: Allows(inputs). Returns an id for Remove.
  uint64_t Add(const CompactionInputs& inputs);
  void Remove(uint64_t id);

 private:
  struct Range {
    int level;  // of the inputs
    std::string smallest;
    std::string largest;
    std::vector<FileNumber> tables;
  };
  const Comparator* const ucmp_;
  uint64_t next_id_ = 1;
  std::map<uint64_t, Range> running_;
  std::set<FileNumber> tables_;
};

// The compaction that is needed most and may run now, or nullopt:
//  * a level with a score of 1 or more: the number of tables of Level 0 over
//    the trigger, or the bytes of a level below over its limit;
//  * of Level 0 all tables;
//  * of a level below, all the moves that it takes to get within the limit;
//    if no table can move, the one that overlaps the fewest bytes in
//    proportion to its size.
// move_level0: where rewriting a table costs requests (an object store),
// Level-0 tables are moved too (TakeTrivialMoves).
std::optional<CompactionInputs> PickCompaction(
    const Version& version, const Comparator* ucmp, const LevelLimits& limits,
    const RunningCompactions& running, bool move_level0);

// All tables of level, into the next one; nullopt if it has none. moves:
// with TakeTrivialMoves.
std::optional<CompactionInputs> PickWholeLevel(const Version& version,
                                               const Comparator* ucmp,
                                               int level, bool moves);

// The tables of `level` in version that overlap the user key range of tables
// (from its smallest to its largest key, whichever table has them).
std::vector<std::shared_ptr<TableFile>> OverlappingTables(
    const Version& version, const Comparator* ucmp, int level,
    const std::vector<std::shared_ptr<TableFile>>& tables);

// Takes out of inputs->upper the tables that can go into the next level as
// they are, and adds them to inputs->moved. Such a table overlaps no other
// table of upper, no table of the next level, and not the range of what the
// rest of inputs merges, so that the next level stays disjoint;
// inputs->lower becomes what the rest overlaps. A moved table keeps its
// tombstones, until a later compaction merges it.
void TakeTrivialMoves(const Version& version, const Comparator* ucmp,
                      CompactionInputs* inputs);

// Whether a table of version in a level below `level` covers user_key, and so
// may hold a version of it.
bool KeyMayBeBelow(const Version& version, const Comparator* ucmp, int level,
                   std::string_view user_key);

// Wraps a merged stream of internal keys (newest version of each user key
// first) and yields only what a compaction keeps: the newest version of each
// user key, unless it is a tombstone for which keep_tombstone(user key) is
// false (null: for all). Positioned with SeekToFirst. A malformed internal
// key is Corruption.
struct CompactionStats {
  uint64_t entries_in = 0;
  uint64_t entries_dropped = 0;
};
std::unique_ptr<Iterator> NewCompactionIterator(
    std::unique_ptr<Iterator> input, const Comparator* ucmp,
    CompactionStats* stats,
    std::function<bool(std::string_view)> keep_tombstone = nullptr);

struct CompactionResult {
  std::vector<FileMetaData> outputs;
  TableIndexes indexes;  // of the outputs
  CompactionStats stats;
};

// What a compaction reads ahead in an object store: each of its sources (a
// Level-0 table, or a sorted level) holds two windows, and all of them
// together no more than the budget, unless there are more than 64 sources.
inline constexpr size_t kCompactionReadBudget = size_t{32} << 20;
inline constexpr size_t kMinCompactionWindow = size_t{256} << 10;
inline constexpr size_t kMaxCompactionWindow = size_t{4} << 20;
size_t CompactionWindow(size_t sources);

// Merges upper and lower and writes the kept entries into new tables of about
// target_file_size bytes. version is the one that the inputs were picked
// from. Each table is published with WriteFileAtomically and
// checked with VerifyTableFile. On failure every output that was already
// published is removed again, and the status is returned.
Status RunCompaction(Env& env, const std::string& dbname,
                     const TableOptions& table_options, const Comparator* ucmp,
                     const Version& version, const CompactionInputs& inputs,
                     size_t target_file_size,
                     const std::function<FileNumber()>& new_file_number,
                     CompactionResult* result);

}  // namespace lsm
