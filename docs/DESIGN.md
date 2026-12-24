# ObjectLSM Design Document: Embedded LSM-Tree Key-Value Storage Engine

Sections 1–8 are the original design of the engine; section 9 records what
was implemented and the decisions taken on the way. How the engine keeps its
data in an object store such as Amazon S3 is described in
[OBJECT_STORE.md](OBJECT_STORE.md).

## Project summary

- **Project**: ObjectLSM
- **Document type**: architecture design and the strategy for verifying it
- **Status**: implemented (M0–M5), see section 9; the object store phases
  are in [OBJECT_STORE.md](OBJECT_STORE.md)
- **Language and standard**: C++20 (no third-party runtime libraries or
  database systems)
- **Specification / oracles**: the algorithmic model of the LSM tree
  (Patrick O'Neil et al., 1996); an own block format in the style of LevelDB
  (LevelDB and RocksDB cannot read it and it is not compatible with them,
  see 9.2); oracles: an in-memory model on `std::map` and RocksDB (range
  scans, D-02, see 9.4)
- **Target metrics**: branch coverage of the core ≥ 90%; mutation score
  ≥ 80% (≥ 85% for the SkipList, SSTable, WAL and compaction subsystems)

---

## 1. Goal and description

The project is a self-contained embedded key-value storage engine in C++20
that implements the log-structured merge tree (LSM).

Its main engineering goal is high write throughput: random writes become a
sequential stream of I/O (an append-only WAL and immutable SSTable files).

The library builds as a static or shared library without third-party
runtime dependencies. Its C++ API offers get, put, delete and scan, with
durability guarantees.

The project puts its weight on verifying correctness: mathematical
invariants, property-based testing, fuzzing of the binary parsers and
mutation testing of the boundary conditions with LLVM.

---

## 2. Scope

### 2.1. In scope (MVP)

1. **Write-ahead log (WAL)**:
   - Operations are appended to a binary log before they reach memory.
   - Format (section 4.1): a file header with a magic number and a
     version; each record has the CRC32 of the record, the operation type
     (Put/Delete), the key length (`uint32`), the value length (`uint32`),
     the CRC32 of the header, and the payload.
   - Crash recovery replays the logs to restore the state after a restart
     of the machine or a crash of the process. A torn end of the last log
     ends the replay correctly. A damaged record inside a log, a missing
     log, or a cut log followed by later records: `Open` returns
     `Status::Corruption` and changes no file (9.2, items 5 and 21).
2. **MemTable (concurrent SkipList)**:
   - An own SkipList with probabilistic node heights (*p* = 0.25,
     MaxLevel = 16).
   - `Put`, `Get`, `Delete` (tombstones) and bidirectional iterators.
   - Flush policy (a 4 MB memory threshold): the active MemTable becomes an
     immutable MemTable, and a background flush to disk starts.
3. **SSTable storage and block encoding (sorted string table)**:
   - Immutable files on disk with data blocks of a target size of 4 KB (a
     block is closed as soon as it reaches the target, so it can be a
     little larger, and one large value makes one large block) and an index
     block.
   - Prefix compression (delta encoding) of the keys inside data blocks,
     and, as an extension, LZ4 or zstd compression of whole blocks (9.2,
     item 43).
   - **Bloom filter**: an own bit filter for every SSTable file with *k*
     hash functions, which skips needless disk reads with a false positive
     rate < 1%.
   - **Block cache**: an LRU cache of uncompressed blocks in memory for
     frequent reads.
4. **Compaction engine (leveled)**:
   - Background compaction of each level into the next one with a k-way merge
     (a min-priority queue, `std::priority_queue`): seven levels, each ten
     times as large as the one above it (9.2, item 44).
   - Obsolete versions of keys are dropped; a tombstone is dropped only
     where no older version of its key can remain below it (9.2, item 44).
5. **Public engine API**:
   - `Open(path, Options, &db)`, `Close()`, `Put(key, value)`,
     `Status Get(key, std::string* value)` (`NotFound` if the key is
     absent), `Delete(key)`, `NewIterator()` / `Scan(start_key, end_key)`
     over the range `[start_key, end_key)`, `Sync()`. Keys and values are
     passed as `std::string_view` (section 5).

### 2.2. Out of scope

- Network protocols, RPC, a client-server architecture or sockets.
- SQL, secondary indexes, table schemas and relations.
- Distributed consensus (Raft / Paxos) and sharding across nodes.
- Multi-version transactions (MVCC) with snapshot isolation beyond reading
  the current version.

### 2.3. Concurrency model (thread safety contract)

- **Access to `StorageEngine` from many threads:**
  - `Put`, `Delete`: thread-safe. An internal mutex covers the write to the
    WAL and the switch of the active MemTable. The order of records in the
    WAL is serialized, so writes are linearizable.
  - `Get`: lock-free with respect to readers. `Get` and iterators pin the
    current MemTable, the immutable MemTable and the version of the list
    of files without a mutex: they copy one `shared_ptr` from a
    `LockFreeSharedPtr` (hazard pointers, `src/util/lock_free_ptr.h`). A
    reader waits for no writer, no other reader and no background work,
    even if another thread is stopped in the middle of the same operation.
    The reader takes its sequence number after pinning (9.2, item 14).
    Reads from MemTables and SSTables are thread-safe for any number of
    threads.
  - Reads of tables go through two shared caches, of blocks and of open
    files. Their tables are guarded by short mutexes, with no I/O under
    them. A reader waits in one case only: when `max_open_files` files are
    being read at once (9.2, item 22).
  - All methods may be called at the same time, also while another thread
    calls `Close`. Only the destruction of the engine object has to wait
    until every call has returned.
  - Only a writer freezes a MemTable (makes it immutable), under the same
    mutex under which it writes into it, so writes and freezing never
    overlap.
- **Background threads of the engine:**
  - One background thread flushes the immutable MemTable into an L0 SSTable,
    and `max_background_compactions` threads compact, each one part of a level
    into the next. Two compactions run at once only if they share no table
    and do not write into the same range of a level (9.2, item 44). Readers
    and writers coordinate with them through versions of the list of live
    files (a `Version` behind a `shared_ptr`, and the MANIFEST log of
    changes).
  - A database without a directory also runs a thread that uploads the WAL
    and a thread that deletes garbage (9.2, items 30 and 32).

---

## 3. Architecture and the life of the data

### 3.1. Write pipeline

1. The user calls `db.Put(key, value)` or `db.Delete(key)`.
2. The record is serialized with a CRC32 and appended to the current WAL
   file (`NNNNNN.log`), with an optional `fsync`.
3. The record is added to the in-memory `MemTable` (a SkipList).
4. When the size of the `MemTable` (the bytes its records take, 9.2,
   item 26) reaches `options.write_buffer_size`:
   - The current `MemTable` becomes the immutable MemTable.
   - The current WAL file is synced and closed, and a new one is created.
     The MANIFEST records the final size of the closed log and the number of
     the new one before the first write into it (9.2, item 21).
   - A new active `MemTable` is created.
   - The flush thread writes the immutable MemTable into a new
     Level-0 `.sst` file, with its index block and Bloom filter, and records
     the new file in the MANIFEST; the old WAL is then deleted.

### 3.2. Read pipeline

1. Look up the key in the active `MemTable`. If found, return the value (or
   `NotFound` for a tombstone).
2. Look it up in the immutable MemTable, if one waits for its flush.
3. Look it up in the SSTable files, from the newest to the oldest:
   - Check the file's Bloom filter (if the key is not in it, the file is
     skipped).
   - Binary search in the loaded index block for the offset of the data
     block.
   - Ask the LRU block cache; on a miss, read the block from disk and cache
     it.
   - Search inside the 4 KB data block.
4. Return the value found, or `Status::NotFound`.

`Scan` and iterators merge (k-way) both MemTables, the L0 tables whose key
range overlaps the range of the scan, and the whole of L1 into one ordered
sequence: an L1 table is opened only when the scan reaches it (9.2,
item 23).

### 3.3. Core modules and the planned size of the code

| Module | Responsibility and algorithms | Estimate (lines of code) |
|---|---|---|
| `memtable/` | Multi-linked SkipList, nodes with pointer arrays of different heights, height generation, safe iterators. | 650 |
| `wal/` | Append-only binary writing, CRC32, parsing of records, crash replay. | 450 |
| `sstable/` | Writing immutable files, delta/varint encoding, the binary index block, the SST parser. | 850 |
| `filter/` | Bloom filter: double hashing (Murmur3), the bit array, building and checking. | 300 |
| `cache/` | LRU block cache: a hash table and a doubly linked list with eviction. | 350 |
| `compaction/` | K-way merge of iterators, two-level compaction, dropping obsolete versions and tombstones. | 700 |
| `db/` | The life cycle of `DBImpl`, coordination of the background threads, the public API. | 450 |
| **Core total** | **Algorithmic code only (no tests or benchmarks)** | **~3,750** |

The actual sizes are in 9.1.

---

## 4. Binary storage formats

### 4.1. WAL record format

A WAL file starts with an 8-byte header: the magic `"LSML"` (4 bytes) and
the format version, a `uint32` LE (= 2; the engine also reads version 1,
see 9.2, item 2). Records follow; each record has this layout (refined
during implementation, see 9.3):

- **Record CRC32** (4 bytes, offset 0): the IEEE 802.3 checksum of bytes
  [4, 13) of the record (the type and the lengths), the key and the value.
- **Record type** (1 byte, offset 4): `0x01` PUT, `0x02` DELETE
  (tombstone), `0x03` BATCH (version 2 only; the key length is 0).
- **Key length** (4 bytes, little-endian, offset 5).
- **Value length** (4 bytes, little-endian, offset 9; 0 for DELETE).
- **Header CRC32** (4 bytes, offset 13): the checksum of bytes [0, 13). The
  reader checks it before it uses the lengths, so a damaged length gives
  `Corruption`, not a false "torn end".
- **Key data** (key length bytes, ≤ 64 KiB).
- **Value data** (value length bytes; key + value ≤ 64 MiB).

A BATCH record holds the records of one `WriteBatch`; recovery applies all
of them or none. Its value (≤ 256 MiB, `kMaxBatchSize`) is `count` (`uint32`
LE, ≥ 1) and as many items
`type (1 byte: 0x01 PUT or 0x02 DELETE) | key length uint32 | value length uint32 | key | value`,
with the same rules and limits as PUT and DELETE records; nothing follows
the last item. The items get consecutive sequence numbers; readers see the
batch only once the number of the last one is published.

The limits on the sizes of keys, values and batches are defined in one place
(`include/lsm/options.h`); both the writer and the reader check them.

### 4.2. The mathematics of the subsystems

#### 4.2.1. Sizing the Bloom filter

The optimal number of hash functions *k* and the bits per key *m/n* for a
target false positive rate *p* ≤ 0.01 (1%):

```
m/n = -ln(p) / (ln(2))² ≈ 9.59 ⇒ 10 bits/key
k   = (m/n) * ln(2) = 10 * 0.69315 ≈ 7 hash functions
```

To avoid computing *k* hashes, the filter uses the double hashing of
Kirsch and Mitzenmacher:

```
g_i(x) = h_1(x) + i * h_2(x)  (mod m),  i ∈ [0, k-1]
```

where *h₁(x)* and *h₂(x)* are the two 64-bit halves of the 128-bit
MurmurHash3 (variant x64_128).

#### 4.2.2. The height of the SkipList

The probability that a node reaches height *h*, with *p* = 0.25:

```
P(Height = h) = (1 - p) * p^(h-1)
```

The expected number of comparisons of a search in a SkipList of *N*
elements:

```
E[Search Steps] = O(log_(1/p)(N) / p) = O(log N)
```

### 4.3. SSTable file format (.sst)

A file is a sequence of blocks:

1. **Data blocks 0 ... N**: sorted key-value pairs of a target size (4096
   bytes by default; a block is closed as soon as it reaches the target),
   with an array of restart offsets for binary search over the
   delta-encoded entries.
2. **Filter block**: the serialized Bloom filter of all keys of the file.
3. **Index block**: for each data block, its separator key (the largest key
   in the block) and its BlockHandle (offset + size).
4. **Footer** (a fixed 56 bytes at the very end of the file; refined
   during implementation, see 9.3):
   - Filter block handle (offset: `uint64`, size: `uint64`; size 0 means
     no filter).
   - Index block handle (offset: `uint64`, size: `uint64`).
   - The format version (`uint32`: 2, or 3 for a table written with
     compression), flags (`uint32`, bit 0: the filter is built on user keys;
     in version 3 also bit 1: the table has LZ4 blocks, bit 2: it has zstd
     blocks), the comparator id (`uint32`, the CRC32 of
     `Comparator::Name()`), the CRC32 of the footer (`uint32`, over bytes
     [0, 44)).
   - Magic number (8 bytes): the constant `0xDB47534D5F4B5631`; on disk the
     bytes `31 56 4B 5F 4D 53 47 DB` (`"1VK_MSG"` and `0xDB`).

Each block (data, filter, index) is followed by a trailer. In version 2 it
is the CRC32 of the block (4 bytes). In version 3 it is the compression of the
block (1 byte: 0 none, 1 LZ4, 2 zstd) and the CRC32 of the block as it is
stored and of that byte (5 bytes in all).

---

## 5. C++ API and interfaces

The interface was refined during implementation (the full contracts are the
comments in `include/lsm/*.h`):

```cpp
namespace lsm {

enum class StatusCode {
    kOk = 0,
    kNotFound = 1,
    kCorruption = 2,
    kIOError = 3,
    kInvalidArgument = 4,
    kNotSupported = 5,  // a file of a newer format version (not the same as damaged)
    kAlreadyExists = 6, // a conditional write to an ObjectStore: the object exists
    kFenced = 7         // another writer has taken the database without a directory over (9.2, item 30)
};

class [[nodiscard]] Status {
public:
    static Status OK();  // and NotFound(), Corruption(), IOError(), ...
    bool ok() const;
    bool is_not_found() const;
    bool is_corruption() const;
    bool is_io_error() const;
    bool is_invalid_argument() const;
    bool is_not_supported() const;
    std::string to_string() const;
};

struct Options {
    size_t write_buffer_size = 4 * 1024 * 1024;     // 4 MB MemTable
    std::optional<size_t> block_size;               // the target size of a data block; not set:
                                                    // 4 KB, in an object store 16 KB (9.2, item 40)
    size_t block_cache_capacity = 32 * 1024 * 1024; // 32 MB LRU cache
    int bloom_bits_per_key = 10;                    // ~1% false positives; 0: no filter
    bool sync_wal = false;                          // fsync on every Put
    // Extensions: block_restart_interval, verify_checksums, comparator, env,
    // create_if_missing, error_if_exists, level0_compaction_trigger,
    // level0_stop_writes_trigger, target_file_size, cache_shard_bits,
    // max_open_files. The bounds of each numeric option are written next to
    // it in include/lsm/options.h; Open checks them (InvalidArgument), and no
    // module "fixes" a value.
    // object_store, object_prefix: tables are objects of a store (9.2,
    // item 29). An empty path with an object_store is a database without a
    // directory; wal_upload_interval_ms is how long a write waits in memory
    // for the upload of its group (9.2, item 30).
    // Stores: NewMemObjectStore, NewLocalObjectStore and NewS3ObjectStore
    // (include/lsm/s3_object_store.h; 9.2, item 31).
    // object_gc_delay_ms: how long garbage waits before it is deleted (9.2,
    // item 32); read_only, replica_refresh_ms, replica_min_refresh_ms,
    // checkpoint: replicas (9.2, items 33, 34, 42). compression: LZ4 or zstd
    // for the data blocks of new tables (9.2, item 43). A disk cache is a wrapper of a store,
    // NewCachedObjectStore (9.2, item 37).
};

// Errors are sticky: after the first error status() is not OK and
// Valid() == false. key()/value() require Valid().
class Iterator {
public:
    virtual ~Iterator() = default;
    virtual bool Valid() const = 0;
    virtual void SeekToFirst() = 0;
    virtual void Seek(std::string_view target) = 0;
    virtual void Next() = 0;
    virtual std::string_view key() const = 0;
    virtual std::string_view value() const = 0;
    virtual Status status() const = 0;
};

class StorageEngine {
public:
    static Status Open(const std::string& db_path, const Options& options,
                       std::unique_ptr<StorageEngine>* db);
    virtual ~StorageEngine() = default;

    virtual Status Put(std::string_view key, std::string_view value) = 0;
    virtual Status Delete(std::string_view key) = 0;
    // Atomic: reads see all writes of the batch or none, and recovery after
    // a crash restores all or none (extension, include/lsm/write_batch.h).
    virtual Status Write(const WriteBatch& batch) = 0;
    // OK and *value, or NotFound (the key is absent or deleted).
    virtual Status Get(std::string_view key, std::string* value) = 0;

    // The keys in [start_key, end_key) (the end excluded), as of one moment
    // during the call. end_key "" is the smallest key, so the range is empty.
    virtual std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                           std::string_view end_key) = 0;
    virtual std::unique_ptr<Iterator> NewIterator() = 0;  // no bounds
    virtual Status Sync() = 0;   // fsync of the current WAL
    virtual Status Close() = 0;  // returns the first background error, if any

    // Maintenance and test hooks (extensions): FlushMemTable(),
    // CompactAll(), GetStats(), CheckInvariants().
    // A database without a directory (extensions, 9.2, items 33–35):
    // Refresh() of a replica, CreateCheckpoint(name), DeleteCheckpoint(name),
    // ListCheckpoints(&names) and the static
    // CloneCheckpoint(options, source_prefix, name).
};

} // namespace lsm
```

