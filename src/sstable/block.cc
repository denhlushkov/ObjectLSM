// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "sstable/block.h"

#include <cassert>
#include <limits>

#include "util/coding.h"

namespace lsm {

Status Block::Create(std::string contents,
                     std::shared_ptr<const Block>* block) {
  block->reset();
  constexpr size_t kU32 = sizeof(uint32_t);
  if (contents.size() < kU32 ||
      contents.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::Corruption("block has a bad size");
  }
  const uint32_t num_restarts =
      DecodeFixed32(contents.data() + contents.size() - kU32);
  const size_t max_restarts = (contents.size() - kU32) / kU32;
  if (num_restarts == 0 || num_restarts > max_restarts) {
    return Status::Corruption("bad restart count in block");
  }
  const auto restart_offset = static_cast<uint32_t>(
      contents.size() - (1 + size_t{num_restarts}) * kU32);
  // restart[0] == 0, then strictly increasing and inside the entries.
  uint32_t prev = 0;
  for (uint32_t i = 0; i < num_restarts; ++i) {
    const uint32_t r =
        DecodeFixed32(contents.data() + restart_offset + i * kU32);
    const bool ok = i == 0 ? r == 0 : (r > prev && r < restart_offset);
    if (!ok) {
      return Status::Corruption("bad restart offset in block");
    }
    prev = r;
  }
  if (restart_offset == 0 && num_restarts != 1) {
    return Status::Corruption("bad restart offset in block");
  }
  block->reset(new Block(std::move(contents), restart_offset, num_restarts));
  return Status::OK();
}

namespace {

// Decodes the three varint header fields of an entry starting at p.
// Returns a pointer to the key delta, or nullptr if the entry does not fit
// in [p, limit).
const char* DecodeEntry(const char* p, const char* limit, uint32_t* shared,
                        uint32_t* non_shared, uint32_t* value_length) {
  if (limit - p < 3) {
    return nullptr;
  }
  *shared = static_cast<uint8_t>(p[0]);
  *non_shared = static_cast<uint8_t>(p[1]);
  *value_length = static_cast<uint8_t>(p[2]);
  if ((*shared | *non_shared | *value_length) < 128) {
    p += 3;  // fast path: all three values fit in one byte
  } else {
    if ((p = GetVarint32Ptr(p, limit, shared)) == nullptr) return nullptr;
    if ((p = GetVarint32Ptr(p, limit, non_shared)) == nullptr) return nullptr;
    if ((p = GetVarint32Ptr(p, limit, value_length)) == nullptr) return nullptr;
  }
  const uint64_t needed = uint64_t{*non_shared} + *value_length;
  if (static_cast<uint64_t>(limit - p) < needed) {
    return nullptr;
  }
  return p;
}

}  // namespace

class BlockIterator final : public Iterator {
 public:
  BlockIterator(std::shared_ptr<const Block> block,
                const Comparator* comparator)
      : block_(std::move(block)),
        comparator_(comparator),
        data_(block_->data_.data()),
        restarts_(block_->restart_offset_),
        num_restarts_(block_->num_restarts_),
        current_(restarts_),
        next_restart_(num_restarts_) {}

  bool Valid() const override { return current_ < restarts_; }
  Status status() const override { return status_; }
  std::string_view key() const override {
    assert(Valid());
    return key_;
  }
  std::string_view value() const override {
    assert(Valid());
    return value_;
  }

  void Next() override {
    assert(Valid());
    ParseNextKey();
  }

  void SeekToFirst() override {
    if (!status_.ok()) {
      return;
    }
    SeekToRestartPoint(0);
    ParseNextKey();
  }

