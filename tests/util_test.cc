// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Tests for util/ and format/: binary coding, CRC32, MurmurHash3, Status,
// comparators, the PRNG and internal keys; and the file names of db/.
#include <gtest/gtest.h>

#include <csignal>
#include <cstring>
#include <limits>
#include <set>
#include <sstream>
#include <vector>

#include "db/filename.h"
#include "format/dbformat.h"
#include "lsm/comparator.h"
#include "lsm/status.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32.h"
#include "util/hash.h"
#include "util/random.h"

namespace lsm {
namespace {

// ---------------------------------------------------------------- coding

TEST(CodingTest, Fixed32And64AreLittleEndian) {
  std::string s;
  PutFixed32(&s, 0x04030201u);
  PutFixed64(&s, 0x0807060504030201ull);
  ASSERT_EQ(s.size(), 12u);
  const unsigned char expected[] = {1, 2, 3, 4, 1, 2, 3, 4, 5, 6, 7, 8};
  EXPECT_EQ(std::memcmp(s.data(), expected, sizeof(expected)), 0);
  EXPECT_EQ(DecodeFixed32(s.data()), 0x04030201u);
  EXPECT_EQ(DecodeFixed64(s.data() + 4), 0x0807060504030201ull);
}

TEST(CodingTest, EncodeFixed64WritesEightBytes) {
  char buf[9];
  std::memset(buf, 'x', sizeof(buf));
  EncodeFixed64(buf, 0x0807060504030201ull);
  EXPECT_EQ(DecodeFixed64(buf), 0x0807060504030201ull);
  EXPECT_EQ(buf[8], 'x');
}

TEST(CodingTest, VarintKnownAnswers) {
  std::string s;
  PutVarint32(&s, 0);
  PutVarint32(&s, 127);
  PutVarint32(&s, 128);
  PutVarint32(&s, 300);
  EXPECT_EQ(s, std::string("\x00\x7f\x80\x01\xac\x02", 6));
}

TEST(CodingTest, Varint32RoundTripAtBoundaries) {
  std::vector<uint32_t> values;
  for (uint32_t shift = 0; shift < 32; ++shift) {
    const uint32_t v = 1u << shift;
    values.push_back(v - 1);
    values.push_back(v);
    values.push_back(v + 1);
  }
  values.push_back(std::numeric_limits<uint32_t>::max());

  std::string s;
  for (uint32_t v : values) {
    PutVarint32(&s, v);
  }
  std::string_view input(s);
  for (uint32_t expected : values) {
    uint32_t actual = 0;
    const size_t before = input.size();
    ASSERT_TRUE(GetVarint32(&input, &actual));
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(before - input.size(),
              static_cast<size_t>(VarintLength(expected)));
  }
  EXPECT_TRUE(input.empty());
}

TEST(CodingTest, Varint64RoundTripAtBoundaries) {
  std::vector<uint64_t> values = {0, 100, std::numeric_limits<uint64_t>::max(),
                                  std::numeric_limits<uint64_t>::max() - 1};
  for (uint32_t k = 0; k < 64; ++k) {
    const uint64_t power = 1ull << k;
    values.push_back(power);
    values.push_back(power - 1);
    values.push_back(power + 1);
  }
  std::string s;
  for (uint64_t v : values) {
    PutVarint64(&s, v);
  }
  std::string_view input(s);
  for (uint64_t expected : values) {
    uint64_t actual = 0;
    ASSERT_TRUE(GetVarint64(&input, &actual));
    EXPECT_EQ(actual, expected);
  }
  EXPECT_TRUE(input.empty());
}

TEST(CodingTest, EveryProperPrefixOfVarint32IsRejected) {
  std::string s;
  PutVarint32(&s, std::numeric_limits<uint32_t>::max());
  for (size_t len = 0; len < s.size(); ++len) {
    uint32_t value = 0;
    EXPECT_EQ(GetVarint32Ptr(s.data(), s.data() + len, &value), nullptr)
        << "prefix length " << len;
  }
}

TEST(CodingTest, EveryProperPrefixOfVarint64IsRejected) {
  std::string s;
  PutVarint64(&s, std::numeric_limits<uint64_t>::max());
  ASSERT_EQ(s.size(), 10u);
  for (size_t len = 0; len < s.size(); ++len) {
    uint64_t value = 0;
    EXPECT_EQ(GetVarint64Ptr(s.data(), s.data() + len, &value), nullptr)
        << "prefix length " << len;
    std::string_view input(s.data(), len);
    EXPECT_FALSE(GetVarint64(&input, &value)) << "prefix length " << len;
  }
}

TEST(CodingTest, OverlongVarint32IsRejected) {
  // Five continuation bytes: more than 32 bits.
  const std::string too_long("\xff\xff\xff\xff\xff\x01", 6);
  uint32_t v = 0;
  EXPECT_EQ(
      GetVarint32Ptr(too_long.data(), too_long.data() + too_long.size(), &v),
      nullptr);
  // Fifth byte with bits above 2^32.
  const std::string overflow("\xff\xff\xff\xff\x1f", 5);
  EXPECT_EQ(
      GetVarint32Ptr(overflow.data(), overflow.data() + overflow.size(), &v),
      nullptr);
}

TEST(CodingTest, TenthVarint64ByteAboveOneIsRejected) {
  std::string max;
  PutVarint64(&max, std::numeric_limits<uint64_t>::max());
  ASSERT_EQ(static_cast<uint8_t>(max[9]), 0x01);
  std::string overflow = max;
  overflow[9] = 0x02;  // bit 64
  uint64_t v = 0;
  EXPECT_EQ(
      GetVarint64Ptr(overflow.data(), overflow.data() + overflow.size(), &v),
      nullptr);
  const std::string too_long(11, '\xff');
  EXPECT_EQ(
      GetVarint64Ptr(too_long.data(), too_long.data() + too_long.size(), &v),
      nullptr);
}

TEST(CodingTest, LengthPrefixedSlicesRoundTrip) {
  std::string s;
  PutLengthPrefixedSlice(&s, "");
  PutLengthPrefixedSlice(&s, "foo");
  PutLengthPrefixedSlice(&s, std::string(300, 'x'));
  std::string_view input(s);
  std::string_view v;
  ASSERT_TRUE(GetLengthPrefixedSlice(&input, &v));
  EXPECT_EQ(v, "");
  ASSERT_TRUE(GetLengthPrefixedSlice(&input, &v));
  EXPECT_EQ(v, "foo");
  ASSERT_TRUE(GetLengthPrefixedSlice(&input, &v));
  EXPECT_EQ(v, std::string(300, 'x'));
  EXPECT_FALSE(GetLengthPrefixedSlice(&input, &v));  // exhausted
}

TEST(CodingTest, LengthPrefixLongerThanInputIsRejected) {
  std::string bad;
  PutVarint32(&bad, 5);
  bad += "ab";
  std::string_view input(bad);
  std::string_view v;
  EXPECT_FALSE(GetLengthPrefixedSlice(&input, &v));
}

// ---------------------------------------------------------------- CRC32

TEST(Crc32Test, StandardCheckValues) {
  // Check value of CRC-32/ISO-HDLC (IEEE 802.3).
  EXPECT_EQ(crc32::Value("123456789"), 0xCBF43926u);
  EXPECT_EQ(crc32::Value(""), 0u);
  EXPECT_EQ(crc32::Value("a"), 0xE8B7BE43u);
  EXPECT_EQ(crc32::Value("The quick brown fox jumps over the lazy dog"),
            0x414FA339u);
}

TEST(Crc32Test, ExtendIsConcatenation) {
  Random rnd(301);
  const std::string data = test::RandomBytes(&rnd, 1000);
  const uint32_t whole = crc32::Value(data);
  for (size_t split : {size_t{0}, size_t{1}, size_t{3}, size_t{4}, size_t{5},
                       size_t{500}, size_t{999}, size_t{1000}}) {
    const uint32_t first = crc32::Value(data.data(), split);
    EXPECT_EQ(crc32::Extend(first, data.data() + split, data.size() - split),
              whole)
        << "split at " << split;
  }
}

TEST(Crc32Test, DetectsEverySingleBitFlip) {
  std::string data = "lsm-hdv write-ahead log payload";
  const uint32_t original = crc32::Value(data);
  for (size_t i = 0; i < data.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      data[i] = static_cast<char>(data[i] ^ (1 << bit));
      EXPECT_NE(crc32::Value(data), original);
      data[i] = static_cast<char>(data[i] ^ (1 << bit));
    }
  }
}

// ---------------------------------------------------------- MurmurHash3

TEST(MurmurHashTest, EmptyInputWithZeroSeedIsZero) {
  const Hash128 h = MurmurHash3_x64_128("", 0);
  EXPECT_EQ(h.h1, 0u);
  EXPECT_EQ(h.h2, 0u);
}

TEST(MurmurHashTest, SMHasherVerificationValue) {
  // Verification procedure from SMHasher: hash keys {0}, {0,1}, ...,
  // {0..254} with seed 256 - len, then hash the concatenated results.
  uint8_t key[256];
  uint8_t hashes[256 * 16];
  for (int i = 0; i < 256; ++i) {
    key[i] = static_cast<uint8_t>(i);
    const Hash128 h =
        MurmurHash3_x64_128(key, static_cast<size_t>(i), 256u - i);
    EncodeFixed64(reinterpret_cast<char*>(hashes + i * 16), h.h1);
    EncodeFixed64(reinterpret_cast<char*>(hashes + i * 16 + 8), h.h2);
  }
  const Hash128 final_hash = MurmurHash3_x64_128(hashes, sizeof(hashes), 0);
  EXPECT_EQ(static_cast<uint32_t>(final_hash.h1), 0x6384BA69u);
}

TEST(MurmurHashTest, SeedChangesTheHash) {
  const Hash128 a = MurmurHash3_x64_128("hello", 0);
  const Hash128 b = MurmurHash3_x64_128("hello", 1);
  EXPECT_TRUE(a.h1 != b.h1 || a.h2 != b.h2);
}

TEST(MurmurHashTest, InputChangesTheHash) {
  const Hash128 a = MurmurHash3_x64_128("hello", 0);
  const Hash128 c = MurmurHash3_x64_128("hellp", 0);
  EXPECT_TRUE(a.h1 != c.h1 || a.h2 != c.h2);
}

// ---------------------------------------------------------------- Status

TEST(StatusTest, DefaultIsOk) {
  EXPECT_TRUE(Status().ok());
  EXPECT_EQ(Status::OK().to_string(), "OK");
}

TEST(StatusTest, EachCodeHasItsPredicate) {
  EXPECT_NOT_FOUND(Status::NotFound("x"));
  EXPECT_CORRUPTION(Status::Corruption("x"));
  EXPECT_IO_ERROR(Status::IOError("x"));
  EXPECT_INVALID_ARGUMENT(Status::InvalidArgument("x"));
  EXPECT_NOT_SUPPORTED(Status::NotSupported("x"));
  EXPECT_ALREADY_EXISTS(Status::AlreadyExists("x"));
  EXPECT_TRUE(Status::AlreadyExists("x").is_already_exists());
  EXPECT_FENCED(Status::Fenced("x"));
  EXPECT_TRUE(Status::Fenced("x").is_fenced());
  EXPECT_FALSE(Status::NotFound("x").ok());
  EXPECT_FALSE(Status::NotFound("x").is_corruption());
}

TEST(StatusTest, ToStringNamesCodeAndMessage) {
  EXPECT_EQ(Status::NotFound("missing").to_string(), "NotFound: missing");
  EXPECT_EQ(Status::IOError().to_string(), "IO error");
  EXPECT_EQ(Status(StatusCode::kCorruption, "crc").to_string(),
            "Corruption: crc");
}

TEST(StatusTest, EveryCodeHasItsOwnText) {
  const struct {
    StatusCode code;
    const char* text;
    const char* name;
  } kCodes[] = {
      {StatusCode::kOk, "OK", "kOk"},
      {StatusCode::kNotFound, "NotFound", "kNotFound"},
      {StatusCode::kCorruption, "Corruption", "kCorruption"},
      {StatusCode::kIOError, "IO error", "kIOError"},
      {StatusCode::kInvalidArgument, "Invalid argument", "kInvalidArgument"},
      {StatusCode::kNotSupported, "Not supported", "kNotSupported"},
      {StatusCode::kAlreadyExists, "Already exists", "kAlreadyExists"},
      {StatusCode::kFenced, "Fenced", "kFenced"},
  };
  for (const auto& c : kCodes) {
    EXPECT_EQ(Status(c.code, "").to_string(), c.text);
    std::ostringstream os;
    os << c.code;
    EXPECT_EQ(os.str(), c.name);
  }
}

TEST(StatusTest, StreamsLikeToString) {
  std::ostringstream os;
  os << Status::Corruption("bad block");
  EXPECT_EQ(os.str(), "Corruption: bad block");
}

TEST(StatusTest, EqualityComparesCodeAndMessage) {
  EXPECT_EQ(Status::IOError("a"), Status::IOError("a"));
  EXPECT_FALSE(Status::IOError("a") == Status::IOError("b"));
  EXPECT_FALSE(Status::IOError("a") == Status::Corruption("a"));
}

// ------------------------------------------------------ comparators/keys

TEST(ComparatorTest, BytewiseIsUnsignedLexicographic) {
  const Comparator* cmp = BytewiseComparator();
  EXPECT_LT(cmp->Compare("a", "b"), 0);
  EXPECT_GT(cmp->Compare("b", "a"), 0);
  EXPECT_EQ(cmp->Compare("abc", "abc"), 0);
  EXPECT_LT(cmp->Compare("ab", "abc"), 0);  // prefix sorts first
  EXPECT_LT(cmp->Compare("", "a"), 0);
  // 0xff must sort after 0x01 (unsigned comparison).
  EXPECT_LT(cmp->Compare(std::string(1, '\x01'), std::string(1, '\xff')), 0);
}

// Keys are views: whatever follows a view in memory is not part of it.
TEST(ComparatorTest, ComparesOnlyTheBytesOfTheViews) {
  const Comparator* cmp = BytewiseComparator();
  const std::string_view ab = std::string_view("abz").substr(0, 2);
  const std::string_view ab0("ab\0", 3);
  EXPECT_LT(cmp->Compare(ab, ab0), 0);
  EXPECT_GT(cmp->Compare(ab0, ab), 0);
  EXPECT_GT(cmp->Compare("abc", "ab"), 0);  // the longer key sorts last
}

// ---------------------------------------------------------------- random

// xorshift64* (util/random.h): the first outputs for seed 1.
TEST(RandomTest, KnownAnswers) {
  Random rnd(1);
  EXPECT_EQ(rnd.Next(), 0x47e4ce4b896cdd1dull);
  EXPECT_EQ(rnd.Next(), 0xabcfa6a8e079651dull);
  EXPECT_EQ(rnd.Next(), 0xb9d10d8feb731f57ull);
}

// Seed 0 would make xorshift return 0 forever; it is replaced.
TEST(RandomTest, SeedZeroGivesARealSequence) {
  Random rnd(0);
  std::set<uint64_t> seen;
  for (int i = 0; i < 10; ++i) {
    seen.insert(rnd.Next());
  }
  EXPECT_EQ(seen.size(), 10u);
}

TEST(RandomTest, UniformAndOneInHaveTheirRates) {
  Random rnd(301);
  std::vector<int> counts(10, 0);
  int ones = 0;
  for (int i = 0; i < 40000; ++i) {
    ++counts[rnd.Uniform(10)];
    ones += rnd.OneIn(4) ? 1 : 0;
  }
  for (int c : counts) {
    EXPECT_NEAR(c, 4000, 400);
  }
  EXPECT_NEAR(ones, 10000, 500);
}

TEST(InternalKeyTest, TagKnownAnswer) {
  // fixed64(seq << 8 | type), little-endian.
  const std::string ikey = MakeInternalKey("k", 0x010203, kTypeDeletion);
  EXPECT_EQ(ikey, std::string("k\x02\x03\x02\x01\x00\x00\x00\x00", 9));
}

TEST(InternalKeyTest, EncodeParseRoundTrip) {
  const std::string ikey = MakeInternalKey("user", 12345, kTypeDeletion);
  ASSERT_EQ(ikey.size(), 4u + kTagSize);
  ParsedInternalKey parsed;
  ASSERT_TRUE(ParseInternalKey(ikey, &parsed));
  EXPECT_EQ(parsed.user_key, "user");
  EXPECT_EQ(parsed.sequence, 12345u);
  EXPECT_EQ(parsed.type, kTypeDeletion);
  EXPECT_EQ(ExtractUserKey(ikey), "user");
}

TEST(InternalKeyTest, EmptyUserKeyRoundTrips) {
  const std::string ikey = MakeInternalKey("", 7, kTypeValue);
  ASSERT_EQ(ikey.size(), kTagSize);
  ParsedInternalKey parsed;
  ASSERT_TRUE(ParseInternalKey(ikey, &parsed));
  EXPECT_EQ(parsed.user_key, "");
  EXPECT_EQ(parsed.sequence, 7u);
}

TEST(InternalKeyTest, LargestSequenceRoundTrips) {
  const std::string ikey = MakeInternalKey("k", kMaxSequenceNumber, kTypeValue);
  ParsedInternalKey parsed;
  ASSERT_TRUE(ParseInternalKey(ikey, &parsed));
  EXPECT_EQ(parsed.sequence, kMaxSequenceNumber);
  EXPECT_EQ(kMaxSequenceNumber, (uint64_t{1} << 56) - 1);
}

TEST(InternalKeyTest, ShortKeyIsMalformed) {
  const InternalKeyComparator icmp(BytewiseComparator());
  ParsedInternalKey parsed;
  EXPECT_FALSE(ParseInternalKey("short", &parsed));
  EXPECT_FALSE(ParseInternalKey(std::string(kTagSize - 1, '\x01'), &parsed));
  EXPECT_FALSE(icmp.IsWellFormed("short"));
}

TEST(InternalKeyTest, UnknownTypeIsMalformed) {
  const InternalKeyComparator icmp(BytewiseComparator());
  std::string bad_type = MakeInternalKey("k", 1, kTypeValue);
  bad_type[bad_type.size() - kTagSize] = 0x7f;  // type byte
  ParsedInternalKey parsed;
  EXPECT_FALSE(ParseInternalKey(bad_type, &parsed));
  EXPECT_FALSE(icmp.IsWellFormed(bad_type));
  EXPECT_TRUE(icmp.IsWellFormed(MakeInternalKey("k", 1, kTypeValue)));
}

TEST(InternalKeyTest, OrderIsUserKeyAscSequenceDesc) {
  const InternalKeyComparator icmp(BytewiseComparator());
  const std::string a5 = MakeInternalKey("a", 5, kTypeValue);
  const std::string a7 = MakeInternalKey("a", 7, kTypeValue);
  const std::string b1 = MakeInternalKey("b", 1, kTypeValue);
  EXPECT_LT(icmp.Compare(a7, a5), 0);  // newer first
  EXPECT_LT(icmp.Compare(a5, b1), 0);
  EXPECT_LT(icmp.Compare(a7, b1), 0);
  EXPECT_EQ(icmp.Compare(a5, a5), 0);
}

TEST(InternalKeyTest, LookupKeySortsBetweenVersions) {
  const InternalKeyComparator icmp(BytewiseComparator());
  const LookupKey lk("a", 6);
  EXPECT_GT(
      icmp.Compare(lk.internal_key(), MakeInternalKey("a", 7, kTypeValue)), 0);
  EXPECT_LT(
      icmp.Compare(lk.internal_key(), MakeInternalKey("a", 6, kTypeValue)), 0);
  // The seek target carries the largest type, so it equals a tombstone at
  // the same sequence: Seek lands on it (the first key >= target).
  EXPECT_EQ(
      icmp.Compare(lk.internal_key(), MakeInternalKey("a", 6, kTypeDeletion)),
      0);
  EXPECT_EQ(lk.user_key(), "a");
}

// The cycle the review found with the old fallback order for short keys:
// with well-formed keys only, the order is a strict weak order.
TEST(InternalKeyTest, OrderIsAntisymmetricAndTransitiveOnSamples) {
  const InternalKeyComparator icmp(BytewiseComparator());
  std::vector<std::string> keys;
  for (const char* user : {"", "a", "ab", "b", "\xff"}) {
    for (SequenceNumber seq :
         {SequenceNumber{1}, SequenceNumber{2}, kMaxSequenceNumber}) {
      for (ValueType t : {kTypeValue, kTypeDeletion}) {
        keys.push_back(MakeInternalKey(user, seq, t));
      }
    }
  }
  auto sign = [](int r) { return (r > 0) - (r < 0); };
  for (const auto& a : keys) {
    for (const auto& b : keys) {
      ASSERT_EQ(sign(icmp.Compare(a, b)), -sign(icmp.Compare(b, a)));
      for (const auto& c : keys) {
        if (icmp.Compare(a, b) < 0 && icmp.Compare(b, c) < 0) {
          ASSERT_LT(icmp.Compare(a, c), 0);
        }
      }
    }
  }
}

bool StoppedByAbort(int exit_status) {
#if defined(_WIN32)
  return exit_status != 0;  // there are no signals
#else
  return ::testing::KilledBySignal(SIGABRT)(exit_status);
#endif
}

// A user key where an internal key belongs is a mistake in the program. The
// process stops, in a Release build too, instead of reading outside the key.
// Every search goes through one of these two functions.
TEST(InternalKeyDeathTest, KeyWithoutATagStopsTheProcess) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const InternalKeyComparator icmp(BytewiseComparator());
  const std::string good = MakeInternalKey("apple", 1, kTypeValue);
  for (const std::string& key :
       {std::string(), std::string("apple"), std::string(7, 'x')}) {
    const std::string message =
        ": not an internal key: " + std::to_string(key.size()) + " bytes";
    EXPECT_EXIT(icmp.Compare(key, good), StoppedByAbort, "Compare" + message);
    EXPECT_EXIT(icmp.Compare(good, key), StoppedByAbort, "Compare" + message);
    EXPECT_EXIT((void)ExtractUserKey(key), StoppedByAbort,
                "ExtractUserKey" + message);
  }
  // Eight bytes are enough: the tag of an empty user key.
  EXPECT_EQ(ExtractUserKey(std::string(8, '\1')), "");
}