### 5.2. Iterators and concurrent or later writes (Put/Delete)

- **Snapshot semantics:**
  - `db.Scan(start_key, end_key)` and `db.NewIterator()` create an iterator
    bound to a fixed sequence of versions: it sees every write up to one
    moment between the call and its return, and none after it (9.2,
    item 14).
  - When other threads (or the same one) `Put`/`Delete` after the iterator
    was created, the iterator does not show those changes, but it stays
    memory-safe: no undefined behavior or crash, and a consistent view of
    the data. *(SSTable files are immutable, and SkipList nodes are reached
    through atomic pointers and `shared_ptr`s, so an active iterator's state
    cannot be destroyed under it.)*
- **Compaction:**
  - The SSTable files that an open iterator reads are held by
    `std::shared_ptr`. Even when a compaction has merged them into
    new files, the old files are not deleted from disk until the iterator
    is destroyed (its destructor releases the reference).
- **Lifetime:**
  - An iterator holds everything it reads, so it keeps working after
    `Close` and after the engine is destroyed. If the database is opened
    again, the new engine may delete tables that the old iterator needs,
    and the iterator then ends with an error. The `Env` and the
    `Comparator` of the options must outlive the engine and all its
    iterators.

---

## 6. Testing strategy

### 6.1. Methods and tools

| Level | Method | Tools | Goal and object of the check |
|---|---|---|---|
| L1 | Unit testing | Google Test | Each algorithm on its own (SkipList, Bloom filter, LRU cache, binary encoding). |
| L2 | Property-based testing | RapidCheck | Thousands of random operations against mathematical invariants. |
| L3 | Differential testing | RocksDB C++ / `std::map` | The same random sequences on our engine and on reference oracles. |
| L4 | Fuzzing | LLVM libFuzzer | Malformed or damaged SSTable and WAL blocks: errors are handled, with no undefined behavior or crash. |
| L5 | Fault injection | Mock VFS / Linux system call interception | Power cuts (crash recovery) and disk failures (ENOSPC, EIO). |
| L6 | Mutation testing | Mull (LLVM IR) | How many mutants survive (faults injected into binary search, CRC computation, compaction). |
| L7 | Dynamic analysis and sanitizers | Valgrind, ASan/UBSan/TSan | No leaks, undefined behavior, data races or invalid memory accesses under load. |
| L8 | Benchmarking | Google Benchmark, perf | Read and write throughput (ops/s), operation latency (p50, p99), and the slowdown during compaction. |

### 6.2. Catalogue of checks and invariants

#### L1: Unit tests (Google Test)

- **U-01**: SkipList: insertion, lookup and deletion on 100,000 random keys;
  the order of the iterator.
- **U-02**: Bloom filter: no false negatives (a key that was added is never
  rejected) and a measured false positive rate (≤ 1.2% at 10 bits per key).
- **U-03**: LRU block cache: the least recently used entries are evicted
  when the memory limit is exceeded; a lookup refreshes an entry.
- **U-04**: SSTable builder and reader: the format, the magic number, and
  decoding of the delta-encoded blocks.
- **U-05**: WAL writer: the CRC32 is right, and a changed byte in the body
  of a record is detected.

#### L2: Property-based tests (RapidCheck)

- **P-01** (block round trip): `decodeBlock(encodeBlock(entries)) == entries`
  for any valid sorted set of keys and values.
- **P-02** (read after delete): for any sequence of operations on a key *k*,
  if the last one was `Delete(k)`, then `Get(k)` returns
  `Status::NotFound`.
- **P-03** (iterator order): for any stored data, `Scan(start, end)` returns
  keys *k₁ < k₂ < ... < kₙ*, each strictly greater than the one before in
  lexicographic order.
- **P-04** (compaction): the set of key-value pairs that `Scan()` sees
  before a compaction is exactly the set after it.

#### L3: Differential testing

- **D-01**: a harness generates random sequences of *N* = 50,000 operations
  (Put, Get, Delete, Scan). Each operation goes both to the engine and to a
  `std::map<std::string, std::string>`, and their results must match after
  every operation.
- **D-02**: range scans compared with RocksDB at the edges (an empty range,
  a range beyond the keys, keys with a common prefix).

#### L4: Fuzzing (LLVM libFuzzer)

- **F-01** (SSTable parser): mutated bytes in data blocks, index blocks and
  the footer. The engine must return `Status::Corruption`, never a heap
  buffer overflow, a segmentation fault or undefined behavior.
- **F-02** (WAL replay): cut and damaged logs with random bit flips. Replay
  must restore the records up to the first damaged one and stop without a
  crash.

#### L5: Fault injection and crash consistency

- **FI-01** (torn write): the process dies in the middle of writing a WAL
  block (half of its bytes are written). After `Open()` every write up to
  the cut is restored.
- **FI-02** (full disk): the system returns `ENOSPC` while the immutable
  MemTable is being flushed. The engine must not lose the data in memory
  and must return a clear error to the user.

#### L6: Mutation testing (Mull)

- **M-01** (SkipList boundaries): mutations of comparisons (`<` to `<=`, a
  skipped update of a level `forward[i]`). U-01 and P-03 must fail.
- **M-02** (Bloom filter logic): changed coefficients in the double hashing
  of Kirsch and Mitzenmacher, or changed masks of the bit array. U-02 must
  detect the false negatives.
- **M-03** (binary search in an SST): mutated exit conditions
  (`low <= high`) and computation of `mid`. P-01 and U-04 must fail.
- **M-04** (tombstone pruning): the check for a deletion marker removed from
  the k-way merge. P-02 and P-04 must detect the deleted key coming back.

#### L7: Dynamic analysis and concurrency (ASan, TSan, UBSan)

- **S-01** (memory): the whole suite under AddressSanitizer and
  LeakSanitizer: no use after free, heap buffer overflow or leak.
- **S-02** (data races): 16 threads at once (Put, Get, Delete and active
  Scan iterators) under ThreadSanitizer: no data race on MemTables or file
  descriptors.
- **S-03** (undefined behavior): little-endian serialization of numbers and
  CRC32 computation under UBSan: no signed overflow and no invalid shift.

#### L8: Performance (Google Benchmark)

- **B-01** (sequential write throughput): writes in batches (target:
  ≥ 150,000 ops/s).
- **B-02** (random read latency): random reads from a cold and a warm cache
  (p50, p99).
- **B-03** (compaction overhead): how a background k-way merge slows reads
  down.
- **B-04** (write amplification; added with item 44 of 9.2): bytes that the
  engine writes per byte written to it, for databases of growing size.

---

## 7. Quality gates (CI)

- **G-01 (coverage)**: branch coverage of the core ≥ 90%, line coverage
  ≥ 92% (measured with llvm-cov / lcov).
- **G-02 (mutation score)**: the Mull mutation score ≥ 80% (≥ 85% for
  `sstable/`, `memtable/`, `wal/`). Each surviving mutant is either killed
  by a new test or documented as equivalent.
- **G-03 (sanitizers)**: every test passes under Valgrind, AddressSanitizer
  (ASan), UndefinedBehaviorSanitizer (UBSan) and ThreadSanitizer (TSan)
  without a single warning.
- **G-04 (fuzzing)**: at least an hour of continuous libFuzzer runs on a
  corpus of damaged files without a crash.

---

## 8. Milestones

```
M0: Project skeleton & CI
 └──> M1: MemTable & WAL (RapidCheck)
       └──> M2: SSTable, Bloom Filter & LRU
             └──> M3: Compaction & API (Differential)
                   └──> M4: Fuzzing
                         └──> M5: Mutation Testing & Release
```

- **M0**: CMake/CTest, Google Test, clang sanitizers and CI on GitHub
  Actions.
- **M1**: the `MemTable` (SkipList) and the binary `WAL`, with RapidCheck
  invariants (P-01, P-02).
- **M2**: the SSTable builder, the block parser, the Bloom filter, the LRU
  cache.
- **M3**: the compaction engine (k-way merge), the public API
  `Scan`/`Put`/`Get`/`Delete`, differential tests against `std::map`,
  multi-threaded stress tests under TSan.
- **M4**: fuzzing with libFuzzer.
- **M5**: mutation testing with Mull, tests strengthened to a mutation score
  ≥ 80%, and the record of section 9.

---

## 9. Implementation status

> This section was added during implementation. Where sections 1–8 left a
> detail open or contradicted themselves, the decision is recorded here (9.2,
> 9.3), and the places in sections 1–8 were corrected with a reference here.
> The rest of sections 1–8 is the original plan; the deviations from it are
> listed in 9.7.

### 9.1. Milestones M0–M5

| Milestone | What is implemented | Code | State |
|---|---|---|---|
| M0 | CMake/CTest, Google Test, RapidCheck, the `LSM_SANITIZE` option (ASan/UBSan/TSan), CI on GitHub Actions | `CMakeLists.txt`, `tests/CMakeLists.txt`, `.github/workflows/ci.yml` | done |
| M1 | Arena, a concurrent SkipList (*p* = 1/4, MaxLevel = 16, bidirectional iterator), a MemTable with tombstones and a flush policy, WAL writer and reader | `src/util/`, `src/format/`, `src/memtable/`, `src/wal/` | done |
| M2 | Delta/varint blocks with restart points, SSTable builder and reader, Bloom filter (Murmur3 + Kirsch-Mitzenmacher), a sharded LRU block cache, a cache of open files, the flush of a MemTable into an L0 SSTable, the file system abstraction `Env` (the real file system and one in memory) | `src/sstable/`, `src/filter/`, `src/cache/`, `src/db/builder.*`, `include/lsm/env.h`, `src/env/` | done |
| M3 | MANIFEST and CURRENT (`VersionEdit`, `VersionSet`), k-way merge (`MergingIterator` on a `std::priority_queue`), `CompactionIterator`, compaction L0 → L1 with the output split by `target_file_size`; the `StorageEngine` (`DBImpl`): a WAL per MemTable, named in the MANIFEST, one background thread for flushes and compactions, recovery that checks that the logs are complete, reads without a mutex, an iterator with a snapshot and range bounds, deletion of obsolete files, a lock on the directory | `src/db/`, `src/compaction/`, `src/util/lock_free_ptr.h`, `include/lsm/db.h` | done |
| M4 | 5 libFuzzer targets with status oracles (`wal_reader`, `block`, `table`, `version_edit`, `recovery`), a standalone mutation driver that runs the same targets in ctest | `fuzz/` | done |
| M5 | The coverage gate G-01 (llvm-cov) in CI; the Mull gate G-02 in CI, one job per module, each failing below its threshold (9.5); a `valgrind` job (G-03); tests that intercept system calls (`lsm_syscall_tests`); scans compared with RocksDB (D-02); benchmarks B-01…B-03; tools for a real environment: `lsm_cli` (working with a database by hand), `lsm_crashtest` (kills a writer process for real and checks the recovery), `lsm_soak` (a long load on disk with a `std::map` oracle) | `scripts/coverage.sh`, `scripts/valgrind.sh`, `mull.yml`, `bench/`, `tools/`, `.github/workflows/ci.yml` | done |

**Size of the code at the end of M5.** The core (`src/` and `include/`, 70
files): 6,691 lines of code without blank lines and comment lines (8,847
lines in all). For comparison: tests 12,459 lines of code, fuzzing 631,
benchmarks 207, tools 1,124.

| Module | Lines of code |
|---|---|
| `src/db/` | 2,228 |
| `src/sstable/` | 1,039 |
| `src/env/` | 818 |
| `src/util/` | 637 |
| `src/memtable/` | 400 |
| `src/cache/` | 392 |
| `src/wal/` | 352 |
| `src/compaction/` | 299 |
| `src/format/` | 165 |
| `src/filter/` | 138 |
| `include/lsm/` | 223 |

**Tests.** At the end of M5, ctest on Linux ran 618 tests: 584 Google Test
tests (`lsm_tests`), 6 tests that intercept system calls
(`lsm_syscall_tests`), 20 RapidCheck properties (`lsm_property_tests`), 5
runs of the fuzz targets with the standalone driver (`fuzz_<target>_smoke`,
1,500 to 20,000 mutations each) and 3 runs of the tools on a real file
system (`tools_crash_loop_smoke`: 8 kills of the process;
`tools_soak_smoke`: 20,000 operations; `tools_cli`: the commands of
`lsm_cli`). On Windows 602: without the tests that need POSIX. With
`-DLSM_WITH_ROCKSDB=ON`, 3 comparisons with RocksDB (D-02) are added. After
the object store phases, ctest runs 1,095 tests on Linux (with RocksDB) and
1,036 on Windows. A failed RapidCheck property can be replayed:
`RC_PARAMS="seed=<seed from the output>" build/tests/lsm_property_tests`.

### 9.2. Decisions taken during implementation

Each decision is checked by the test named with it.

1. **Format compatibility.** The format is only in the style of LevelDB,
   and LevelDB and RocksDB cannot read it: the checksum is CRC-32 IEEE 802.3
   (not a masked CRC-32C), the block trailer has no compression byte or, in
   version 3, another meaning of it, and the footer has a version, flags and a comparator id. What is right is
   decided by section 4, not by the code: `TableTest.MagicNumberKnownAnswer`,
   `FooterFieldsKnownAnswer`, `FirstDataBlockKnownAnswer`,
   `BlockTest.LayoutKnownAnswer`, `WalTest.RecordLayoutKnownAnswer`,
   `FileHeaderKnownAnswer`, `VersionEditTest.KnownAnswerForCounters`: the
   expected bytes are written out by hand from sections 4.1, 4.3 and 9.3.
2. **Format versions.** A WAL has a file header with a version, a table a
   version in its footer. A file of another version gives
   `Status::NotSupported`, not `Corruption`, so recovery tells a foreign
   format from damage (`WalTest.OtherFormatVersionIsNotSupported`,
   `TableTest.OtherFormatVersionIsNotSupported`,
   `UnknownFlagIsNotSupported`). WAL version 2 added BATCH records (4.1);
   the writer writes version 2 (the MANIFEST too), and the reader reads
   versions 1 and 2, while type `0x03` in a version-1 file is unknown. So
   the engine opens databases of the previous version, and the previous
   version refuses a database that the new engine has opened with
   `NotSupported`, not with `Corruption` (`WalTest.Version1LogIsRead`,
   `BatchInAVersion1LogIsAnUnknownType`, `FileHeaderKnownAnswer`).
3. **A file records how it was made.** The footer of a table holds the flag
   "filter on user keys" and the comparator id; the MANIFEST holds the name
   of the comparator. Opening with another comparator or in another filter
   mode gives `InvalidArgument` (`TableTest.OtherComparatorIsInvalidArgument`,
   `OtherFilterModeIsInvalidArgument`,
   `VersionSetTest.OtherComparatorIsInvalidArgument`,
   `EngineTest.OtherComparatorIsRejectedAtOpen`).
