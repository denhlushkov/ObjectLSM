// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "memtable/memtable.h"

#include <cstring>

#include "util/coding.h"

namespace lsm {

namespace {

// Decodes a varint32 length-prefixed slice from an arena record. Records are
// produced by MemTable::Add, so they are well formed.
std::string_view GetLengthPrefixed(const char* data) {
  uint32_t len = 0;
  const char* p = GetVarint32Ptr(data, data + 5, &len);
  assert(p != nullptr);
  return std::string_view(p, len);
}

// The record layout's form of a seek target: varint32 length | internal key.
// The one encoder of the record prefix besides Add().
const char* EncodeSeekTarget(std::string_view internal_key, std::string* buf) {
  buf->clear();
  PutVarint32(buf, static_cast<uint32_t>(internal_key.size()));
  buf->append(internal_key.data(), internal_key.size());
  return buf->data();
}

}  // namespace

int MemTable::KeyComparator::operator()(const char* a, const char* b) const {
  return comparator.Compare(GetLengthPrefixed(a), GetLengthPrefixed(b));
}

std::shared_ptr<MemTable> MemTable::Create(
    const InternalKeyComparator& comparator) {
  return std::shared_ptr<MemTable>(new MemTable(comparator));
}

MemTable::MemTable(const InternalKeyComparator& comparator)
    : comparator_(comparator), index_(comparator_, &arena_) {}

Status MemTable::Add(SequenceNumber seq, ValueType type, std::string_view key,
                     std::string_view value) {
  if (IsImmutable()) {
    return Status::InvalidArgument("memtable is immutable");
  }
  if (!IsValidValueType(type)) {
    return Status::InvalidArgument("unknown value type");
  }
  if (seq == 0 || seq > kMaxSequenceNumber) {
    return Status::InvalidArgument("sequence number out of range");
  }
  if (key.size() > kMaxKeySize || value.size() > kMaxValueSize) {
    return Status::InvalidArgument("key or value too large");
  }
  if (type == kTypeDeletion && !value.empty()) {
    return Status::InvalidArgument("deletion must not carry a value");
  }

  // Both lengths fit in 32 bits: they are bounded by the limits above.
  const size_t internal_key_size = key.size() + kTagSize;
  const size_t encoded_len =
      static_cast<size_t>(VarintLength(internal_key_size)) + internal_key_size +
      static_cast<size_t>(VarintLength(value.size())) + value.size();
  char* const buf = arena_.Allocate(encoded_len);
  char* p = EncodeVarint32(buf, static_cast<uint32_t>(internal_key_size));
  if (!key.empty()) {
    std::memcpy(p, key.data(), key.size());
  }
  p += key.size();
  EncodeFixed64(p, PackTag(seq, type));
  p += kTagSize;
  p = EncodeVarint32(p, static_cast<uint32_t>(value.size()));
  if (!value.empty()) {
    std::memcpy(p, value.data(), value.size());
  }
  assert(p + value.size() == buf + encoded_len);  // the record fills its space
  if (!index_.Insert(buf)) {
    // The arena bytes are wasted, which is harmless.
    return Status::InvalidArgument("duplicate memtable entry");
  }
  return Status::OK();
}

LookupResult MemTable::Get(const LookupKey& key, std::string* value) const {
  std::string target;
  EntryIndex::Iterator iter(&index_);
  iter.Seek(EncodeSeekTarget(key.internal_key(), &target));
  if (!iter.Valid()) {
    return LookupResult::kNotPresent;
  }
  // The iterator is at the first entry whose internal key is >= the lookup
  // key, i.e. the newest version with sequence <= the lookup sequence -- if
  // it belongs to the same user key.
  const std::string_view internal_key = GetLengthPrefixed(iter.key());
  ParsedInternalKey parsed;
  const bool well_formed = ParseInternalKey(internal_key, &parsed);
  assert(well_formed);  // Add() only stores valid entries
  (void)well_formed;
  const Comparator* ucmp = comparator_.comparator.user_comparator();
  if (ucmp->Compare(parsed.user_key, key.user_key()) != 0) {
    return LookupResult::kNotPresent;
  }
  if (parsed.type == kTypeDeletion) {
    return LookupResult::kDeleted;
  }
  const std::string_view v =
      GetLengthPrefixed(internal_key.data() + internal_key.size());
  value->assign(v.data(), v.size());
  return LookupResult::kFound;
}

std::unique_ptr<MemTableIterator> MemTable::NewIterator() const {
  return std::unique_ptr<MemTableIterator>(
      new MemTableIterator(shared_from_this(), &index_));
}

void MemTableIterator::Seek(std::string_view internal_key) {
  iter_.Seek(EncodeSeekTarget(internal_key, &tmp_));
}

void MemTableIterator::SeekForPrev(std::string_view internal_key) {
  iter_.SeekForPrev(EncodeSeekTarget(internal_key, &tmp_));
}

std::string_view MemTableIterator::key() const {
  assert(Valid());
  return GetLengthPrefixed(iter_.key());
}

std::string_view MemTableIterator::value() const {
  assert(Valid());
  const std::string_view k = GetLengthPrefixed(iter_.key());
  return GetLengthPrefixed(k.data() + k.size());
}

}  // namespace lsm
