// Compaction Engine (design doc, sections 2.1.4 and 9.2): merges every
// Level-0 table and the overlapping Level-1 tables into new Level-1 tables
// with a K-way merge, dropping obsolete versions and tombstones.
//
// Level 1 is the last level, and every Level-1 table that overlaps the
// inputs is an input too, so no older version of a merged key can remain
// outside the compaction. Hence for each user key only the newest version
// is kept, and a newest version that is a tombstone is dropped as well.
// Readers do not delay a compaction, and it does not know their sequence
// numbers. That is safe because a reader pins its tables first and takes its
// sequence number afterwards (DBImpl::PinSnapshot): the versions dropped here
// are still in the tables that it pinned.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "db/builder.h"
#include "db/version_set.h"
#include "lsm/env.h"
#include "lsm/iterator.h"
#include "sstable/table_options.h"

namespace lsm {

struct CompactionInputs {
  std::vector<std::shared_ptr<TableFile>> level0;  // newest first
  std::vector<std::shared_ptr<TableFile>> level1;  // sorted by key
};

// A compaction of Level 0 into Level 1 when Level 0 holds at least
// `trigger` files (with force: at least one file), or nullopt.
std::optional<CompactionInputs> PickCompaction(const Version& version,
                                               const Comparator* ucmp,
                                               int trigger, bool force);

// The Level-1 tables of version that overlap the user key range of level0
// (from its smallest to its largest key, whichever table has them).
std::vector<std::shared_ptr<TableFile>> OverlappingLevel1(
    const Version& version, const Comparator* ucmp,
    const std::vector<std::shared_ptr<TableFile>>& level0);

// Where rewriting a table costs requests (an object store): takes out of
// inputs the Level-0 tables that can go into Level 1 as they are, and
// returns them. Such a table overlaps no other Level-0 table, no Level-1
// table, and not the range of what the rest of inputs merges, so that
// Level 1 stays disjoint; inputs->level1 becomes what the rest overlaps.
// A moved table keeps its tombstones: in Level 1 they hide nothing, and go
// once a later compaction merges the table.
std::vector<std::shared_ptr<TableFile>> TakeTrivialMoves(
    const Version& version, const Comparator* ucmp, CompactionInputs* inputs);

// Wraps a merged stream of internal keys (newest version of each user key
// first) and yields only what a compaction into the last level keeps: the
// newest version of each user key, unless it is a tombstone. Positioned with
// SeekToFirst. A malformed internal key is Corruption.
struct CompactionStats {
  uint64_t entries_in = 0;
  uint64_t entries_dropped = 0;
};
std::unique_ptr<Iterator> NewCompactionIterator(std::unique_ptr<Iterator> input,
                                                const Comparator* ucmp,
                                                CompactionStats* stats);

struct CompactionResult {
  std::vector<FileMetaData> outputs;
  TableIndexes indexes;  // of the outputs
  CompactionStats stats;
};

// Merges the inputs and writes the kept entries into new tables of about
// target_file_size bytes, each published with WriteFileAtomically and
// checked with VerifyTableFile. On failure every output that was already
// published is removed again, and the status is returned.
Status RunCompaction(Env& env, const std::string& dbname,
                     const TableOptions& table_options, const Comparator* ucmp,
                     const CompactionInputs& inputs, size_t target_file_size,
                     const std::function<FileNumber()>& new_file_number,
                     CompactionResult* result);

}  // namespace lsm