4. **Sequence numbers are not stored in the WAL.** The engine never appends
   to an existing log: every MemTable and every `Open` starts a new WAL
   file. The MANIFEST record of a flush records at once the new table, the
   number of the first live WAL (`log_number`) and `last_sequence`. Replay
   numbers the records from `last_sequence + 1` in the order of files and
   records, so the numbers never overlap those in tables, and a log that is
   already in a table is not replayed again
   (`EngineTest.SequenceNumbersContinueAcrossReopen`, `ReopenReplaysTheWal`,
   `RecoveryFlushesALargeLogIntoSeveralTables`). The last write gets number
   2⁵⁶ − 1; the next `Put` gives `InvalidArgument`, and a WAL with more
   records than numbers left is `Corruption` at `Open`
   (`SequenceNumbersEndAtTheMaximum`,
   `ReplayPastTheLastSequenceNumberIsCorruption`).
5. **Recovery after `Corruption` in the WAL.** The rule: `Open` restores the
   acknowledged writes up to some moment, without gaps; only the last ones,
   cut off by the crash, may be missing. A damaged record inside a log (a
   CRC error, an unknown type, a DELETE with a value, a length beyond the
   limits): `Open` returns `Corruption` with the name of the file and
   changes no file; the decision is left to the user
   (`EngineTest.DamagedWalRecordFailsOpenAndChangesNothing`, the fuzz target
   `recovery`). A torn record is accepted: a record cut by the end of the
   file, or an end of the log of zero bytes of any length, also a log of
   zeros only (the file grew, but its blocks were not written). It can only
   be in the last log that has records: if another log after a torn one
   holds a record, that is `Corruption`
   (`ReplayLogsTest.TornTailOfTheNewestLogIsAccepted`,
   `TornLogFollowedByEmptyLogsIsAccepted`,
   `TornLogFollowedByAWriteIsCorruption`). Zeros followed by non-zero
   bytes, and a record partly replaced by zeros, are `Corruption`: such an
   end cannot be told from damage (`WalTest.ZeroFilledTailIsTornTail`,
   `LogOfZerosIsTornTail`, `ZerosFollowedByDataAreCorruption`,
   `EngineTest.TornWalTailIsRecoveredAndLaterWritesSurvive`). A newest log
   cut from outside cannot be told from a torn record; `Close` does not
   record its size in the MANIFEST.
6. **Size limits.** A key ≤ 64 KiB, a value ≤ 64 MiB − 64 KiB; the limits
   are defined once (`include/lsm/options.h`), and `Put`, the WAL writer and
   reader, the MemTable and the TableBuilder check them alike; a record
   exactly at a limit is accepted (`WalTest.RecordAtTheLimitsIsWrittenAndRead`,
   `EngineTest.SizeLimitsAreInvalidArgumentAndNotSticky`,
   `ValueOfTheMaximumSizeIsAccepted`, `MemTableTest.ValueAtLimitIsAccepted`,
   `TableTest.EntryAtTheSizeLimitsIsAccepted`). The limits are constants of
   the format, not settings: files do not record them, and a length beyond
   a limit reads as damage. `Put` and `Delete` with a longer key give
   `InvalidArgument`, and `Get` gives `NotFound`: nobody could have written
   such a key, so the answer is right
   (`EngineTest.GetOfAKeyAboveTheLimitIsNotFound`). The bounds of a `Scan`
   may be longer strings (`EngineScanTest.BoundsMayBeLongerThanTheLongestKey`).
   A MANIFEST record describes every table, with two keys each, so its
   limit is different: 4 GiB, what its length field holds
   (`ManifestSizeTest.RecordMayBeLargerThanTheLargestValue`). Offsets inside
   a block are 32-bit, so `block_size` cannot exceed 1 GiB.
7. **The block size is a target,** not a fixed size (2.1, 4.3).
8. **The signature of `Get`:**
   `Status Get(std::string_view key, std::string* value)`, `NotFound` for an
   absent or deleted key (2.1, 5).
9. **Point lookups inside the engine** return a `LookupResult` {`kFound`,
   `kDeleted`, `kNotPresent`}: "deleted, stop" and "not here, look further"
   are no longer one `NotFound`. `Status` is for errors only
   (`MemTableTest.TombstoneAnswersDeletedNotNotPresent`,
   `BuilderTest.LookupInFlushedTableFindsTombstone`,
   `TableProperty.LookupAtEverySnapshotMatchesTheVersionModel`).
10. **The cache and an entry larger than a shard.** Such an entry is not
    cached, an existing mapping of the same key is removed, and the other
    entries stay; the total usage never exceeds the capacity
    (`LRUCacheTest.OversizedEntryIsRejectedAndOthersStay`,
    `OversizedReplacementRemovesOldMapping`,
    `UsageNeverExceedsCapacityAfterAnyInsert`,
    `LRUCacheProperty.BoundedUsageAndRecentEntryPresent`). Each table has
    its own view of the cache with a private id
    (`TableProperty.TwoTablesOnOneCacheReturnTheirOwnData`).
11. **The WAL writer after a failure.** A refused record (`InvalidArgument`)
    writes nothing and is not sticky; a failed write or `fsync` is sticky
    (`WalTest.RefusedRecordIsNotSticky`, `DiskFullErrorIsSticky`,
    `FailedSyncOfSyncedWriterIsSticky`).
12. **Who freezes a MemTable:** the writer, under the write mutex (2.3).
13. **The iterator contract.** Errors are sticky; `key()`/`value()` require
    `Valid()`. The rule also covers an error that happened once and went
    away: the iterator stays invalid, keeps the first error and reads no
    more files. Every kind of iterator is checked in one place
    (`Kinds/IteratorErrorTest.ErrorThatOccursOnceStays`: table, level,
    merge, compaction, engine; also `CraftedBlockTest.ErrorsAreSticky`,
    `TableTest.IteratorErrorIsStickyAcrossSeeks`,
    `MergingIteratorTest.ChildErrorStopsTheMergeAndIsSticky`).
14. **`Scan` and snapshots.** `Scan(start, end)` returns `[start, end)`, an
    empty range if `end <= start`; `Seek` stays inside the bounds. `end` =
    `""` is the smallest key, so the range is empty, and a scan without an
    upper bound is `NewIterator()` and `Seek`
    (`EngineScanTest.EmptyEndKeyGivesAnEmptyRange`). A read (`Get`, `Scan`,
    `NewIterator`) sees the state at one moment between the call and its
    return: every write before that moment and none after it; a write that
    returned before the read started is always among them. For this the
    reader first pins the MemTables and tables, and only then takes the
    sequence number: a compaction keeps only the newest version of a key,
    so in the opposite order a reader could find in the tables only versions
    newer than its number and miss a live key
    (`EngineConcurrencyTest.KeyThatIsNeverDeletedIsAlwaysFound`,
    `EngineProperty.P02_…`, `P03_…`). An iterator holds everything it reads
    through `shared_ptr`s: MemTables, tables, caches and the comparator of
    internal keys. So it works after `Close` and after the engine is
    destroyed, and the file of a table that a compaction merged is deleted
    only after its last reader lets go of it
    (`EngineScanTest.IteratorKeepsCompactedTablesAlive`,
    `IteratorOutlivesTheEngine`,
    `IteratorThatOutlivesTheEngineDeletesObsoleteTables`). The lifetime of
    the `Env`, the user comparator, and opening again: section 5.2.
15. **A background error is sticky.** After a failed flush, compaction, WAL
    write or `Sync`, every write returns the same error, because the engine
    does not know what in the log is durable. After an error the background
    thread starts no new work, and the threads that waited wake up with the
    error (`EngineFaultTest.FlushThatAlwaysFailsIsTriedOnce`,
    `CompactionThatAlwaysFailsIsTriedOnce`,
    `EngineHeldCompactionTest.WalErrorWakesTheThreadsThatWait`). Reads go
    on, `Close` returns the error, and the next `Open` restores everything
    in the WAL (`EngineFaultTest.FailedFlushStopsWritesAndReopenRecoversThem`,
    `FailedSyncIsStickyAndReopenRecovers`). `Close` syncs the WAL and returns
    the error of that `fsync`, and it ends the waits of `FlushMemTable` and
    `CompactAll` (`EngineHeldCompactionTest.CloseEndsTheWait…`). After
    `Close` every call, also `CheckInvariants` and a second `Close`, gives
    `InvalidArgument`, even after a background error; the exception is
    `GetStats`, which has no status and returns the last state
    (`EngineTest.CloseReportsAFailedWalSync`, `CloseIsFinal`,
    `CallsAfterCloseAreInvalidArgumentAfterAnErrorToo`).
16. **A damaged table.** `Get` and scans that need a damaged block return
    `Corruption`; other reads and writes go on. A compaction that reads a
    damaged table becomes a background error
    (`EngineTest.DamagedTableFailsOnlyTheReadsThatNeedIt`,
    `CompactionTest.InputCorruptionFailsTheCompaction`).
17. **The `Env` contract and the failure model.** The contract is a table in
    `include/lsm/env.h`: what each call returns for a file, a directory, a
    new name, a path without a directory and a path through a file.
    `NotFound` means "no such name", everything else is `IOError`. Both
    implementations pass one parameterized test
    (`BothEnvs/EnvContractTest.*`; `EveryCallOnEveryKindOfPath` checks every
    cell of the table) and the property
    `EnvProperty.MemEnvBehavesLikeTheFileSystem`. A power cut is modelled by
    `PowerCutEnv`: after it, what remains of each file is its contents at
    its last `Sync`, and of each directory its entries at the last
    `SyncDir`; of unsynced data nothing, a random prefix, or a prefix
    followed by zeros. The guarantees:
    - with `sync_wal = true` every acknowledged write survives a power cut;
    - with `sync_wal = false`, after a successful `Sync()` all earlier
      writes survive, also those of earlier MemTables;
    - after a crash of the process (the OS keeps what was written) every
      acknowledged write survives;
    - new tables, the MANIFEST and CURRENT are published atomically and
      durably: a write into `NNNNNN.tmp` → `Sync` → a check by opening it
      again → `rename` → `SyncDir`;
    - a file that could not be created in full is deleted at once
      (`WriteFileAtomicallyTest.*`,
      `WriteStringToFileTest.FailedWriteLeavesNoFile`,
      `VersionSetTest.ManifestThatCannotBeWrittenIsRemoved`,
      `EngineTest.FailedLogCreationAtOpenLeavesNoFile`,
      `FailedLogCreationFailsOneWriteOnly`). Only files that the MANIFEST
      or CURRENT may already name are left: the next `Open` deletes those it
      does not need. The engine closes a file before deleting it, because
      Windows does not delete open files; `FaultInjectionEnv` demands this
      on every system.

    Checked by: `EngineCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites`
    (a power cut before each file system operation that changes something,
    during a load with flushes, compactions and switches of the WAL and the
    MANIFEST, in three variants of what happens to unsynced data; the
    recovered state is exactly the acknowledged writes, plus at most the
    write in flight at the moment of the cut),
    `EveryCrashPointKeepsTheWritesBeforeSync`,
    `EngineDurabilityTest.SyncCoversWritesOfEarlierMemTables`,
    `BuilderTest.FlushedTableSurvivesPowerCut`, `WriteFileAtomicallyTest.*`.
18. **Compaction of Level 0.** L0 holds the outputs of flushes, whose ranges
    may overlap; every level below is sorted and without overlaps (item 44
    describes those). A compaction of L0 takes every L0 file (when there are
    ≥ `level0_compaction_trigger` of them, or on `CompactAll`) and every L1
    file that overlaps the joint range of **all** L0 files
    (`PickTest.UsesTheRangeOfEveryLevel0File`,
    `TakesExactlyTheOverlappingFilesOfTheNextLevel`) and keeps the newest
    version of each key. A flush keeps tombstones. A
    compaction starts as soon as L0 has `level0_compaction_trigger` files;
    when it has `level0_stop_writes_trigger`, a write that needs a new
    MemTable waits for the compaction (`CompactionTest.*`,
    `CompactionIteratorTest.*`, `EngineTest.TombstoneIsDroppedOnlyAtTheLastLevel`,
    `WritesWaitWhileLevel0IsFull`, `CompactionStartsWhenLevel0ReachesTheTrigger`,
    `EngineHeldCompactionTest.WritesWaitWhileLevel0IsAtTheStopTrigger`: here
    a read hook of `FaultInjectionEnv` holds the compaction, so the wait is
    certain and does not depend on timing). A failure of any file system call
    during a compaction changes neither files nor the list of files
    (`CompactionTest.EveryFailedCallLeavesNoOutput`,
    `VersionSetTest.EveryFailedCallOfLogAndApplyIsRecoverable`).
19. **Options** are checked once, in `Open` (`InvalidArgument`);
    `env == nullptr` means `Env::Default()`; no module "fixes" a value. The
    bounds of each option are written next to it in `options.h`;
    `bloom_bits_per_key` is 0 to 64. A combination with which no `Open`
    could succeed is refused as well: `error_if_exists` without
    `create_if_missing` (`EngineTest.OptionsOutOfRangeAreInvalidArgument`,
    `EngineOptionBoundsTest.EveryOptionAtItsSmallestValue`,
    `EveryOptionAtItsLargestValue`,
    `BloomFilterTest.PolicyTakesBitsPerKeyWithinTheBounds`).
20. **The database directory.** A `LOCK` file: a second `Open` of the same
    directory gives `IOError`
    (`EngineTest.SecondOpenFailsWhileTheDatabaseIsLocked`). The engine owns
    only the names it writes itself: a number of at least six digits without
    extra zeros and a known extension (9.3). Other files, such as
    `notes.txt`, but also `9.log` or `5.tmp`, it does not read, count or
    delete (`FileNameTest.RejectsForeignNames`,
    `EngineFilesTest.FilesOfOtherProgramsAreIgnoredAndKept`). `Open` deletes
    the leftovers of a crash (tables that the MANIFEST does not name, and
    `NNNNNN.tmp` files), and the numbers of files found are never used again
    (`EngineTest.LeftoversOfACrashAreRemovedAtOpen`,
    `VersionSetTest.RecoveryContinuesAtTheNextFileNumber`,
    `NumbersOfAppliedFilesAreNotReused`). **A directory without `CURRENT`**
    that holds a `.log` or `.sst` file of the engine is a database that has
    lost its `CURRENT`: `Open` returns `Corruption` and changes nothing. A
    MANIFEST alone is left by a first `Open` that failed, so such a
    directory is a new database
    (`EngineFilesTest.MissingCurrentIsCorruptionForEveryOpenMode`,
    `ManifestWithoutTablesAndLogsIsANewDatabase`). If `Open` could not
    update the MANIFEST, the files it created stay, because the change may
    already be durable; the next `Open` removes them
    (`EngineTest.FailedManifestUpdateAtOpenIsRepairedByTheNextOpen`).
21. **Logs in the MANIFEST.** The MANIFEST names every live WAL: its number
    when the file is created, before the first write into it, and its final
    size when the log is closed. So `Open` notices that a log is missing,
    cut or swapped and returns `Corruption` with its name
    (`ChooseLogsTest.MissingNamedLogIsCorruptionWithItsName`,
    `ReplayLogsTest.ClosedLogOfAnotherSizeIsCorruption`,
    `EngineFilesTest.MissingFileIsCorruption`, `SwappedFilesAreCorruption`).
    A log that the MANIFEST does not name was created just before a crash,
    and it is empty; if it holds a record, the MANIFEST has lost its end,
    and that is `Corruption` too (`ReplayLogsTest.UnnamedLogMustBeEmpty`;
    `EngineFilesTest.FileCutAtAnyLength` cuts every file of a database at
    every length). A MANIFEST of an older version names no logs; then every
    log from `log_number` on is replayed
    (`ChooseLogsTest.ManifestsOfOlderVersionsNameNoLogs`,
    `EngineTest.ManifestThatNamesNoLogsIsAccepted`).
22. **Open files.** At most `max_open_files` tables (256 by default) are
    open at once, plus a few other files: at most five, and one for the flush
    and for each compaction that writes a table. The `FileCache` closes the
    file read least recently and opens it again when needed; the limit is
    strict: if all open files are being read, the next reader waits. The
    index and filter of every live table stay in memory (`FileCacheTest.*`,
    `EngineTest.MaxOpenFilesLimitsTheOpenTables`,
    `EngineStdEnvTest.ManyTablesUnderALowLimitOfOpenFiles`: the real limit
    of the process on Linux). How many files the system allows the process
    is reported by `Env::MaxOpenFiles` (on Linux the soft limit
    `RLIMIT_NOFILE`), and tables take at most half: the rest is left to the
    program, so even with the default options a database opens under a low
    `ulimit -n` (`EngineTest.TablesTakeAtMostHalfOfTheFilesTheSystemAllows`,
    `EngineStdEnvTest.DefaultOptionsFitTheLimitOfOpenFiles`,
    `StdEnvTest.MaxOpenFilesIsTheLimitOfTheProcess`).
