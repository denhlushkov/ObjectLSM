// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "compaction/compaction.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string_view>
#include <utility>

#include "compaction/merging_iterator.h"
#include "db/filename.h"
#include "db/level_iterator.h"
#include "sstable/table_builder.h"

namespace lsm {

namespace {

using TablePtr = std::shared_ptr<TableFile>;

uint64_t SaturatingMultiply(uint64_t a, uint64_t b) {
  return b != 0 && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}

// The user key range [smallest, largest] that tables cover; tables is not
// empty.
std::pair<std::string_view, std::string_view> RangeOf(
    const std::vector<TablePtr>& tables, const Comparator* ucmp) {
  std::string_view smallest = tables.front()->smallest_user_key();
  std::string_view largest = tables.front()->largest_user_key();
  for (const auto& f : tables) {
    if (ucmp->Compare(f->smallest_user_key(), smallest) < 0) {
      smallest = f->smallest_user_key();
    }
    if (ucmp->Compare(f->largest_user_key(), largest) > 0) {
      largest = f->largest_user_key();
    }
  }
  return {smallest, largest};
}

bool Disjoint(const TableFile& f, std::string_view smallest,
              std::string_view largest, const Comparator* ucmp) {
  return ucmp->Compare(f.largest_user_key(), smallest) < 0 ||
         ucmp->Compare(f.smallest_user_key(), largest) > 0;
}

std::vector<TablePtr> AllTables(const CompactionInputs& inputs) {
  std::vector<TablePtr> all = inputs.upper;
  all.insert(all.end(), inputs.lower.begin(), inputs.lower.end());
  all.insert(all.end(), inputs.moved.begin(), inputs.moved.end());
  return all;
}

uint64_t BytesOf(const std::vector<TablePtr>& tables) {
  uint64_t bytes = 0;
  for (const auto& f : tables) {
    bytes += f->meta().file_size;
  }
  return bytes;
}

// The first table of a sorted level that does not end before key.
std::vector<TablePtr>::const_iterator FirstNotBefore(
    const std::vector<TablePtr>& tables, const Comparator* ucmp,
    std::string_view key) {
  return std::lower_bound(tables.begin(), tables.end(), key,
                          [ucmp](const TablePtr& f, std::string_view k) {
                            return ucmp->Compare(f->largest_user_key(), k) < 0;
                          });
}

}  // namespace

LevelLimits LevelLimits::Of(const Options& options) {
  LevelLimits limits;
  limits.level0_trigger = options.level0_compaction_trigger;
  limits.level1_size = options.level1_size.value_or(std::max<uint64_t>(
      SaturatingMultiply(
          static_cast<uint64_t>(options.level0_compaction_trigger),
          options.write_buffer_size),
      TargetFileSize(options)));
  limits.size_multiplier = static_cast<uint64_t>(options.level_size_multiplier);
  return limits;
}

uint64_t LevelLimits::MaxBytes(int level) const {
  assert(level >= 1);
  if (level == kNumLevels - 1) {
    return UINT64_MAX;
  }
  uint64_t bytes = level1_size;
  for (int i = 1; i < level; ++i) {
    bytes = SaturatingMultiply(bytes, size_multiplier);
  }
  return bytes;
}

bool RunningCompactions::RunsFrom(int level) const {
  return std::any_of(running_.begin(), running_.end(), [level](const auto& r) {
    return r.second.level == level;
  });
}

bool RunningCompactions::Allows(const CompactionInputs& inputs) const {
  const std::vector<TablePtr> all = AllTables(inputs);
  if (std::any_of(all.begin(), all.end(),
                  [this](const TablePtr& f) { return Uses(*f); })) {
    return false;
  }
  const auto [smallest, largest] = RangeOf(all, ucmp_);
  for (const auto& [id, range] : running_) {
    if (range.level == inputs.level &&
        ucmp_->Compare(smallest, range.largest) <= 0 &&
        ucmp_->Compare(largest, range.smallest) >= 0) {
      return false;
    }
  }
  return true;
}

uint64_t RunningCompactions::Add(const CompactionInputs& inputs) {
  assert(Allows(inputs));
  const std::vector<TablePtr> all = AllTables(inputs);
  const auto [smallest, largest] = RangeOf(all, ucmp_);
  Range range{inputs.level, std::string(smallest), std::string(largest), {}};
  for (const auto& f : all) {
    range.tables.push_back(f->meta().number);
    tables_.insert(f->meta().number);
  }
  const uint64_t id = next_id_++;
  running_.emplace(id, std::move(range));
  return id;
}

void RunningCompactions::Remove(uint64_t id) {
  const auto it = running_.find(id);
  assert(it != running_.end());
  for (const FileNumber number : it->second.tables) {
    tables_.erase(number);
  }
  running_.erase(it);
}

namespace {

// Of a level >= 1.
std::optional<CompactionInputs> PickFromLevel(
    const Version& version, const Comparator* ucmp, int level, uint64_t bytes,
    uint64_t limit, const RunningCompactions& running) {
  CompactionInputs moves;
  moves.level = level;
  std::optional<CompactionInputs> best;
  double best_ratio = 0;
  for (const auto& f : version.files[level]) {
    if (running.Uses(*f)) {
      continue;
    }
    CompactionInputs one;
    one.level = level;
    std::vector<TablePtr> lower =
        OverlappingTables(version, ucmp, level + 1, {f});
    if (lower.empty()) {
      one.moved = {f};
      if (bytes > limit && running.Allows(one)) {
        moves.moved.push_back(f);
        bytes -= f->meta().file_size;
      }
      continue;
    }
    const double ratio = static_cast<double>(BytesOf(lower)) /
                         static_cast<double>(f->meta().file_size);
    if (moves.moved.empty() && (!best || ratio < best_ratio)) {
      one.upper = {f};
      one.lower = std::move(lower);
      if (running.Allows(one)) {
        best = std::move(one);
        best_ratio = ratio;
      }
    }
  }
  return moves.moved.empty() ? best : moves;
}

}  // namespace

std::optional<CompactionInputs> PickCompaction(
    const Version& version, const Comparator* ucmp, const LevelLimits& limits,
    const RunningCompactions& running, bool move_level0) {
  struct Candidate {
    double score;
    int level;
    uint64_t bytes;  // that no running compaction takes
  };
  std::vector<Candidate> candidates;
  const size_t level0 = version.files[0].size();
  const bool level0_due =
      level0 >= static_cast<size_t>(limits.level0_trigger) &&
      !running.RunsFrom(0);
  if (level0_due) {
    candidates.push_back(
        {static_cast<double>(level0) / limits.level0_trigger, 0, 0});
  }
  for (int level = 1; level + 1 < kNumLevels; ++level) {
    uint64_t bytes = 0;
    for (const auto& f : version.files[level]) {
      bytes += running.Uses(*f) ? 0 : f->meta().file_size;
    }
    const uint64_t limit = limits.MaxBytes(level);
    if (bytes > limit) {
      candidates.push_back(
          {static_cast<double>(bytes) / static_cast<double>(limit), level,
           bytes});
    }
  }
  std::stable_sort(
      candidates.begin(), candidates.end(),
      [](const Candidate& a, const Candidate& b) { return a.score > b.score; });

  std::optional<CompactionInputs> from_level0;
  if (level0_due) {
    from_level0 = PickWholeLevel(version, ucmp, 0, move_level0);
    if (!running.Allows(*from_level0)) {
      from_level0.reset();
    }
  }
  for (const Candidate& c : candidates) {
    if (c.level == 0) {
      if (from_level0) {
        return from_level0;
      }
      continue;
    }
    if (c.level == 1 && level0_due && !from_level0) {
      continue;  // Level 0 waits for a compaction from Level 1: no more now
    }
    auto inputs = PickFromLevel(version, ucmp, c.level, c.bytes,
                                limits.MaxBytes(c.level), running);
    if (inputs) {
      return inputs;
    }
  }
  return std::nullopt;
}

std::optional<CompactionInputs> PickWholeLevel(const Version& version,
                                               const Comparator* ucmp,
                                               int level, bool moves) {
  if (version.files[level].empty()) {
    return std::nullopt;
  }
  CompactionInputs inputs;
  inputs.level = level;
  inputs.upper = version.files[level];
  if (moves) {
    TakeTrivialMoves(version, ucmp, &inputs);
  } else {
    inputs.lower = OverlappingTables(version, ucmp, level + 1, inputs.upper);
  }
  return inputs;
}

std::vector<std::shared_ptr<TableFile>> OverlappingTables(
    const Version& version, const Comparator* ucmp, int level,
    const std::vector<std::shared_ptr<TableFile>>& tables) {
  assert(level >= 1);
  std::vector<TablePtr> result;
  if (tables.empty()) {
    return result;
  }
  const auto [smallest, largest] = RangeOf(tables, ucmp);
  const auto& files = version.files[level];
  for (auto it = FirstNotBefore(files, ucmp, smallest);
       it != files.end() && !Disjoint(**it, smallest, largest, ucmp); ++it) {
    result.push_back(*it);
  }
  return result;
}

void TakeTrivialMoves(const Version& version, const Comparator* ucmp,
                      CompactionInputs* inputs) {
  // First the tables that no other table of upper and no table of the next
  // level overlaps. Only those of Level 0 can overlap one another.
  std::vector<TablePtr> candidates;
  std::vector<TablePtr> merged;
  for (const auto& f : inputs->upper) {
    bool alone =
        OverlappingTables(version, ucmp, inputs->level + 1, {f}).empty();
    if (inputs->level == 0) {
      for (const auto& other : inputs->upper) {
        alone =
            alone && (other == f || Disjoint(*f, other->smallest_user_key(),
                                             other->largest_user_key(), ucmp));
      }
    }
    (alone ? candidates : merged).push_back(f);
  }
  // Of those, the ones outside the range of the merge, which its outputs
  // may span: the next level stays disjoint. One that is inside joins the
  // merge, which that does not widen, as it overlaps no table there.
  if (merged.empty()) {
    inputs->moved = std::move(candidates);
  } else {
    std::vector<TablePtr> span = merged;
    for (const auto& f :
         OverlappingTables(version, ucmp, inputs->level + 1, merged)) {
      span.push_back(f);
    }
    const auto [smallest, largest] = RangeOf(span, ucmp);
    for (const auto& f : candidates) {
      if (Disjoint(*f, smallest, largest, ucmp)) {
        inputs->moved.push_back(f);
      }
    }
  }
  const std::set<TablePtr> moved(inputs->moved.begin(), inputs->moved.end());
  std::erase_if(inputs->upper,
                [&](const TablePtr& f) { return moved.count(f) > 0; });
  inputs->lower =
      OverlappingTables(version, ucmp, inputs->level + 1, inputs->upper);
}

bool KeyMayBeBelow(const Version& version, const Comparator* ucmp, int level,
                   std::string_view user_key) {
  for (int below = level + 1; below < kNumLevels; ++below) {
    const auto& files = version.files[below];
    const auto it = FirstNotBefore(files, ucmp, user_key);
    if (it != files.end() &&
        ucmp->Compare((*it)->smallest_user_key(), user_key) <= 0) {
      return true;
    }
  }
  return false;
}

namespace {

class CompactionIterator final : public Iterator {
 public:
  CompactionIterator(std::unique_ptr<Iterator> input, const Comparator* ucmp,
                     CompactionStats* stats,
                     std::function<bool(std::string_view)> keep_tombstone)
      : input_(std::move(input)),
        ucmp_(ucmp),
        stats_(stats),
        keep_tombstone_(std::move(keep_tombstone)) {}