TEST(InternalKeyTest, TagPackingRoundTrips) {
  const uint64_t tag = PackTag(kMaxSequenceNumber, kTypeDeletion);
  const UnpackedTag unpacked = UnpackTag(tag);
  EXPECT_EQ(unpacked.sequence, kMaxSequenceNumber);
  EXPECT_EQ(unpacked.type, kTypeDeletion);
}

// ---------------------------------------------------------------- names

TEST(FileNameTest, BuildsNames) {
  EXPECT_EQ(WalFileName("db", FileNumber(7)), "db/000007.log");
  EXPECT_EQ(TableFileName("db", FileNumber(123456789)), "db/123456789.sst");
  EXPECT_EQ(TempFileName("db", FileNumber(3)), "db/000003.tmp");
  EXPECT_EQ(ManifestFileName("db", FileNumber(5)), "db/MANIFEST-000005");
  EXPECT_EQ(CurrentFileName("db"), "db/CURRENT");
  EXPECT_EQ(LockFileName("db"), "db/LOCK");
}

TEST(FileNameTest, ParsesEveryKind) {
  struct Case {
    const char* name;
    uint64_t number;
    FileType type;
  };
  const Case cases[] = {
      {"000007.log", 7, FileType::kWalFile},
      {"000042.sst", 42, FileType::kTableFile},
      {"1234567.sst", 1234567, FileType::kTableFile},
      {"000003.tmp", 3, FileType::kTempFile},
      {"MANIFEST-000005", 5, FileType::kManifestFile},
      {"CURRENT", 0, FileType::kCurrentFile},
      {"LOCK", 0, FileType::kLockFile},
  };
  for (const auto& c : cases) {
    FileNumber number(999);
    FileType type = FileType::kWalFile;
    ASSERT_TRUE(ParseFileName(c.name, &number, &type)) << c.name;
    EXPECT_EQ(number, FileNumber(c.number)) << c.name;
    EXPECT_EQ(type, c.type) << c.name;
  }
}