23. **The cost of a scan.** In the merge, L1 is one iterator that finds a
    table by binary search and opens the next one only when needed, and L0
    tables outside the range of a `Scan` are skipped. So a scan of one key
    reads blocks of one L1 table, however many there are
    (`EngineReadCostTest.*`, `LevelIteratorTest.*`).
24. **A comparator for which different bytes are equal.** The Bloom filter
    hashes the bytes of a key, so for a case-insensitive order it would
    wrongly reject another spelling. A comparator tells through
    `EqualKeysHaveEqualBytes()` whether equal keys always have equal bytes;
    the default is no, and then filters are neither built nor used: that
    costs a needless block read, but never gives a wrong answer
    (`EngineTest.EqualKeysWithDifferentBytesAreOneKey`,
    `EngineModelTest.MatchesStdMapWhenEqualKeysDifferInBytes`).
25. **An internal key is checked in every build.** A lookup that gets a user
    key instead of an internal one is a bug in the engine.
    `InternalKeyComparator::Compare` and `ExtractUserKey` check the length of
    the key in Release builds too and stop the process with a message,
    instead of returning a false "not found"
    (`InternalKeyDeathTest.KeyWithoutATagStopsTheProcess`,
    `SearchKeyDeathTest.UserKeyAsTheTargetStopsTheProcess`). It is one
    comparison of numbers per call. There is no separate type for internal
    keys: blocks, tables and iterators work with both kinds of keys, and
    almost every interface would have been needed twice.
26. **The size of a MemTable** is the bytes its records take, not the
    memory allocated: the arena allocates blocks of 4 KiB, and an empty
    MemTable must not count as full when `write_buffer_size` is smaller than
    a block (`ArenaTest.*`, `MemTableTest.SmallestWriteBufferHoldsSeveralEntries`,
    `FlushIsDueExactlyAtTheWriteBufferSize`).
27. **What the engine does not detect.** If someone changes the contents of
    a table and recomputes the CRC, the engine notices a broken block
    structure, but not a wrong order of keys or changed filter bits:
    comparing neighbouring keys would cost every read. Random damage is
    found by the CRC, and every table the engine writes itself is checked by
    `VerifyTableFile` before it is published: the order of the keys, their
    count, the bounds and the filter (`VerifyTableFileTest.*`).
28. **Write batches (`WriteBatch`, extension).** A batch is one WAL record
    (BATCH, 4.1): the checksum covers all of it, so a batch cut by a crash
    is lost whole, and a batch with intact checksums but a wrong structure
    is `Corruption`. The writes of a batch get consecutive sequence numbers
    and go into one MemTable; the engine publishes the number of the last
    one only after all of them, so `Get`, `Scan` and iterators see a batch
    whole or not at all. Recovery cuts tables only between WAL records.
    `WriteBatch::Put`/`Delete` refuse to go beyond the limits of a key, a
    value and `kMaxBatchSize` (256 MiB) with `InvalidArgument` and change
    nothing; with `sync_wal` a batch is one `fsync`; an empty batch writes
    nothing (`EngineTest.TornBatchIsRecoveredWholeOrNotAtAll`,
    `BatchCutByAFullDiskIsLostWhole`, `SyncedBatchIsSyncedOnce`,
    `EngineConcurrencyTest.BatchIsSeenWholeOrNotAtAll`,
    `ReplayLogsTest.BatchIsNotSplitAcrossTables`,
    `WalBatchTest.MalformedBatchIsRejectedWithItsReason`,
    `WriteBatchTest.PutUpToExactlyTheBatchSizeLimitIsAccepted`; the loads of
    `EngineCrashTest`, `EngineFaultTest`, `lsm_crashtest` and the fuzzers
    `wal_reader` and `recovery` contain batches).
29. **Tables in an object store (`Options::object_store`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), section 5).** Each table becomes the
    object `<object_prefix>sst/NNNNNN.sst`; the WAL, the MANIFEST, `CURRENT`
    and `LOCK` stay in the directory. The engine sees all files through one
    `Env`, and with an object store that is the `Env` of tables
    (`src/db/table_store.h`): it turns calls on table files into requests to
    the store and passes the rest to the `Env` of the options. So flushes,
    compactions and recovery did not change: a table is written into a
    `.tmp`, synced and checked locally, and the rename to `.sst` uploads it
    in `kIfAbsent` mode and deletes the local copy. Opening a table file
    makes no request; `GetFileSize` is `GetSize`; reads are range requests
    through the block cache. `Open` lists the prefix: the numbers found count
    as used, and tables that the MANIFEST does not name are deleted, like
    such files in the directory. So that two databases on one prefix do not
    delete each other's tables, a new database gets a random 128-bit id; the
    MANIFEST records it (tag 9, 9.3), and so does `<object_prefix>IDENTITY`
    in the store. `Open` checks `IDENTITY` before it opens any table: a
    foreign id is `InvalidArgument`, a missing `IDENTITY` of a database with
    tables is `Corruption`; a database without tables (among them one whose
    first `Open` did not finish `IDENTITY` or lost its answer) writes it. A
    database cannot be moved between a disk and a store: options that do
    not match are `InvalidArgument`. Iterators of tables in a store read
    ahead (`BufferedFile`: 16 KiB, twice as much for each read that
    continues the one before, up to 1 MiB), and the filter and index of a
    table are read with one request, for local tables too
    (`TableStoreEnvTest.*`, `ClaimTest.*`, `BufferedFileTest.*`,
    `EngineObjectTest.TwoDatabasesCannotShareAPrefix`, `ObjectRequestTest.*`,
    `Answers/ObjectFaultTest.*`,
    `ObjectCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites`; the engine
    properties in half of their runs, `lsm_crashtest --objects`).
30. **A database without a directory (an empty path with
    `Options::object_store`, extension; [OBJECT_STORE.md](OBJECT_STORE.md),
    section 6).** The whole database is objects under the prefix:
    `IDENTITY`, `sst/NNNNNN.sst`, `manifest/<20 digits>` and
    `wal/<20 digits>`; there are no local files. A manifest object is a log
    in the format of 4.1 with one PUT whose value is a full snapshot of the
    state (`VersionEdit`) with two new fields (tags 10 and 11, 9.3); objects
    are written once, in `kIfAbsent` mode. A WAL object is a 52-byte header
    (`LSMW`, format version 1, the epoch, the writer id, a CRC32) and the
    log of the records of one group. A write adds its WAL record to the open
    group in memory; a separate thread uploads the groups one at a time, in
    order: no more often than every `wal_upload_interval_ms` (100 ms by
    default), and at once when `Sync`, `Close` or a write with `sync_wal`
    waits for the group. Without `sync_wal` a write returns and is visible at
    once, and a crash of the process loses the groups not uploaded; with
    `sync_wal` a write returns and becomes visible only after its group is
    uploaded, and concurrent writes share one upload. A switch of the
    MemTable seals the group: it gets its number and waits in the queue,
    and the writes of the new MemTable go into a new group, so a flush
    records in the manifest the start of the WAL: the first number of the
    next MemTable. With `sync_wal` a flush waits until every write of its
    MemTable is uploaded: a compaction keeps only the newest record of a
    key, so a table may only hold writes that readers can see (the engine
    properties found this defect). `Open` takes the database over: it reads
    the newest manifest n, writes n+1 with the next epoch and a new id, and
    starts again if it loses the race (up to 100 times in all); after the
    write it lists `manifest/` after n+1: a newer manifest means that
    another writer has taken the database over meanwhile and has already
    deleted its claim n+1, so this claim is garbage, and `Open` starts again
    too. It replays the WAL objects from the start of the WAL (numbers
    without gaps; an object of a later epoch is `Fenced`, of its own or an
    earlier one `Corruption`) and writes a *fence*, an empty WAL object, at
    the next number; if the number is taken, it replays that object too and
    tries the next one. At the end, after manifest n+2, `Open` lists
    `manifest/` once more: a newer manifest is `Fenced`. The writer before
    learns of the takeover at its next upload of the WAL (the number of the
    fence is taken, and fences are never deleted) or of a manifest (the
    number is taken; and if the new writer has already deleted it, then
    after each flush and compaction the writer lists `manifest/` after its
    own, and a newer manifest means `Fenced`). The new status code
    `Status::Fenced` (7) is sticky. The writer before deletes nothing that
    the new one uses: a compaction deletes its inputs only after a listing
    without a newer manifest; each epoch numbers its tables from
    (epoch − 1) · 2³²; `Open` deletes tables that the state does not name
    only if there is no newer manifest. Deleted are: manifests, once the
    same writer has written a newer one; WAL objects with writes, once the
    start of the WAL has passed them; fences never (`DisklessTest.*`,
    `DisklessRaceTest.*` (races of `Open` with another writer at every
    request that matters), `Answers/DisklessFaultTest.*`,
    `DisklessCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites`,
    `ObjectLogTest.*`, `CreateObjectTest.*`,
    `VersionEditTest.KnownAnswerForTheWriterAndTheWalStart`; the engine
    properties in a third of their runs, `lsm_crashtest --diskless`).
31. **A store in S3 (`NewS3ObjectStore`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), section 7).** The objects are in a
    bucket of Amazon S3 or an S3-compatible service. The core has no
    dependencies: SHA-256 and HMAC, AWS Signature Version 4 (with the hash of
    the body; every header of the request is signed) and a small XML parser
    for the answers (depth up to 32, no DOCTYPE). HTTP goes through the
    `HttpClient` interface (`include/lsm/http.h`). A client on libcurl is
    built if CMake finds libcurl (`LSM_WITH_CURL`: `AUTO`, `ON`, `OFF`);
    without it the library builds, and `NewCurlHttpClient` returns
    `NotSupported`. An object up to `part_size` (16 MiB) is one PUT, a
    larger one a multipart upload: a part is uploaded once more bytes follow
    it, so an object of exactly `part_size` stays one PUT; a failed or
    abandoned upload is aborted. `kIfAbsent` is the header
    `If-None-Match: *` on a PUT or on the completion of a multipart upload;
    412 is `AlreadyExists`. `GetRange` is a GET with `Range` (0 bytes is a
    HEAD, 416 an empty result), `List` is ListObjectsV2 with
    `encoding-type=url`, 1,000 keys a page. A 404 on a read is `NotFound`
    (except `NoSuchBucket`), 501 is `NotSupported`, the rest `IOError` with
    the method, the key, the status, and the code and message of S3. The
    store does not trust the answers of the service: a range longer than
    asked for, a listing out of order or one that does not advance, a missing
    `Content-Length`, `UploadId` or `ETag` are `IOError`. A request is
    repeated up to `max_attempts` (10) times when there is no answer, on
    408, 429, 5xx and on the codes S3 asks to retry; the pause before the
    k-th retry is random in [0, min(5 s, 50 ms · 2^k)], and
    `RequestTimeTooSkewed` corrects the clock by the `Date` of the answer. A
    retry of a conditional write whose answer was lost gets 412 for its own
    object. So on `AlreadyExists` the engine reads the object and compares
    the bytes; for tables this was added in this phase
    (`TableStoreEnv::Upload`): without it a flush failed, and the defect was
    found by a test that loses the answer to each request of a load in turn.
    Some S3-compatible services ignore `If-None-Match: *`, and then two
    writers of a database without a directory do not fence each other;
    `CheckConditionalWrites(store, key)` writes one object twice and returns
    `NotSupported` if the second write succeeds (`Sha256Test.*`,
    `HmacSha256Test.*` (RFC 4231), `SignatureV4Test.*` (the examples of the
    S3 documentation), `UriEncodeTest.*`, `XmlTest.*`, `S3XmlTest.*`,
    `S3StoreTest.*`, `CheckConditionalWritesTest.*`, `CurlS3Test.*`,
    `CurlHttpClientTest.*`; the contract tests of stores and `EngineS3Test.*`
    on three kinds of S3 store: a fake service in the process
    (`tests/fake_s3.h` checks the signature of every request), the same one
    over TCP with libcurl, and a real service named by the variables
    `LSM_TEST_S3_*`; `Faults/EngineS3FaultTest.*`; the fuzz target
    `s3_xml`).
32. **Delayed garbage collection (`Options::object_gc_delay_ms`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 8.1).** Other processes may read a
    database without a directory (replicas, item 33), so the writer deletes
    an object only `object_gc_delay_ms` after it became garbage (60,000 by
    default, up to a week; 0: as soon as nothing in the process reads it).
    Garbage is a table that a compaction replaced and that no checkpoint
    names; a manifest, once the same writer has written a newer one; WAL
    objects with writes that the start of the WAL has passed; fences never.
    Every manifest holds the list of garbage (tag 12, 9.3): the kind, a range
    of numbers and the moment the objects became garbage, in milliseconds of
    the writer's clock; the next writer goes on with the list, so it deletes
    what the one before could not, at the time that one recorded. A
    separate thread deletes, outside the mutex, and sleeps until the next
    entry is due, at most a minute; `Close` deletes what is due as well. The
    garbage that a manifest adds waits until the writer has listed
    `manifest/` after it and found no newer one (item 30): until then
    another writer may have taken the database over and be using these
    objects. A table that this process still reads (an iterator, for
    instance) stays until the read ends; the thread looks again every
    100 ms. A WAL object whose upload is in flight is not deleted, because
    the upload would create it again. A failed delete is tried again a
    second later; an entry that names an object of the state (the engine
    never writes one) is dropped without a delete. The clocks of writers
    that follow one another must agree to well within the delay. Garbage
    "from the future" (the clock was set back, or the writer before had a
    clock that was ahead) counts from the moment the writer sees it, so it
    waits no longer than the delay; at first it waited until the clock
    caught up, even with a delay of 0 (`DisklessTest.*Garbage*`, among them
    `GarbageFromTheFutureWaitsNoLongerThanTheDelay`,
    `…TableThatAReadUsesIsKeptUntilTheReadEnds`,
    `…FailedDeletionIsTriedAgain`, `VersionEditTest.*Garbage*`; the engine
    properties delete at once or after 1 or 20 ms, `lsm_crashtest` after a
    second).
33. **Read-only replicas (`Options::read_only`, `replica_refresh_ms`,
    `Refresh()`, extension; [OBJECT_STORE.md](OBJECT_STORE.md), 8.2).** A
    replica takes nothing over and writes nothing, so any number of them can
    run beside the writer. `Open` reads the newest manifest, opens its
    tables and builds a MemTable from the WAL objects from the start of the
    WAL. Every `replica_refresh_ms` (1,000 by default, up to an hour; 0:
    only on `Refresh`; item 42 made the interval variable) the replica lists `manifest/` after its own: if there
    is a newer one, it moves to the newest, opens the new tables, keeps the
    shared ones open and builds the MemTable again from the WAL objects it
    has already read; then it reads the WAL objects after the last one read.
    The WAL has no sequence numbers: a write gets the next number after the
    last write of its manifest, as with the writer. A replica publishes a
    new last number only together with the state that contains it, so a read
    never combines a new table with an old number for which a compaction may
    have left no version of a key. A replica sees the writes the writer has
    uploaded, with `sync_wal` every write that returned; a read that started
    after `Refresh` returned sees everything uploaded before it started;
    iterators keep their state. A replica that has fallen behind finds a WAL
    object or a table deleted; then a newer manifest exists, and it moves to
    it. So the writer's `object_gc_delay_ms` must exceed the refresh interval
    and the longest read of a replica. After a takeover a replica follows
    the new writer; writes, `FlushMemTable` and `CompactAll` return
    `NotSupported`. A WAL object deleted between a listing and a read was at
    first returned by the replica as `NotFound` instead of a move to the
    newer manifest; the defect was found by a test that deletes the object at
    exactly that moment (`ReplicaTest.*`, among them
    `WalObjectDeletedBeforeItIsReadMeansANewerManifest` and
    `EveryFailedRequestOfACatchUpIsHarmless`).