  bool Valid() const override { return valid_; }
  void SeekToFirst() override {
    has_prev_ = false;
    input_->SeekToFirst();
    FindNextKept();
  }
  void Seek(std::string_view target) override {
    has_prev_ = false;
    input_->Seek(target);
    FindNextKept();
  }
  void Next() override {
    assert(Valid());
    input_->Next();
    FindNextKept();
  }
  std::string_view key() const override {
    assert(Valid());
    return input_->key();
  }
  std::string_view value() const override {
    assert(Valid());
    return input_->value();
  }
  Status status() const override { return status_; }

 private:
  // Advances input_ to the next entry to keep. After an error there is none,
  // wherever input_ stands (sticky errors, lsm/iterator.h).
  void FindNextKept() {
    valid_ = false;
    if (!status_.ok()) {
      return;
    }
    while (input_->Valid()) {
      ParsedInternalKey parsed;
      if (!ParseInternalKey(input_->key(), &parsed)) {
        status_ = Status::Corruption("compaction input has a malformed key");
        return;
      }
      ++stats_->entries_in;
      const bool older_version =
          has_prev_ && ucmp_->Compare(parsed.user_key, prev_user_key_) == 0;
      if (!older_version) {
        prev_user_key_.assign(parsed.user_key.data(), parsed.user_key.size());
        has_prev_ = true;
        if (parsed.type == kTypeValue ||
            (keep_tombstone_ && keep_tombstone_(parsed.user_key))) {
          valid_ = true;  // the newest version
          return;
        }
        // A tombstone that hides nothing any more: the older versions are
        // dropped below, and there are none in a deeper level.
      }
      ++stats_->entries_dropped;
      input_->Next();
    }
    status_ = input_->status();
  }