  void Seek(std::string_view target) override {
    if (!status_.ok()) {
      return;
    }
    // Binary search over the restart points for the last one whose key is
    // < target; then scan linearly for the first key >= target.
    uint32_t left = 0;
    uint32_t right = num_restarts_ - 1;
    while (left < right) {
      const uint32_t mid = left + (right - left + 1) / 2;
      const uint32_t region_offset = GetRestartPoint(mid);
      uint32_t shared = 0;
      uint32_t non_shared = 0;
      uint32_t value_length = 0;
      const char* key_ptr =
          DecodeEntry(data_ + region_offset, data_ + restarts_, &shared,
                      &non_shared, &value_length);
      if (key_ptr == nullptr || shared != 0) {
        CorruptionError();
        return;
      }
      const std::string_view mid_key(key_ptr, non_shared);
      if (!comparator_->IsWellFormed(mid_key)) {
        CorruptionError();
        return;
      }
      if (comparator_->Compare(mid_key, target) < 0) {
        left = mid;  // all keys before mid are < target
      } else {
        right = mid - 1;  // keys at and after mid are >= target
      }
    }

    SeekToRestartPoint(left);
    while (ParseNextKey()) {
      if (comparator_->Compare(key_, target) >= 0) {
        return;
      }
    }
  }

 private:
  uint32_t GetRestartPoint(uint32_t index) const {
    assert(index < num_restarts_);
    return DecodeFixed32(data_ + restarts_ + index * sizeof(uint32_t));
  }

  // Positions just before the entry at restart point index; the next
  // ParseNextKey() decodes that entry. Restart offsets were validated by
  // Block::Create.
  void SeekToRestartPoint(uint32_t index) {
    key_.clear();
    next_restart_ = index;
    // ParseNextKey() starts right after value_.
    value_ = std::string_view(data_ + GetRestartPoint(index), 0);
  }

  uint32_t NextEntryOffset() const {
    return static_cast<uint32_t>((value_.data() + value_.size()) - data_);
  }

  void MarkInvalid() {
    current_ = restarts_;
    next_restart_ = num_restarts_;
    key_.clear();
    value_ = std::string_view(data_ + restarts_, 0);
  }

  void CorruptionError() {
    MarkInvalid();
    status_ = Status::Corruption("bad entry in block");
  }

  bool ParseNextKey() {
    current_ = NextEntryOffset();
    const char* p = data_ + current_;
    const char* limit = data_ + restarts_;
    if (p >= limit) {
      // No more entries. A restart point not passed yet lies inside the
      // last entry: a Seek through it would decode from the middle of that
      // entry. (Only the restart point of an empty block is at the limit.)
      if (next_restart_ < num_restarts_ &&
          GetRestartPoint(next_restart_) < restarts_) {
        CorruptionError();
        return false;
      }
      MarkInvalid();
      return false;
    }
    uint32_t shared = 0;
    uint32_t non_shared = 0;
    uint32_t value_length = 0;
    p = DecodeEntry(p, limit, &shared, &non_shared, &value_length);
    if (p == nullptr || key_.size() < shared) {
      CorruptionError();
      return false;
    }
    // Restart entries store their full key; an entry must not run across a
    // restart point.
    if (next_restart_ < num_restarts_) {
      const uint32_t restart = GetRestartPoint(next_restart_);
      if (restart == current_) {
        if (shared != 0) {
          CorruptionError();
          return false;
        }
        ++next_restart_;
      } else if (restart < current_) {
        CorruptionError();
        return false;
      }
    }
    key_.resize(shared);
    key_.append(p, non_shared);
    value_ = std::string_view(p + non_shared, value_length);
    if (!comparator_->IsWellFormed(key_)) {
      CorruptionError();
      return false;
    }
    return true;
  }

  // Invariants:
  //  * "not valid" is current_ == restarts_; then key_ is empty and value_
  //    is an empty view at the restart array.
  //  * The next entry starts where value_ ends (NextEntryOffset), so
  //    SeekToRestartPoint puts an empty value_ at the restart offset.
  //  * next_restart_ is the index of the first restart point at or after
  //    the next entry; ParseNextKey requires shared == 0 there.
  //  * CorruptionError resets all of the above together and sets status_,
  //    which is sticky.
  std::shared_ptr<const Block> block_;
  const Comparator* const comparator_;
  const char* const data_;
  uint32_t const restarts_;  // offset of the restart array
  uint32_t const num_restarts_;
  uint32_t current_;       // offset of the current entry
  uint32_t next_restart_;  // see the invariants above
  std::string key_;
  std::string_view value_;
  Status status_;
};

std::unique_ptr<Iterator> NewBlockIterator(std::shared_ptr<const Block> block,
                                           const Comparator* comparator) {
  assert(block != nullptr);
  return std::make_unique<BlockIterator>(std::move(block), comparator);
}

}  // namespace lsm