34. **Checkpoints (`CreateCheckpoint`, `DeleteCheckpoint`,
    `ListCheckpoints`, `Options::checkpoint`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 8.3).** A checkpoint is a state that
    stays: the object `<prefix>checkpoint/<name>`, a manifest object whose
    tables hold the whole state, without a WAL and without garbage.
    `CreateCheckpoint` first flushes the MemTable, so the tables hold every
    write that returned before the call; a name is 1 to 128 letters, digits,
    `.`, `_` and `-`, the first a letter or a digit; a name that is taken is
    `AlreadyExists`. The writer keeps the tables of every checkpoint it knows
    of, even when a compaction has made them garbage; after a checkpoint is
    deleted, their delay starts again, from the deletion, because a replica
    of the checkpoint may still read them. The writer learns of checkpoints
    by listing `checkpoint/`: at `Open`, when it deletes one itself, and,
    while it knows of any, every `object_gc_delay_ms` (from a second to a
    minute); so it also learns of a checkpoint deleted through a replica or
    by a clone (item 35). A damaged checkpoint stops `Open` with
    `Corruption` and its name; a replica can delete it. A writer that was
    taken over may write a checkpoint after the new writer has listed them,
    and then nobody keeps its tables; so after the write the writer checks
    that no newer manifest exists, and otherwise deletes the checkpoint and
    returns `Fenced`. A manifest of its own that a background thread wrote
    during this check does not count: the check is repeated after it. At
    first the check took it for another writer's, and a healthy writer was
    left `Fenced` (`CheckpointTest.FlushDuringTheCheckForANewerWriterDoesNotFence`,
    `TakeoverAfterAFlushDuringTheCheckIsFoundOut`). A write whose answer was
    lost is read back; after a failed attempt the writer keeps the tables
    until an attempt succeeds, until `DeleteCheckpoint` deletes that name,
    or until the database is opened again: the write may still arrive, so a
    listing without the checkpoint changes nothing. At first such a listing
    let the tables go a second later; CI under Valgrind showed it
    (`CheckpointTest.FailedAttemptOutlivesTheListingsUntilItIsDeleted`). A
    replica of a checkpoint reads a state that does not change: it has
    nothing to catch up with and starts no thread (`CheckpointTest.*`).
35. **Clones (`StorageEngine::CloneCheckpoint`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 8.4).** A clone is a new database in
    the same store that starts from the state of a checkpoint of another
    database, the source. A clone copies no tables: it reads the tables of
    the source where they are and writes its own under its prefix. Its
    manifest gives each table of the checkpoint its own number from 2 on and
    records for it its *origin* and its number there (tags 13 and 14, 9.3);
    the clone's own tables get the numbers after them. A clone of a clone
    has tables of several origins: the source and the databases that the
    source's tables came from. In each origin an *anchor* keeps the clone's
    tables, the checkpoint `clone-<id of the clone>`: in the source a copy
    of the checkpoint, in an origin of the source a copy of the source's
    anchor there. The writer of an origin learns of deletions only by
    listing (item 34), so the clone then checks that each original is still
    there and unchanged; otherwise it deletes its copies and returns
    `InvalidArgument`. Last, the first manifest of the clone, written in
    `kIfAbsent` mode, creates the clone, and fails if a database already
    exists under the prefix. A database created under the prefix meanwhile
    may already have deleted its first manifest, though, so the clone then
    reads the newest manifest after its own, if there is one: a manifest of
    the clone (a writer has opened it already) is fine, a manifest of
    another database fails the clone, which deletes its manifest and
    anchors; this defect was found by a test that opens another database
    under the prefix in the middle of a clone. A table of an origin that has
    become garbage the clone only forgets; once neither its state nor its
    checkpoints use tables of an origin, it deletes its anchor there, and
    the writer of the origin deletes those tables after its own delay.
    Checkpoints, replicas and clones of a clone work as for any database
    (`CloneTest.*` (among them `DatabaseThatTakesThePrefixFirstFailsTheClone`
    and `CloneOpenedRightAfterItsManifestSucceeds`),
    `VersionEditTest.KnownAnswerForOriginsAndExternalTables`,
    `OriginOrExternalTableOutOfRangeIsCorruption`).
36. **Compactions that count requests (extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 8.5).** In a store, rewriting a
    table costs reading and writing all of it. So there a compaction moves
    a Level-0 table into Level 1 as it is, without a single request, if it
    overlaps no other Level-0 table, no Level-1 table and not the range that
    the merge of the other inputs covers. The manifest records a move as the
    deletion and addition of the same table, and it does not become garbage.
    `EngineStats::compaction_tables_moved` counts the moves, and
    `lsm_cli stats` prints them (`PickTest.TablesThatOverlapNothingMove`,
    `…TablesThatOverlapOrLieInTheMergeAreMerged`,
    `DisklessTest.CompactionMovesTablesThatOverlapNothing`).
37. **A disk cache (`NewCachedObjectStore`,
    `include/lsm/cached_object_store.h`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 8.6).** A wrapper of any store that
    keeps chunks of objects (`chunk_size`, 1 MiB by default) as files on a
    local disk: the bytes of a chunk and their CRC-32. A read is widened to
    whole chunks; chunks on the disk are read there, each run of missing ones
    is one range request, and its chunks are kept. A chunk that was not
    read whole is asked for again. Once a read has reached the end of an
    object, the cache knows its size and answers `GetSize` itself. Writes go
    to the store; a successful write keeps the new object (`cache_writes`),
    so a compaction reads from the disk what a flush wrote. At most
    `capacity` bytes of chunks; the least recently used go first, and a file
    still being read goes when the read ends. A write or a delete through the
    cache drops the chunks of its key; a read that ran during a write or
    delete of its key may hold bytes of two versions, so its result is
    dropped and the range is read from the store with one request. So the
    cache keeps the contract of a store, and the contract tests pass on it
    too. Only keys that nobody else changes may be cached: by default these
    are tables, because a table is written once under a number that is
    never used again. The cache starts empty: when it opens, it deletes the
    chunks left in its directory, and when it is destroyed, its own, because
    a cache kept between restarts could not know whether another process
    had replaced a key meanwhile; one directory serves one cache (a lock
    file). A disk that fails or fills up only reduces what the cache keeps
    (`DiskCacheStats::disk_errors`). The crash test of a database without a
    directory (item 30) counted a write as acknowledged if it returned
    before the end of the copy of the objects, not before the crash; a write
    that returned during the copy counted although its WAL object was not in
    the copy, and under load the test failed although the engine was right;
    now the crash is marked before the copy (`DiskCacheTest.*`,
    `DiskCacheRaceTest.*`, `DiskCacheFileTest.*`, the contract tests on the
    `cached` store).
38. **The library as a dependency of another project (extension).** The
    target to link with is `objectlsm::lsm`, an alias in a build tree and an
    imported target after `find_package(objectlsm)`. The defaults of
    `LSM_BUILD_TESTS`, `LSM_BUILD_FUZZERS`, `LSM_BUILD_BENCHMARKS`,
    `LSM_BUILD_TOOLS` and `LSM_INSTALL` are `PROJECT_IS_TOP_LEVEL` (hence
    CMake 3.21): a project that takes the sources in gets the library only.
    The default build type is set only at the top level too, because
    `CMAKE_BUILD_TYPE` in the cache is one for the whole build. The
    installed package holds the static library, the headers, LICENSE and
    NOTICE; it looks for libcurl only if the library was built with it. The
    warning flags of the project are not part of it. Its version is
    compatible within one minor version, because before 1.0 a minor version
    may change the API. The names `lsm` (target, namespace, headers) and
    `LSM_*` stay. `scripts/consumer_test.cmake` builds and runs
    `examples/consumer` through `FetchContent` and through `find_package`,
    and checks that no test, tool or build type came along; CI runs it on
    Linux with libcurl and on Windows without. The first run found that
    `lsm/db.h` used `std::vector` without including `<vector>`.
39. **A table in an object store is opened with one request (extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 5.3).** Opening a table took three
    requests one after another (its size, the footer, the filter and index),
    and the tables were opened one by one, so a database of 10 GB took
    minutes to open. Now one range read gets the end of the table:
    `TableTailSize` estimates from the manifest how long the filter, index
    and footer are (64 KiB to 4 MiB), and `Table::Open` reads the rest with
    a second request if they are longer. The size is not asked for: the read
    asks for one byte more than the manifest promises, so a longer, shorter
    or missing table is still `Corruption` at `Open`. Tables are opened by
    up to 16 threads (`VersionSet::AddTables`) at `Open`, when a replica
    catches up and after a compaction; the error is that of the first table
    in the order of the manifest, so it does not depend on the threads. A
    table that a flush, a compaction or a replay has just written is not
    read back: `VerifyTableFile` hands on the index and filter that it read
    from the local copy (`TableIndex`, `Table::FromIndex`). What this gives
    up: damage done during an upload that the store called successful is
    found at the first read of the block, or at the next `Open`, not right
    after the upload. Tables in a directory are opened as before, one by one
    and after a look at their size: there a read costs little
    (`TableTailTest.*`, `BufferedFileTest.ExtendBackReadsOnlyWhatIsMissing`,
    `VersionTest.TableTailCoversTheFilterAndTheIndex`,
    `ObjectRequestTest.OpenReadsEachTableOnceAndClaimsThePrefixOnce`,
    `…LargeIndexIsReadWithTheRestOfTheEnd`, `…NewTablesAreNotReadBack`,
    `…TablesAreOpenedInParallel`, `…ErrorOfAParallelOpenIsTheFirstTables`,
    `…DamagedOrResizedTableIsCorruptionAtOpen`,
    `ReplicaTest.ReadsEachNewTableOnce`).
40. **Larger tables and blocks by default in an object store (extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 5.3).** `Options::target_file_size`
    and `Options::block_size` are `std::optional`: not set, they mean 2 MiB
    and 4 KiB for tables in a directory, as before, and 64 MiB and 16 KiB in
    an object store, where every table is an object and every read a
    request. An optional tells "not set" from "set to the default", which
    comparing with the default value could not, and keeps 0 an error. The
    bounds are checked by `Open` as before; `BlockSize` and `TargetFileSize`
    (`src/sstable/table_options.h`) are the only places that know the
    defaults. A database made with the old defaults opens as it is: a table
    keeps its blocks, and new tables get the new sizes. A diskless database
    holds a table in memory until it is uploaded, so a compaction there now
    needs 64 MiB; an application short of memory sets the option
    (`EngineObjectTest.UnsetSizesDependOnWhereTheTablesAre`,
    `…CompactionMakesLargeTablesByDefault`).
41. **Fewer and faster requests to S3 (extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 7.2 and 8.1).** Three changes.
    *Deletions*: `ObjectStore::DeleteMany` deletes many objects and names
    those that failed. It is virtual but not pure, and calls `Delete` for each
    key by default, so a store that an application wrote still compiles and
    works; the S3 store sends `DeleteObjects`, 1,000 keys a request, with the
    `Content-MD5` that S3 demands (hence `src/util/md5.cc`). Objects that S3
    asks to try again are asked for again, without the others; a service
    without the request gets a `DELETE` for each key. The garbage collector
    deletes all that is due in one call, and an entry stays in the garbage
    list only if one of its own objects failed. *Bodies*:
    `S3Options::sign_payload` = false sends `UNSIGNED-PAYLOAD` instead of
    hashing each body; only for an `https` endpoint, else `InvalidArgument`,
    since nothing else would protect the body. It is on by default, because
    it also finds what TLS cannot: damage before the encryption. *Parts*: a
    writer uploads up to `S3Options::upload_parallelism` (4) parts of an
    object at a time, on threads of its own, and keeps them in memory; so an
    `Append` may return OK although its part fails later, and the error comes
    from a later `Append` or from `Close`, as the contract allows. A failed
    part cancels the retries of the others, and the upload is aborted only
    after the last request for a part has ended, because S3 may keep a part
    that arrives later (`ObjectStoreContractTest.DeleteMany…`,
    `FaultObjectStoreTest.DeleteMany…`,
    `DiskCacheTest.DeleteManyIsOneRequestAndDropsTheChunks`,
    `DisklessTest.GarbageIsDeletedTogether`, `S3StoreTest.DeleteMany…`,
    `…ServiceWithoutDeleteObjectsDeletesOneByOne`,
    `…BodiesAreSignedUnlessToldOtherwise`,
    `…OnlyASignedBodyIsCheckedByTheService`,
    `…PartsAreUploadedInParallel`, `…NoMorePartsAtATimeThanAsked`,
    `…FailedPartCancelsTheRetriesOfTheOthers`,
    `…UploadIsAbortedOnlyOnceNoPartIsUnderWay`, `Md5Test.*`,
    `Base64EncodeTest.*`, `S3XmlTest.*`).
42. **Cheaper polling by replicas (`Options::replica_min_refresh_ms`,
    extension; [OBJECT_STORE.md](OBJECT_STORE.md), 8.2).** A catch-up in the
    background made two listings, `manifest/` and `wal/`, also when nothing
    was new. Now it lists `manifest/` and asks for the next WAL object by its
    key: ids have no gaps, so NotFound means that there is none yet. After
    16 objects it lists the rest, since a catch-up holds the mutex and must
    end even if the writer uploads as fast as the replica reads. The other
    choice, to list `wal/` and ask for the next manifest by key, was refused:
    a late replica may find that manifest deleted, and would then take its
    old state for the newest one. A GET cannot tell a lost WAL object from
    one that is not written, so `Open` and `Refresh` list `wal/` as before
    and report `Corruption`; the background thread ignored that error
    already. The interval starts at `replica_min_refresh_ms`, doubles with
    each catch-up that finds nothing or fails, and starts over after a
    change. `replica_refresh_ms` is its upper bound, because the writer's
    `object_gc_delay_ms` must exceed the interval. Both are 1,000 by default,
    so nothing gets staler unless the application asks for it
    (`ReplicaTest.CatchUpInTheBackgroundListsOnlyManifests`,
    `…ManyNewWalObjectsAreListedInTheBackground`,
    `…IntervalGrowsWhileNothingChanges`,
    `…IntervalStaysWithinReplicaRefreshMs`,
    `…LostWalObjectIsCorruptionAndTheStateStays`).
43. **Compressed blocks (`Options::compression`, extension; 4.3, 9.3).** The
    data blocks of new tables are compressed with LZ4 or zstd; a block that
    does not get an eighth smaller is stored as it is. *Codecs* are optional
    dependencies, as libcurl is (`LSM_WITH_LZ4`, `LSM_WITH_ZSTD`: `AUTO`,
    `ON`, `OFF`). The other choice, a `Compressor` interface that the
    application implements, was refused: a table would then be readable only
    by a program with the same implementation, and `lsm_cli` or another
    application could not even name what it lacks. *Format*: a table written
    with compression has version 3; one without keeps version 2, so a
    database that does not use compression can still go back to an earlier
    version of the library, and an earlier version refuses version 3 with
    `NotSupported`. The footer names the codecs of the table, so a build that
    lacks one refuses the table when it opens it (`NotSupported`), not at
    some later read. The option may change at every `Open`: reading needs no
    option, and a compaction rewrites tables with the current one (a table
    that a compaction only moves keeps its codec). The filter does not
    shrink, and the index is read once and small, so neither is compressed.
    *Sizes*: `block_size` and the block cache count uncompressed bytes,
    `target_file_size` stored ones. *Safety*: the checksum covers the stored
    bytes and is checked first; the decoder never allocates more than the
    codec could have packed into the bytes that are there, whatever size
    the block claims. It is off by default, because the gain depends on the
    data and the codecs may be missing (`CompressionTest.*`,
    `Codecs/CodecTest.*`, `CompressedTableTest.*`,
    `Codecs/CompressedTableCodecTest.*`, among them `HandMadeTableIsRead`
    and `LayoutKnownAnswer`; `CompressedEngineTest.*`; the table and engine
    properties and the fuzz targets `block` and `table` use every codec of
    the build, and `lsm_crashtest` uses zstd with an object store).