  std::unique_ptr<Iterator> input_;
  const Comparator* const ucmp_;
  CompactionStats* const stats_;
  const std::function<bool(std::string_view)> keep_tombstone_;
  bool valid_ = false;
  bool has_prev_ = false;
  std::string prev_user_key_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewCompactionIterator(
    std::unique_ptr<Iterator> input, const Comparator* ucmp,
    CompactionStats* stats,
    std::function<bool(std::string_view)> keep_tombstone) {
  return std::make_unique<CompactionIterator>(std::move(input), ucmp, stats,
                                              std::move(keep_tombstone));
}

size_t CompactionWindow(size_t sources) {
  return std::clamp(kCompactionReadBudget / (2 * sources), kMinCompactionWindow,
                    kMaxCompactionWindow);
}

Status RunCompaction(Env& env, const std::string& dbname,
                     const TableOptions& table_options, const Comparator* ucmp,
                     const Version& version, const CompactionInputs& inputs,
                     size_t target_file_size,
                     const std::function<FileNumber()>& new_file_number,
                     CompactionResult* result) {
  *result = CompactionResult();
  // Where a read is a request, each source fetches its next part while the
  // merge consumes the last one.
  const size_t sources = inputs.level == 0 ? inputs.upper.size() + 1 : 2;
  const size_t window =
      table_options.readahead_size > 0 ? CompactionWindow(sources) : 0;
  // Newest source first.
  std::vector<std::unique_ptr<Iterator>> children;
  if (inputs.level == 0) {
    for (const auto& f : inputs.upper) {
      children.push_back(f->table().NewIterator(window));
    }
  } else {
    children.push_back(
        NewLevelIterator(&inputs.upper, table_options.comparator, window));
  }
  children.push_back(
      NewLevelIterator(&inputs.lower, table_options.comparator, window));
  const int output_level = inputs.level + 1;
  auto iter = NewCompactionIterator(
      NewMergingIterator(table_options.comparator, std::move(children)), ucmp,
      &result->stats, [&](std::string_view user_key) {
        return KeyMayBeBelow(version, ucmp, output_level, user_key);
      });

  Status s;
  iter->SeekToFirst();
  while (s.ok() && iter->Valid()) {
    FileMetaData meta;
    meta.number = new_file_number();
    auto write = [&](WritableFile* file, uint64_t* size) -> Status {
      TableBuilder builder(table_options, file);
      meta.smallest.assign(iter->key().data(), iter->key().size());
      while (iter->Valid()) {
        builder.Add(iter->key(), iter->value());
        if (!builder.status().ok()) {
          break;
        }
        meta.largest.assign(iter->key().data(), iter->key().size());
        iter->Next();
        if (builder.FileSize() >= target_file_size) {
          break;  // each user key appears once, so any boundary is fine
        }
      }
      Status ws = builder.status();
      if (ws.ok()) {
        ws = iter->status();
      }
      if (!ws.ok()) {
        builder.Abandon();
        return ws;
      }
      ws = builder.Finish();
      meta.num_entries = builder.NumEntries();
      meta.file_size = builder.FileSize();
      *size = meta.file_size;
      return ws;
    };
    auto verify = [&](const std::string& fname, uint64_t size) {
      return VerifyTableFile(env, fname, table_options, size, meta,
                             &result->indexes);
    };
    s = WriteFileAtomically(env, dbname, meta.number,
                            TableFileName(dbname, meta.number), write, verify);
    if (s.ok()) {
      result->outputs.push_back(std::move(meta));
    }
  }
  if (s.ok()) {
    s = iter->status();
  }
  if (!s.ok()) {
    for (const auto& out : result->outputs) {
      env.RemoveFile(TableFileName(dbname, out.number)).IgnoreError();
    }
    result->outputs.clear();
    result->indexes.clear();
  }
  return s;
}

}  // namespace lsm