TEST(FileNameTest, LargestNumberIsParsed) {
  FileNumber number;
  FileType type;
  ASSERT_TRUE(ParseFileName("1152921504606846976.log", &number, &type));
  EXPECT_EQ(number, FileNumber(kMaxFileNumber));
  // One more, and the first two that do not fit in 64 bits.
  for (const char* name :
       {"1152921504606846977.log", "18446744073709551616.log",
        "18446744073709551617.log"}) {
    EXPECT_FALSE(ParseFileName(name, &number, &type)) << name;
  }
}

TEST(FileNameTest, RejectsForeignNames) {
  FileNumber number;
  FileType type;
  for (const char* name :
       {"", "12.txt", "000012.txt", ".log", "99999999999999999999999.log",
        "MANIFEST", "MANIFEST-", "MANIFEST-12x", "MANIFEST-000012x", "x12.sst",
        "x000012.sst", "LOCK2", "lock", "000012", "000012.",
        // Not the form in which the engine writes a number.
        "42.sst", "00042.sst", "0000042.sst", "01234567.sst", "MANIFEST-5",
        "000000.sst", "+00042.sst", " 00042.sst", "000042.sst "}) {
    EXPECT_FALSE(ParseFileName(name, &number, &type)) << name;
  }
}

}  // namespace
}  // namespace lsm