44. **Seven levels and parallel compactions (`Options::level1_size`,
    `level_size_multiplier`, `max_background_compactions`, extension;
    [OBJECT_STORE.md](OBJECT_STORE.md), 9).** With two levels every
    compaction of random keys rewrote the whole database, so the cost of a
    write grew with its size. Now a level that exceeds its limit is
    compacted one table at a time into the next one, which is
    `level_size_multiplier` times as large. *Choice*: the level with the
    highest score, and in it the table whose overlap is the smallest in
    proportion to its size. A cursor that goes round the keys, as LevelDB
    has, was refused: it would have to be in the manifest, and rewrites more
    (`PickTest.TakesTheTableWithTheSmallestOverlapRatio`,
    `TheLevelWithTheHighestScoreGoesFirst`). *Moves*: a table that overlaps
    nothing goes down without a rewrite
    (`PickTest.MovesOnlyAsManyTablesAsItTakes`). *Tombstones*: one is
    dropped only if no table in the levels below the output covers its key
    (`PickTest.TombstoneStaysUntilNothingOlderIsBelow`,
    `KeyMayBeBelowLooksAtEveryDeeperLevel`,
    `CompactionIteratorTest.TombstoneOverAnOlderVersionBelowIsKept`,
    `EngineLevelsTest.TombstoneHidesAnOlderVersionInADeeperLevel`). A moved
    table keeps its tombstones, so `CompactAll` leaves one version of each
    key (`EngineLevelsTest.CompactAllMergesEveryLevel`), but may leave a
    tombstone that hides nothing. *Threads*: a flush no longer waits for a
    compaction (`EngineHeldCompactionTest.FlushDoesNotWaitForACompaction`),
    and compactions that share no table and no range of their output level
    run at once (`PickTest.OverlappingOutputRangesDoNotRunTogether`,
    `NoMoveIntoTheRangeOfARunningCompaction`,
    `Level0ThatWaitsHoldsLevel1Back`, `EngineParallelCompactionTest.*`).
    After an error of one thread the others change nothing any more
    (`…AnErrorStopsEveryThread`). *Garbage*: the check for a newer writer
    releases the mutex, and now other threads write manifests meanwhile; it
    vouches only for the manifests that existed when it began
    (`DisklessTest.GarbageOfAManifestWrittenDuringACheckWaits`). *Reading
    ahead*: in an object store each input of a compaction fetches its next
    window in a thread while the merge uses the last one
    (`PrefetchingFileTest.*`,
    `EngineLevelsTest.CompactionReadsAheadInAnObjectStore`).
    *Compatibility*: the format of the manifest is the same. A database of
    two levels opens as it is
    (`EngineLevelsTest.OpensADatabaseWrittenWithTwoLevels` has one that the
    version before wrote); an earlier version reports a table in Level 2 or
    deeper as `Corruption`, so replicas are upgraded before the writer
    (`EngineLevelsTest.DataGoesDownTheLevelsAndStaysCorrect`,
    `…WriteAmplificationGrowsByLevelsNotWithTheSize`,
    `…DisklessDatabaseGoesDownTheLevels`; the properties of the engine and
    the crash tests run with small levels and several threads).

### 9.3. Binary formats

The formats of the WAL (4.1) and of SSTables (4.3) are above; here are the
details they lack.

- **Internal key.** MemTables and SSTables store
  `user_key | fixed64(seq << 8 | type)`, where `type` is the WAL type byte
  (`0x01` PUT, `0x02` DELETE). Order: the user key ascending, then the
  sequence number descending, the newest version first. Sequence numbers run
  from 1 to 2⁵⁶ − 1. The Bloom filter is built on user keys.
- **Data block.** An entry:
  `varint32 shared | varint32 non_shared | varint32 value_len | key_delta | value`;
  the restart interval is 16 by default (`Options::block_restart_interval`);
  a block ends with an array of `fixed32` restart offsets and their count.
  The reader checks that the first offset is 0, that the offsets strictly
  increase, and that each points at the start of an entry with
  `shared == 0`.
- **Compressed block** (version 3, 4.3): `fixed32` size of the contents,
  then the output of the codec: a block in the LZ4 block format, or one zstd
  frame. The size must be exactly what the codec gives back, else
  `Corruption`. The `BlockHandle` has the stored size, without the trailer.
- **Index block.** The key of an entry is the largest key of a data block;
  the value is `varint64 offset | varint64 size`. The restart interval of
  the index is 1.
- **Bloom filter.** A bit array (at least 64 bits) + 1 byte *k*;
  *k* = round(bits_per_key · ln 2), within [1, 30]. An unknown *k* means
  "maybe present". There is a filter only when keys that the comparator
  finds equal have equal bytes (9.2, item 24).
- **MANIFEST and CURRENT.** The MANIFEST has the format of a WAL (4.1) with
  a larger value limit, 2³² − 1 bytes, and without BATCH records; each record
  is a PUT with an empty key whose value is an encoded `VersionEdit`: a
  sequence of fields "tag `varint32` + value": 1, the comparator name; 2,
  `log_number`; 3, the next file number; 4, `last_sequence`; 5, a deleted
  file (level and number); 6, a new file (level, number, size, number of
  entries, smallest and largest key); 7, a new log (number); 8, a closed log
  (number and final size in bytes); 9, the id of a database whose tables are
  in an object store (a non-empty string; in every snapshot of such a
  database, 9.2, item 29); 10, the writer of a database without a directory
  (`varint64` epoch ≥ 1, then a length-prefixed, non-empty id); 11, the start
  of the WAL of such a database (`varint64` ≥ 1: the first WAL object whose
  writes are not in tables yet); a manifest of a database without a
  directory has both, and its `log_number` is 0 (9.2, item 30); 12, garbage
  (`varint32` kind: 1 table, 2 manifest, 3 WAL objects; `varint64` first and
  last number, equal for a table and a manifest; `varint64` moment in
  milliseconds, 9.2, item 32); 13, an origin of a clone's tables (`varint32`
  id ≥ 1, a prefix and a non-empty anchor name, both length-prefixed); 14, a
  table of an origin (`varint64` number in the clone, `varint32` origin id,
  `varint64` number in the origin); 13 and 14: 9.2, item 35. `Corruption`: an
  unknown tag, a cut field, a level outside [0, 2), a file number above 2⁶⁰,
  a sequence number above 2⁵⁶ − 1, a key without a tag. A field absent from a
  record keeps its value from earlier records; if no MANIFEST record holds
  `log_number`, the next file number or `last_sequence`, that is
  `Corruption` (`VersionSetTest.ManifestThatLacksACounterIsCorruption`,
  `LaterEditWithoutCountersKeepsTheirValues`). Every `Open` writes a new
  MANIFEST with a snapshot of the state; `CURRENT` holds
  `MANIFEST-NNNNNN\n` and is replaced atomically.
- **File names:** `NNNNNN.log` (WAL), `NNNNNN.sst` (table), `NNNNNN.tmp` (a
  file before it is published), `MANIFEST-NNNNNN`, `CURRENT`, `LOCK`.
  `NNNNNN` is a file number from 1, at least six digits; leading zeros only
  up to six digits. A file with another name does not belong to the engine
  (9.2, item 20).

### 9.4. Tests of the catalogue of 6.2

| ID | Tests | What is checked less than the catalogue asks |
|---|---|---|
| U-01 | `SkipListTest.InsertAndLookup100kRandomKeys`, `SeekFindsFirstGreaterOrEqual`, `BackwardIteration`, `HeightDistributionIsGeometric`, `MaxHeightGrowsLogarithmically` | the SkipList has no delete operation (a delete is a tombstone in the MemTable, `MemTableTest.*`) |
| U-02 | `BloomFilterTest.NoFalseNegativesAndLowFalsePositiveRate` (≤ 1.2% for 1,000…100,000 keys), `FilterBitsKnownAnswer`, `ParametersFollowTheFormulas`, `BloomProperty.NoFalseNegatives`, `FilterBlockBuilderTest.*` | — |
| U-03 | `LRUCacheTest.EvictsLeastRecentlyUsed`, `LookupRefreshesRecency`, `EvictionIsByCharge`, `UsageNeverExceedsCapacityAfterAnyInsert`, `LRUCacheProperty.BoundedUsageAndRecentEntryPresent` | — |
| U-04 | `TableTest.MagicNumberKnownAnswer`, `FooterFieldsKnownAnswer`, `FirstDataBlockKnownAnswer`, `BlockTest.LayoutKnownAnswer`, `RestartEntryStoresFullKeyKnownAnswer`, `TableTest.RoundTripAcrossManyBlocks`, `TableProperty.BuildReadRoundTrip` | — |
| U-05 | `WalTest.RecordLayoutKnownAnswer`, `ChangedByteAnywhereInMiddleRecordIsCorruption`, `DamagedLengthBeforeIntactRecordIsCorruption`, `WalFieldTest.*` (a damaged field with recomputed CRCs), `Crc32Test.*` | — |
| P-01 | `BlockProperty.P01_EncodeDecodeRoundTrip`, `P01_ArbitraryKeysRoundTrip`, `TableProperty.RestartIntervalOnRawBlocks` | — |
| P-02 | `EngineProperty.P02_ReadAfterDeleteWithConcurrentThreads` (the whole engine, the public API, concurrent writers, readers and compactions), `EngineProperty.AnySequenceOfCallsMatchesTheModel`, `MemTableProperty.LookupReturnsTheLastOperation` | — |
| P-03 | `EngineProperty.P03_StrictlyIncreasingKeysWithConcurrentThreads` (the whole engine, `Scan` and `NewIterator` during writes and compactions), `IteratorProperty.StrictlyIncreasingKeysInMemTableAndTable`, `EngineScanTest.*` | — |
| P-04 | `EngineProperty.P04_ScanIsTheSameAfterCompaction`, `CompactionTest.MergesLevelsKeepingTheNewestValues` | — |
| D-01 | `EngineModelTest.D01_MatchesStdMapAfterEveryOperation`: 50,000 operations (Put, Delete, Get, Scan) with flushes, compactions and reopens in between; keys of every shape (empty, common prefixes, bytes `0x00` and `0xFF`, lengths 127–130 and 300), the order of the iterator compared as a list. The same run in reverse order (`MatchesStdMapInReverseOrder`) and in a case-insensitive order (`MatchesStdMapWhenEqualKeysDifferInBytes`). `MemTableTest.RandomOperationsMatchVersionModelAfterEveryOp`; on a real disk and for any length of time, `tools/lsm_soak` (`tools_soak_smoke`) | after each operation its key, one random key and a range of up to 7 keys are compared; the whole state every 1,000 operations |
| D-02 | `RocksDbTest.D02_ScansAtTheEdges` (all pairs of 27 bounds: an empty range, beyond the keys, common prefixes, deleted and overwritten keys at a bound; in the MemTable, L0 and L1), `D02_SeeksStayInsideTheRange`, `D02_RandomHistory` (20,000 operations, flushes, compactions, reopens, pinned iterators). Built with `-DLSM_WITH_ROCKSDB=ON`, in CI the job `linux-gcc-release`. The same bounds against `std::map`: `EngineScanTest.*`, always | — |
| F-01 | the fuzz targets `block` and `table` (libFuzzer and `fuzz_*_smoke` in ctest); `TableTest.RandomDamageIsCorruptionOrExactPrefix`, `BlockTest.RandomDamageNeverCrashesAndOnlyReportsCorruption`, `CraftedBlockTest.*`, `BlockCreateTest.*`, `TableTest.*IsCorruption` | a wrong order of keys and a changed filter with a recomputed CRC are not detected (9.2, item 27) |
| F-02 | the fuzz targets `wal_reader` and `recovery`; their oracle is a separate decoder of the format of 4.1 (`fuzz/wal_model.h`) with its own CRC, not the engine's reader; `WalRandomDamageTest.*`, `WalProperty.ChangedByteGivesPrefixAndCorruption`, `CutGivesCompletePrefix` | — |
| (MANIFEST) | the fuzz target `version_edit`; `VersionEditTest.EveryPrefixIsCorruptionOrAShorterEdit`, `VersionSetTest.EveryChangedByteOfTheManifestIsDetected`, `EngineFilesTest.*` (each file of a database in turn: deleted, cut, a byte changed, swapped for another) | (beyond the catalogue) |
| FI-01 | `WalTest.CutInsideLastRecordIsTornTail`, `WalProperty.CutGivesCompletePrefix`, `EngineTest.TornWalTailIsRecoveredAndLaterWritesSurvive`, `EngineCrashTest.*` (a power cut at every point); on a real file system, `tools/lsm_crashtest`: the writer process is killed (`TerminateProcess`/`SIGKILL`) at a random moment, and then every acknowledged write is checked (`tools_crash_loop_smoke`); on Linux also `SyscallSweepTest.ProcessThatEndsAtAnyCallKeepsTheAcknowledgedWrites`: the process is killed before each system call of a load in turn | — |
| FI-02 | `BuilderTest.DiskFullReportsErrorAndKeepsData`, `EveryFailedCallLeavesNoFileAndRetrySucceeds`, `EngineFaultTest.*` (a failure of each file system call of any kind, during work and during recovery), `CompactionTest.EveryFailedCallLeavesNoOutput`. Interception of Linux system calls on a real file system (`tests/syscall_test.cc`): `SyscallSweepTest.EveryFailedCallKeepsTheAcknowledgedWrites` (each call fails in turn), `SyscallTest.EveryErrorIsReportedWithItsReason` (each call that each operation of `Env` makes), `ShortReadsAreContinued` | — |
| M-01…M-04 | Mull in CI (jobs `mutation-<module>`), the results in 9.5, the surviving mutants in 9.9 | — |
| S-01, S-03 | the whole suite under `-DLSM_SANITIZE=address,undefined`; every test program under Valgrind (memcheck), `scripts/valgrind.sh`, in CI the job `valgrind` | under Valgrind, which slows code down 20–50 times, RapidCheck properties check 10 cases each, and the fuzz targets their seeds and 200 mutations |
| S-02 | `EngineConcurrencyTest.S02_SixteenThreadsMixed` under TSan: 16 threads (6 writers of Put/Delete, 7 readers of Get, 2 threads of Scan, 1 thread of flushes and compactions) behind a start barrier; `NotFound` is allowed only for keys that a writer really deletes. `KeyThatIsNeverDeletedIsAlwaysFound` (one key is overwritten during compactions; `NotFound` is an error), `EngineTest.TwoThreadsWriteTheSameKeys`, `CloseWhileOtherThreadsUseTheEngine`; also `LockFreeSharedPtrTest.ManyReadersOneWriter`, `FileCacheTest.ConcurrentReadersStayUnderTheLimit`, `SkipListTest.ConcurrentReadersWithSingleWriter`, `LRUCacheTest.ShardedCacheUnderConcurrentAccess`, `TableTest.ConcurrentReadersWithSmallCacheSeeCorrectValues` | — |
| B-01…B-04 | `bench/lsm_bench` (9.6) | an own program instead of Google Benchmark (9.7) |

### 9.5. Quality gates: results

The numbers are those at the end of M5. The CI jobs check the gates on
every run since then.

| Gate | Requirement | Result | How it was measured |
|---|---|---|---|
| G-01 | branches ≥ 90%, lines ≥ 92% | **98.0% of branches** (1,692 of 1,726), **97.3% of lines** (4,636 of 4,763) of the core (`src/`) | clang 14, source-based coverage, `llvm-cov`; all programs that ctest runs; `scripts/coverage.sh` (the CI job `coverage` fails below the gate) |
| G-02 | Mull ≥ 80% (`sstable/`, `memtable/`, `wal/` ≥ 85%); each surviving mutant killed or explained | **93.3%** (1,345 of 1,442 mutants); `sstable/` 93.4%, `memtable/` 91.8%, `wal/` 98.7%; also `compaction/` 88.2% (the project summary asks ≥ 85% for it too): **met**, each of the 97 surviving mutants is explained in 9.9 | Mull 0.34.2, clang 15, Ubuntu 22.04, locally (WSL) with the same configuration as the CI jobs `mutation-<module>`: mutants of the module only, and for each the unit tests of the module; a job fails below its threshold |
| G-03 | no warnings from ASan, UBSan, TSan, Valgrind | ASan+UBSan: 618 of 618; TSan: 618 of 618; Valgrind: no errors and no leaks in every test program and fuzz target | clang 14, Ubuntu 22.04 (WSL), `setarch -R`; Valgrind (memcheck): `scripts/valgrind.sh` on a Debug build with GCC 11, RapidCheck properties with 10 cases each; the CI jobs run the same checks |
| G-04 | ≥ 1 h of libFuzzer without a crash | no crash and no oracle violation in 5 × 1 h | libFuzzer (clang 14), ASan+UBSan, from the seed corpus of each target; executions: `table` 143.3 million, `version_edit` 129.9 million, `block` 73.0 million, `wal_reader` 21.0 million, `recovery` 6.4 million. Since this run the core changed only in small ways: the limit of `max_open_files`, closing a failed MANIFEST before deleting it (9.8, defect 26), two extra checks in `block.cc` and `skiplist.h` |

A note on G-01. `gcov`/`lcov` (GCC 11) on the test suite before the review
of the mutants (9.9) showed 96.9% of lines and only 67.8% of branches: GCC
counts branches of inlined standard library code and exception paths that do
not exist in the source. The gate, as section 7 intends, counts with
`llvm-cov` over the branches of the source.

A note on G-02. Mull runs the test program once per mutant, so each module
is checked by its own job with the unit tests of that module only (without
the slow loops of `EngineCrashTest`, `EngineFaultTest`, D-01 and
`EngineStdEnvTest`); a mutant that only a test of another module kills
counts as surviving here. A mutant that times out counts as killed, as in
the Mull report.

| Module | Mutants | Killed | Survived | Mutation score |
|---|---|---|---|---|
| `src/db/` | 377 | 343 | 34 | 91.0% |
| `src/sstable/` | 316 | 295 | 21 | 93.4% |
| `src/util/` | 183 | 179 | 4 | 97.8% |
| `src/env/` | 167 | 152 | 15 | 91.0% |
| `src/memtable/` | 98 | 90 | 8 | 91.8% |
| `src/wal/` | 78 | 77 | 1 | 98.7% |
| `src/filter/` | 73 | 71 | 2 | 97.3% |
| `src/cache/` | 53 | 49 | 4 | 92.5% |
| `src/compaction/` | 51 | 45 | 6 | 88.2% |
| `src/format/` | 46 | 44 | 2 | 95.7% |
| **Total** | **1,442** | **1,345** | **97** | **93.3%** |

All programs are instrumented, not only the library: inline functions and
templates from the core headers are compiled into the test programs as
well, and the linker keeps one copy, so otherwise the tests could run an
unmutated copy (as in the first measurement: `memtable/` 57.7%, `util/`
76.5%). Each surviving mutant is explained in 9.9.

The newer Mull 0.39.1 (clang 18, Ubuntu 24.04) with the same settings gives
93.2% (1,962 mutants, 134 survived), and every module passes its threshold
as well; `compaction/` 87.9%. An independent run of the same version at
commit `33f8965` gave 90.2% (1,833 mutants), and 79.2% for `compaction/`.

These numbers are of the engine in a directory. `src/db/` has grown since
with the object store and seven levels: 1,475 mutants, 88.6%, each survivor
explained in 9.9 too.

### 9.6. Benchmarks B-01…B-04

`build/bench/lsm_bench` with its default parameters: 200,000 keys of 15
bytes, values of 100 bytes, 100,000 random `Get`s; the default engine
options (a 4 MB MemTable, 4 KB blocks, a 32 MB cache, 10 filter bits per
key, no `fsync` on every write). A Release build, MinGW GCC 16, Windows 11,
AMD Ryzen 5 6600H, SSD. B-01 on disk is the median of 17 runs; the other
numbers come from one run. A "cold" cache is a freshly opened engine with an
empty block cache; the page cache of the OS is not dropped.

| ID | Measurement | On disk (NTFS) | In memory (`--mem`) |
|---|---|---|---|
| B-01 | sequential `Put` | **210,055 ops/s** (24.2 MB/s) | 916,725 ops/s (105.4 MB/s) |
| B-02 | `Get`, cold cache: p50 / p99 / p99.9 | 1.7 / 13.5 / 43.8 µs | 1.5 / 5.9 / 40.0 µs |
| B-02 | `Get`, warm cache: p50 / p99 / p99.9 | 1.5 / 3.1 / 6.2 µs | 1.5 / 3.3 / 6.4 µs |
| B-03 | `Get` without background work: p50 / p99 / p99.9 | 2.9 / 5.2 / 9.2 µs | 1.8 / 4.1 / 7.4 µs |
| B-03 | `Get` during a compaction: p50 / p99 / p99.9 | 2.6 / 5.4 / 16.7 µs | 1.9 / 4.9 / 8.1 µs |
| B-03 | duration of a compaction (L0 of 4 files + all of L1) | 0.40 s | 0.12 s |
| B-04 | write amplification of 4 / 16 / 64 / 256 MB of random keys | | 3.0 / 5.2 / 7.5 / 10.4 |

B-04 came with item 44 of 9.2 (GCC 13, WSL; it counts bytes, so the machine
matters little); [OBJECT_STORE.md](OBJECT_STORE.md), 9.7, compares it with
two levels. The other rows are older than that item.

The median of B-01 exceeds the target of ≥ 150,000 ops/s. The spread
between runs on a laptop is large: from 128,294 to 221,319 ops/s, and 3 of
the 17 runs were below the target. The previous version of the code, run in
turns with the new one, shows the same spread (from 97,973 to 223,096
ops/s), so it comes from the machine, not from the changes. In B-03 both
measurements start from an equally warm cache; during a compaction on disk
p99 grows by about 4% and p99.9 by about 1.8 times (reads compete with the
compaction for the disk and the processor and meet blocks of new tables
that are not cached yet). The benchmark also runs in CI (the job
`linux-gcc-release`), but the numbers of GitHub's virtual machines cannot
be compared with one another, so it does not track regressions.

### 9.7. Deviations from the plan

- **L8: an own program instead of Google Benchmark.** p50/p99 need the
  latencies of single operations, so `bench/lsm_bench` measures each
  operation itself. B-01 writes with single `Put`s: the API had no write
  batches then (`WriteBatch` came later, 9.2, item 28).
- **L5: power cuts are modelled,** not reproduced: `PowerCutEnv` loses
  unsynced data entirely, cuts it, or leaves zeros in its place. Failures of
  calls are checked at both levels the plan names: in the `Env`
  (`FaultInjectionEnv`) and in Linux system calls (`lsm_syscall_tests`). A
  real power cut is only done by hand, in a virtual machine (README,
  "Testing in a real environment").
- **Mull (G-02):** the mutants of each module are checked only by its unit
  tests (9.5). Mutants that differ only on Windows, or that only the program
  that intercepts system calls kills, are explained in 9.9.
- **Threads:** the plan had one background thread for flushes and one for
  compactions. Until item 44 of 9.2 one thread did both; now one flushes and
  `max_background_compactions` compact (2.3).

### 9.8. Defects fixed

**During M3–M5.** Besides three defects that a review of an intermediate
stage found (a WAL header with a CRC, shared size limits, the capacity of
the sharded cache), these were fixed:

1. **A restart offset inside the last entry of a block** was accepted; a
   `Seek` through it decoded an entry from its middle. The fuzz target
   `block` found it; now it is `Corruption`
   (`CraftedBlockTest.RestartInsideTheLastEntryIsCorruptionOnScan`,
   `…OnSeek`).
2. **`CompactAll` could return before the compaction it asked for had
   run,** because requests shared one flag; now each request has a number (a
   ticket).
3. **After a failed update of `CURRENT` the new MANIFEST was deleted,**
   although `CURRENT` might already name it; now it stays.
4. **Recovery deleted the tables it had just written when `LogAndApply`
   returned an error,** although the change might already be durable; the
   next `Open` failed with "missing table file". Found by
   `EngineFaultTest.EveryFailedCallDuringRecoveryIsHarmless`.
5. **`RenameFile` into a directory that does not exist gave `IOError`
   instead of `NotFound` on Windows:** libstdc++ (GCC 15) returns every
   failure of `rename` as `EIO`. The property
   `EnvProperty.MemEnvBehavesLikeTheFileSystem` found it in CI (MinGW
   GCC 15; with GCC 16 the defect does not reproduce). Now the real file
   system, like the MemEnv, checks the target directory.

**During the first review of the mutants**, three differences between the
two implementations of `Env`:

6. **`MemEnv::RenameFile` over a directory succeeded,** while the real file
   system fails; now both return `IOError`.
7. **`MemEnv::CreateDir` under a file returned an error but left the
   intermediate directories it had created;** now it checks the whole path
   first and creates nothing (`CreateDirUnderAFileFailsAndCreatesNothing`).
8. **`SyncDir("")` gave `NotFound` on Windows,** while on POSIX it synced the
   current directory; now `""` is the current directory on both
   (`EnvContractTest.EmptyNameIsTheCurrentDirectory`).

**After a review of the pre-release version:**

9. **A live key could look absent.** A reader took its sequence number
   before it pinned the files. If the key was overwritten between these
   steps and a compaction ran, the tables held only versions newer than the
   reader's number, and `Get` returned `NotFound`, while `Scan` skipped the
   key. Now the order is the opposite (9.2, item 14). The test that finds
   it: `EngineConcurrencyTest.KeyThatIsNeverDeletedIsAlwaysFound`.
10. **A foreign file named like `9.log` stopped `Open`,** and a foreign
    `5.tmp` was deleted; now the engine owns only the names it writes (9.2,
    item 20).
11. **`bloom_bits_per_key` had no upper bound,** and a huge value ended the
    process with `std::bad_alloc` in the background thread; now the bound is
    64.
12. **Each table kept its file open,** so a large database ran out of the
    limit of the process; now there is `max_open_files` (9.2, item 22). On
    the limit itself, see defect 25.
13. **`CheckInvariants` worked after `Close`,** against the documentation
    (9.2, item 15).
14. **With a comparator for which different bytes are equal, `Get` after a
    flush did not find a key spelled otherwise,** because the filter hashes
    bytes (9.2, item 24).
15. **Lost writes that `Open` kept silent about:** an older WAL missing or
    cut, `CURRENT` missing (the database opened empty, and its tables were
    deleted). Now this is `Corruption` (9.2, items 5, 20, 21).
16. **A scan opened and read every L1 table,** even for a range of one key
    (9.2, item 23).
17. **The `MemEnv` and the real file system returned different error
    codes** for a path of the wrong kind; now both follow the table of the
    contract (9.2, item 17).

**During a final review of our own:**

18. **An empty MemTable counted as full if `write_buffer_size` ≤ 4 KiB.**
    The size was counted as allocated memory, and the arena allocates a
    4 KiB block at once, so every `Put` replaced the MemTable and then waited
    for a compaction. Now the bytes taken are counted (9.2, item 26).
19. **A MANIFEST cut exactly at a record boundary opened without an
    error,** and the tables of the lost records were deleted. Found by
    `EngineFilesTest.FileCutAtAnyLength`; now a non-empty log that the
    MANIFEST does not name gives it away (9.2, item 21).
20. **A log of zero bytes only gave `Corruption`** ("bad magic"), although a
    power cut before its first blocks are written leaves such a file; the
    database did not open after the crash. A new mode of `PowerCutEnv` found
    it; now it is a torn record (`WalTest.LogOfZerosIsTornTail`).
21. **`VerifyTableFile` did not check the order of the keys,** although its
    description promised it (`VerifyTableFileTest.KeysOutOfOrderAreCorruption`).
22. **On Windows a path with non-ASCII characters was passed to `fopen` in
    the system code page,** not in UTF-8
    (`EnvContractTest.NamesOutsideAsciiSurvive`); besides, child processes
    inherited the open files of the database
    (`StdEnvTest.ChildProcessesInheritNoFile`).
23. **`put k` without a value in the interactive `lsm_cli` stored an empty
    value** and printed `OK`; now it prints a hint, and `put k` with a
    trailing space writes an empty value (`tools_cli`).
24. **A MANIFEST record had the same limit as a user's value, 64 MiB.** A
    change that describes more than 511 tables with keys of 64 KiB was not
    written: `CompactAll` returned an error, and a database that had
    gathered that many tables over several changes would no longer open
    (`ManifestSizeTest.RecordMayBeLargerThanTheLargestValue`).
25. **The default `max_open_files` (256) ignored the limit of the
    process.** If `ulimit -n` was lower, a database with many tables did not
    open: "Too many open files". A test from the review (H7), run unchanged,
    showed it. Now the engine asks the system for the limit (9.2, item 22).
26. **After a failed write of the first MANIFEST the file stayed in the
    directory on Windows:** `CreateNew` deleted it without closing it. A new
    rule of `FaultInjectionEnv` found it: an open file can be neither
    deleted nor renamed (`VersionSetTest.ManifestThatCannotBeWrittenIsRemoved`).

The defects found in the object store phases are described with their
decisions in 9.2 (items 30–37) and in [OBJECT_STORE.md](OBJECT_STORE.md),
8.9.

### 9.9. Surviving mutants (G-02)

Here is every mutant that survived the last run of Mull 0.34.2 (9.5): 97 of
them. Positions are line:column in the code of that run. Where the conclusion
does not follow from the line itself, the same change was made by hand in a
copy of the code, and the whole suite was run on it. None of them is a gap
in the tests: the behavior either does not change, or changes only on an
input that cannot occur in practice, or (two mutants) a separate program,
`lsm_syscall_tests`, checks it.

| Conclusion | Mutants |
|---|---|
| a Mull artifact: the mutant removed another call than the one the line shows | 44 |
| equivalent: at the boundary both branches give the same | 21 |
| equivalent: a redundant reset | 7 |
| only the capacity of a buffer, the moment memory is freed, or speed changes | 8 |
| the same error code, another message | 7 |
| an input that cannot occur in practice | 8 |
| only `lsm_syscall_tests` kills it | 2 |
| **Total** | **97** |

**Mull artifacts (44).** The mutator `cxx_remove_void_call` removes a call
without a result, and the report shows the whole statement. In these lines
that call is the destructor of a temporary (`Status`, `std::string`, a
`unique_ptr` after `std::move`) or the empty function `IgnoreError()`, not
what the statement does. The call itself (`RemoveFile`, `push_back`,
`AddFile`, `Insert`, `Fail` and others) was removed by hand at each
position, and each time at least one test fails. The positions:

- `compaction.cc` 135:5, 137:3, 190:7;
- `lru_cache.cc` 150:5, 166:3;
- `arena.cc` 58:3;
- `env.cc` 43:5; `env_std.cc` 371:7; `mem_env.cc` 186:9;
- `block.cc` 40:3; `table.cc` 77:3, 144:3, 275:9, 280:11;
  `table_block_cache.h` 42:5;
- `builder.cc` 38:5, 47:5, 48:5;
- `db_impl.cc` 99:21, 226:7, 236:5, 245:3, 291:7, 391:5, 433:3, 469:3,
  518:3, 520:5, 527:7, 531:3, 607:7, 661:7;
- `db_iter.cc` 46:5; `recovery.cc` 184:7;
- `version_set.cc` 62:3, 69:5, 206:5, 236:5, 434:7, 449:5.

Three more mutants remove the only call in the body of a destructor:
`file_cache.cc` 12:36, `lru_cache.cc` 34:14, `mem_env.cc` 342:37. The
compiler makes several copies of a destructor, and Mull changes another one
than the program calls; the same change made by hand is killed by
`FileCacheTest.DestroyedFileIsClosedAndFreesItsPlace`,
`LRUCacheTest.DestroyedCacheReleasesItsValues` and
`EnvContractTest.ReleasedLockCanBeTakenAgain`. The last one is `dbformat.cc`
51:3, where `std::abort()` is removed: execution then falls through into the
next function in memory, and that turned out to be a neighbouring mutant
that calls `abort` itself (visible in the disassembly). Replacing `abort`
with `exit` is killed by `InternalKeyDeathTest.KeyWithoutATagStopsTheProcess`.

**A boundary at which both branches give the same (21).**

- `compaction.cc` 25:57, 28:55: with equal keys the same value is assigned.
- `merging_iterator.cc` 56:36: a child iterator is never compared with
  itself.
- `memtable.cc` 68:12, 75:14: a `memcpy` of zero bytes.
- `skiplist.h` 250:14: the height equals the current one, the loop is empty.
- `log_reader.cc` 31:22, `env_std.cc` 210:17: an extra read of zero length
  ends the loop at once.
- `env_std.cc` 146:11: after a complete read there is no error flag.
- `env_std.cc` 365:53: after an error the directory iterator equals the end
  one, so the loop ends anyway.
- `crc32.cc` 37:12: the byte loop handles the last 4 bytes, and the CRC is
  the same.
- `mem_env.cc` 24:14, 29:11: 0 bytes are copied; 118:16: the last part of
  the path is empty and is skipped.
- `block.cc` 135:49: the keys of a block differ, so the same entry is
  found; 216:26: the condition before handles equality.
- `builder.cc` 89:13: only tables with at least one entry are checked.
- `db_impl.cc` 628:46: `force` matters only when L0 has fewer than
  `level0_compaction_trigger` files, and without a manual request no
  compaction starts then.
- `db_iter.cc` 43:51: `target` equals the lower bound, the same value is
  assigned.
- `version_set.cc` 23:48: a cache of capacity 0 keeps nothing, like no
  cache.
- `version_set.cc` 382:76: the smallest keys of L1 files differ.

**A redundant reset (7).** `block.cc` 160:10, 173:10, 195:7: the next step
resets the key and the state of the iterator too. `table.cc` 256:16, 282:20:
an invalid block iterator is not visible outside; 279:36: `Fail(OK)` leaves
the same state. `bloom_filter.cc` 108:9: the offsets of the keys are counted
from the current end of the buffer, so they stay right.

**Capacity, the moment memory is freed, speed (8).** `dbformat.cc` 19:27,
`bloom_filter.cc` 101:24: `reserve`. `db_impl.cc` 782:10, 787:15,
`version_set.cc` 447:12, 502:20: a `wal::Writer` or an already closed file
is freed later. `lock_free_ptr.h` 108:17, 109:19: threads start their search
for a free slot from another list; only how often they meet depends on it.

**The same error code, another message (7).** `block.cc` 14:23, `table.cc`
22:17: the next check refuses the same length. `table.cc` 113:42,
`format.cc` 72:23, 76:24: the CRC check of the block refuses data beyond the
bound. `env_std.cc` 95:9, 105:9: the error of the system is returned instead
of an own message about the directory.

**Cannot occur in practice (8).** `block.cc` 15:16, 15:23: a block of 4 GiB
or more. `skiplist.h` 184:34, 205:34, 224:34: a list height of 15 or more,
that is about 4¹⁴ entries; 251:40: only height 16. `skiplist.h` 164:21: a
`nullptr` is written past the last link of a node, into a part of the arena
not handed out yet, which the next entry overwrites; only a node at the very
end of an arena block could reach beyond it. `env_std.cc` 418:9: another
process would have to delete a file of the database between two adjacent
calls.

**Only `lsm_syscall_tests` kills it (2).** Mull runs one program,
`lsm_tests`, and the interception of system calls lives in another.
`env_std.cc` 211:56: after a short read `pread` asks for too much
(`SyscallTest.ShortReadsAreContinued`). `env_std.cc` 260:11: `fsync` is not
called (`SyscallTest.EveryErrorIsReportedWithItsReason`). Both changes were
checked by hand.

**What this review found.** Mutants that changed behavior got tests:

| Gap | Test |
|---|---|
| a new `Seek` after a damaged key or entry of a block showed data again | `IteratorMalformedKeyTest.ScanStopsForGood`, `CraftedBlockTest.ErrorsAreSticky` |
| a file that could not be created could stay in the directory | `WriteStringToFileTest.FailedWriteLeavesNoFile`, `VersionSetTest.ManifestThatCannotBeWrittenIsRemoved`, `EngineTest.FailedLogCreationAtOpenLeavesNoFile`, `FailedLogCreationFailsOneWriteOnly` |
| a file is deleted without being closed: on Windows it stays | the Windows rule in `FaultInjectionEnv`: an open file is neither deleted nor renamed (defect 26) |
| two readers on one slot of `LockFreeSharedPtr` | `LockFreeSharedPtrTest.ReadersWithTheSameListOfSlots` |
| a `Seek` back from the end of a table into the same block | `TableTest.SeekBackFromTheEnd` |
| a write into a table after an error | `TableTest.NothingIsAddedAfterAnError`, `EveryFailedWriteIsReported` |
| a MANIFEST record with a non-empty key | `VersionSetTest.ManifestRecordThatIsNotAnEditIsCorruption` |
| `Get` reads tables that cannot hold the key | `VersionTest.GetReadsOnlyTablesThatCanHoldTheKey` |
| a second background error replaces the first | `EngineHeldCompactionTest.LaterErrorsDoNotReplaceTheFirst` |
| a file got descriptor 0 because standard input was closed | `StdEnvTest.DescriptorZeroIsLikeAnyOther` |

**Mull 0.39.1.** An independent review measured with this version, so it
was run too (clang 18, Ubuntu 24.04): 1,962 mutants, 134 survived,
**93.2%**, every module above its threshold. It also replaces calls with a
non-zero value and removes method calls. The mutants not in the lists
above:

- *a double check, the same status is checked again later:* `compaction.cc`
  153:14, 163:11; `builder.cc` 118:12; `table_builder.cc` 92:7;
  `recovery.cc` 125:9; `log_reader.cc` 90:12;
- *the condition is always true:* `recovery.cc` 125:19, `db_impl.cc` 606:9
  (the engine does not flush an empty MemTable); `block.cc` 191:11;
- *killed by a test that is not in the module's suite:* `db_impl.cc`
  578:33, 713:39 (`EngineFaultTest`); `env_std.cc` 133:10, 255:12, 447:9
  (`lsm_syscall_tests`);
- *killed by a test that is skipped when run as root, as in this run:*
  `env_std.cc` 374:9, 387:11, 438:12
  (`StdEnvTest.RefusedRemoveAndRenameAreIOErrors`,
  `UnsearchableDirectoryIsIOErrorNotNotFound`);
- *the mutant reads a value that does not exist (undefined behavior), and it
  happens to take the right branch:* `env_std.cc` 92:7, 95:7, 105:7, 108:7,
  352:12, 396:9, 399:9; `dbformat.cc` 26:8; `version_set.cc` 171:9, 176:7;
- *speed:* `lock_free_ptr.h` 113:25 (all threads in one list); `block.cc`
  163:39 (the search starts from the beginning of the block);
- *a copy of a template that the program does not call was changed:*
  `lru_cache.h` 54:5;
- *deleting a name that does not exist does nothing:* `mem_env.cc` 202:9.

**`src/util/sha256.cc` (phase 5, 9.2, item 31).** The job `mutation-util`
now runs `Sha256Test.*`, `HmacSha256Test.*` and `HexEncodeTest.*` too. A
local run of Mull 0.34.2 on the module `util`: 317 mutants, 17 survived,
**94.6%**; 13 of them are in `sha256.cc`. The mutant
`key.size() > kBlockSize` → `>=` was killed by the new test
`HmacSha256Test.KeysAtTheBlockSize` (keys of 64 and 65 bytes); the rest:

- *equivalent:* 56:33 and 60:44, `^` → `|` in the functions Ch and Maj (the
  terms of Ch do not overlap, and Maj with `|` is bitwise the same); 85:17,
  97:12, 100:9: a full block is compressed later, or 0 bytes are copied;
- *only the capacity of a string changes:* 167:21, 167:28;
- *the mutant writes or reads beyond an array (undefined behavior), and the
  result happens to be right:* 40:21, 44:22, 116:21, 146:24, 154:24 (`<` →
  `<=` in loops over a `std::array`), 141:53 (42 bytes of a 32-byte hash are
  copied).

**`src/util/md5.cc`.** The filter of the job `mutation-util` at first lacked
`Md5Test.*`, so in CI 66 mutants of this file survived and the score of the
module fell to 78%, below its gate. With the suite, a local run of Mull
0.39.1 gives 449 mutants, 24 survived, **94%**. Four of them are in `md5.cc`:

- *equivalent:* 83:15: a full last block goes through the buffer of the rest,
  with the same result; 88:12: 0 bytes are copied;
- *the mutant writes beyond what is used, or beyond an array (undefined
  behavior), and the result happens to be right:* 95:24, 102:24 (`<` → `<=`
  in loops over the length and the digest).

**`src/db/` (phases 2–7).** The filter of the job `mutation-db` at first
lacked the tests of a database in an object store, so in CI the score of
the module fell to 49%. With the suites added (`Diskless*`, `ReplicaTest.*`,
`Checkpoint*`, `CloneTest.*`, `CompressedEngineTest.*`, `ObjectLogTest.*`,
`TableStoreEnvTest.*` and others), CI, which runs the older Mull 0.34.2,
gave 989 mutants, 158 survived, 84%. The review below is of the code after
phase 7, with Mull 0.39.1 (clang 18, Ubuntu 24.04), which makes more kinds
of mutants: before the review 1,479 mutants, 268 survived, 81%; with its
tests 1,475 mutants, **168 survived, 88.6%**. Four of the 168 showed gaps
that were closed after this run
(`db_impl.cc` 75:8, 646:49, `version_set.h` 276:34, two mutants; each change,
made by hand, now fails a test). The other 164:

*The tests catch the change (48).* Mull reports a removed call here, but when
the statement is taken out by hand, tests of the same filter fail; in many of
these mutants only `IgnoreError()` of the returned status, or the destructor
of a temporary, is gone.
`builder.cc` 41:5, 50:5, 51:5;
`clone.cc` 63:3, 148:3, 152:3, 188:9, 190:9, 195:5, 261:7;
`db_checkpoint.cc` 103:3, 127:5, 162:5, 209:5, 221:5, 272:5;
`db_impl.cc` 189:21, 330:7, 340:5, 349:3, 399:5, 563:3, 673:9, 676:9,
691:13, 762:7, 930:5, 992:3, 1030:3, 1122:3, 1171:3, 1173:5, 1180:7, 1187:7,
1310:7, 1425:7, 1429:7;
`db_iter.cc` 49:5; `db_replica.cc` 154:5; `recovery.cc` 196:5;
`table_store.cc` 187:7;
`version_set.cc` 120:3, 127:5, 279:5, 312:5, 455:5, 872:5, 948:7.

*A redundant reset or call (13).* `checkpoint.cc` 45:3, `db_replica.cc`
58:3, `version_set.cc` 613:5: the callers pass an empty list, and a session
takes a database over once. `table_store.cc` 79:7, 99:7, 108:7: the caller's
pointer is empty before a call that is refused. `db_impl.cc` 1032:3, 1034:3:
the buffer was moved from, and the next group replaces the file; 1615:5,
1620:5, `version_set.cc` 870:5, 928:5: a closed file is freed later.
`db_impl.cc` 953:3: `MarkImmutable` guards only against an error in the
engine itself.

*Another check decides the same (25).* `builder.cc` 125:12, `clone.cc` 75:10,
`recovery.cc` 109:9, `table_store.cc` 246:12, 263:11, 266:11: the status is
checked again, or the output of a failed call is empty. `clone.cc` 210:18:
the `kIfAbsent` write of the manifest refuses the prefix too, after copies
that are then deleted. `db_checkpoint.cc` 99:3, 282:18: a checkpoint protects
its tables, and an origin with a table in use is kept (`OriginUsed`); 112:7:
the next listing reads that checkpoint before the delay of its tables is
over; 129:5, 265:31: a fenced writer deletes nothing.
`db_impl.cc` 443:29: `GarbageEntryValid` drops a table in use; 656:7, 698:8,
1186:10, 1385:8, `db_checkpoint.cc` 248:8: the work on an empty list does
nothing; `db_impl.cc` 684:53: only older garbage is listed as well;
1284:10: the status is checked again before the state changes, and the next
`Open` collects the table. `db_replica.cc` 92:10, 106:7, 109:10,
`db_impl.cc` 841:8: the reader of the log has checked each record, so adding
it to a MemTable cannot fail. `object_log.cc` 230:63: a listing holds only
keys after the given one.

*The same error code, another message (2).* `checkpoint.cc` 23:7: an empty
name has no first letter. `version_set.cc` 431:52: an external table without
its origin is refused by the next check.

*Cannot occur (17).* `builder.cc` 92:13: a table has at least one entry.
`clone.cc` 135:7: every checkpoint names its comparator; 140:7 (two mutants),
140:31: 2³² tables. `db_impl.cc` 1301:26, 1309:9, `recovery.cc` 109:19:
an empty MemTable is never flushed. `db_replica.cc` 85:15, 85:36: 2⁵⁶ writes;
185:44: only these leave a MemTable that failed halfway. `object_log.cc`
137:10, 137:21: a clock before 1970. `version_set.cc` 568:17, 568:21: 2²⁸
writers one after another; 631:7: there is always a current version; 808:78:
the smallest keys of tables of one level differ.

*The boundary makes no difference (7).* `db_iter.cc` 46:51: the target equals
the bound. `version_set.cc` 51:48: a cache of capacity 0 keeps nothing. One
attempt or request more before giving up or listing: `clone.cc` 72:33,
`db_replica.cc` 165:33, 304:23, `recovery.cc` 274:35, `version_set.cc`
492:33.

*Only capacity, speed, or the moment of something (25).*
`db_checkpoint.cc` 43:18 (two mutants), `object_log.cc` 149:39 (two):
`reserve`. `version_set.cc` 756:13, 766:12, 767:9, 780:29: how many tables
are opened, and by how many threads, before the first error is returned.
`db_impl.cc` 524:10, 531:15 (two), 533:9, 586:20, 589:44, 591:16, 598:13
(two), 600:18: when the garbage thread wakes; it wakes in vain, or at most
one sleep later. `db_checkpoint.cc` 250:5, `db_impl.cc` 720:5: the garbage
thread is woken at once, and without the call a little later;
1390:7: the other compaction threads start only after this compaction;
874:26, 876:21, 1106:21: the WAL thread is woken more often; 1068:9: a group
is sealed earlier than needed.

*Only a race of two threads shows it (5).* `db_checkpoint.cc` 80:7 (`Close`
between the flush and the lock of `CreateCheckpoint`), 271:7 (a listing
during `CreateCheckpoint`); `db_impl.cc` 1112:23 (an error of a compaction
between an upload and the wake-up of the writer that waits for it), 1354:35,
1356:10 (an error or `Close` between two levels of `CompactAll`).

*Undefined behavior that happens to work (9).* A loop goes one element or a
fixed 42 elements too far, or an empty `optional` is read: `db_impl.cc`
664:26, 688:40, 688:42, 709:24, 709:26; `db_replica.cc` 210:19, 210:42 (the
manifest is refused by the next check); `version_set.cc` 245:7, 640:29.

*Random numbers (13).* `table_store.cc` 336:32, 336:39, 339:7 (two mutants),
341:7 (two), 343:7 (two), 344:19, 345:22, 345:32, 345:39: another way to mix
the id of a database, which `random_device` alone makes unique; 245:22: the
size of the parts of an upload.

What this review found, besides a field of `recovery.h` that nothing read:

| Gap | Test |
|---|---|
| a WAL object whose upload failed after the flush of its writes, and that exists, is deleted | `DisklessTest.WalObjectWithALostAnswerIsDeletedAfterItsFlushToo` |
| a replica reads batches | `ReplicaTest.FollowsBatches` |
| a clone forgets an origin that it released | `CloneTest.FailedReleaseOfAnOriginIsTriedAgain` |
| the job did not run the test of a codec that the build lacks | `CompressedEngineTest.MissingCodecIsInvalidArgument`, now in its filter |
| a clone that finds another database deletes its own manifest | `CloneTest.DatabaseThatTakesThePrefixFirstFailsTheClone` |
| the release of an origin that failed is tried again | `CloneTest.FailedReleaseOfAnOriginIsTriedAgain` |
| a writer that lost the database deletes nothing | `DisklessTest.FencedWriterDeletesNothing` |
| garbage of one kind does not hide an object of another kind with the same number | `DisklessTest.GarbageOfAnotherKindWithTheSameNumberHidesNothing` |
| with `sync_wal` a flush waits for the upload of its writes, and fails with it | `DisklessTest.WithSyncWalAFlushWaitsForTheUpload`, `WithSyncWalAFlushFailsWithTheUpload` |
| a database created between the listing and the claim is taken over | `DisklessRaceTest.DatabaseCreatedAfterTheListingIsTakenOver` |
| an upload that stops halfway publishes nothing | `TableStoreEnvTest.UploadThatFailsHalfwayPublishesNothing` |
| damaged, incomplete and newer WAL objects, manifests and checkpoints | `ObjectLogTest.WalObjectWithAnotherMagicIsCorruption`, `DisklessTest.WalObjectOfANewerVersionIsNotSupported`, `ManifestThatIsNotAWholeStateIsCorruption`, `CloneTest.CheckpointWithoutAWholeStateIsCorruption` |
