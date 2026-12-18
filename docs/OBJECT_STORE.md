# Object storage backend

This document describes how lsm-hdv moves its data into an object store such
as Amazon S3 or an S3-compatible service (MinIO, Garage, Ceph RGW and
others), and what exists so far. The engine's original design, in Ukrainian,
is [DESIGN.md](DESIGN.md).

## 1. Goal

The engine keeps the source of truth for its data in an object store. The
local disk, if there is one, only caches. This is the model of SlateDB,
Neon, WarpStream and others, and it brings:

- **Durability without replication code.** The object store keeps several
  copies; the engine does not replicate, elect leaders or rebuild disks.
- **Cheaper storage.** Object storage costs a fraction of block storage, and
  that block storage would be multiplied by the number of replicas.
- **Stateless nodes.** A node that dies is replaced by one that reads the
  same bucket. Readers can be added without copying data.
- **Cheap snapshots and clones.** Files never change, so a snapshot is a
  manifest that keeps its files from being deleted.

An LSM tree suits object storage because it never changes a file in place:
it writes new tables and deletes old ones. A B-tree, which rewrites pages,
does not.

## 2. What object storage offers, and what it does not

| Property | Consequence for the engine |
|---|---|
| A request takes tens of milliseconds | No request per `Put` or `Get`: writes are grouped, reads go through caches |
| Every request is billed | The number of requests matters more than the number of bytes |
| Objects are written whole, with no append and no rename | Tables are uploaded once finished; the WAL becomes a sequence of objects; `CURRENT` cannot be renamed into place |
| Range reads (`Range: bytes=a-b`) | One block of a large table can be read on its own |
| Strong read-after-write consistency (S3 since 2020) | A write, once acknowledged, is seen by every later read and list |
| Conditional writes (`If-None-Match: *`, S3 since 2024) | "Create only if absent" gives a single writer without a lock service |

## 3. Target design

### 3.1. Layout

Everything lives under one key prefix, so several databases can share a
bucket:

```text
<prefix>/
  manifest/00000000000000000042   the state of the database; never rewritten
  wal/00000000000000001337        one group of writes
  sst/000123.sst                  a table
```

Numbers are zero-padded to a fixed width, so that the byte order in which
`List` returns keys is their numeric order.

### 3.2. Writes

Writes go to the MemTable as today. Instead of appending to a local log,
the writer collects writes for a short interval (or up to a size) and
uploads the group as one `wal/<n>` object. A `Put` can wait for that upload
(durable, plus the latency of one request) or return at once (fast, but a
crash loses the last interval). The interval sets the cost: at 1,000 writes
a second, one request per write is about 2.6 billion requests a month; one
request per 100 ms is about 26 million.

A full MemTable becomes a table that is uploaded as `sst/<n>.sst`.

A `WriteBatch` (phase 2) is one record of the WAL, so it is in one `wal/<n>`
object whole: recovery applies all of its writes or none. The records of a
group are the same records as in a local log; a group is a sequence of them.

### 3.3. Reads

```text
MemTable → block cache (memory) → disk cache → object store (range read)
```

Index and filter blocks of every live table stay in memory, so a point
lookup costs at most one range read, and a key that is absent costs none.

### 3.4. One writer: manifests and fencing

Today one process owns a database through a `LOCK` file, and `CURRENT` is
replaced by a rename. An object store has neither. Instead:

1. Manifests are numbered and never overwritten. A new state is written as
   `manifest/<n+1>` in `kIfAbsent` mode; of two writers racing for it, one
   wins.
2. Each manifest records the writer's **epoch**. A writer that opens the
   database writes the next manifest with the next epoch, then writes the
   next WAL object (empty) in `kIfAbsent` mode. The previous writer, perhaps
   a process that paused and woke up, fails its next WAL or manifest write
   with `AlreadyExists`, learns that it has been fenced, and stops.
3. A conditional write can fail with `IOError` after it took effect (the
   answer was lost, see 4.1). A retry then fails with `AlreadyExists`
   although the object is the writer's own. So every manifest and WAL
   object carries the writer's epoch and a unique id, and a writer that gets
   `AlreadyExists` reads the object back to tell its own from a rival's.

### 3.5. Compaction and garbage collection

Compaction reads tables and writes new ones, as today; it can run on a
separate node. A table is deleted only when no live manifest, snapshot or
reader refers to it, and only after a delay, because a reader may still be
using an older manifest.

## 4. The `ObjectStore` interface (implemented)

[include/lsm/object_store.h](../include/lsm/object_store.h) is the one
interface the engine will use to reach any object store.

```cpp
class ObjectStore {
  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result);
  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data);
  Status GetSize(const std::string& key, uint64_t* size);
  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result);
  Status Delete(const std::string& key);
  // helpers: Put (a whole object), Get (a whole object)
};
```

A writer streams an object (`Append`) and publishes it with `Close`. That
maps to a single upload for a small object and to a multipart upload for a
large one, and lets a table builder write a table without holding all of it
in memory.

### 4.1. The contract

The header states it in full; the points that shape the engine are:

- **Atomic, all-or-nothing writes.** An object appears only when its
  writer's `Close` succeeds, and then whole.
- **Strong consistency** and **durability** of every acknowledged write and
  delete.
- **Conditional writes.** `WriteMode::kIfAbsent` succeeds for at most one of
  the writers racing for a key; the others get `AlreadyExists`, a new status
  code. Whether the key is free is decided when the writer closes.
- **Lost answers.** A write or delete that fails with `IOError` may have
  taken effect. Over a network this cannot be avoided, so the interface says
  it, and the fault-injecting store in the tests produces it.
- **Idempotent deletes.** Deleting a missing object succeeds, so a retry is
  harmless.
- **Keys** are 1 to 1024 bytes of valid UTF-8 without control characters,
  as in S3. `List` returns keys in byte order.

### 4.2. Implementations

| Store | Purpose | Notes |
|---|---|---|
| `NewMemObjectStore()` | Tests, fault injection | A sorted map of immutable values |
| `NewLocalObjectStore(dir)` | Development, tests across processes, a shared file system | Below |
| S3 | Production | Planned (phase 5) |

The local store keeps each object as a file:

- A key `a/b/c` is the file `objects/a.d/b.d/c.o`. Every byte of a part
  other than `a-z`, `0-9`, `_` and `-` is escaped as `%XX`. So keys that
  differ only in case stay apart on file systems that ignore case, names
  that Windows reserves (`con`, `nul`) never reach the disk, and the key `a`
  and the key `a/b` can both exist.
- A write goes to a temporary file, is synced, and is published in one
  atomic step: a rename (`kOverwrite`) or a hard link that fails if the name
  is taken (`kIfAbsent`). Several stores, in one process or in several, can
  share a directory.
- On Windows, readers open files with `FILE_SHARE_DELETE` and a replace uses
  a rename with POSIX semantics, so a replace does not wait for, or disturb,
  a read in progress. Antivirus programs and the search indexer open new
  files for a moment without sharing them; renames, links and removes that
  meet such a handle are retried for up to a second.
- Limits: a part of a key may be at most 240 bytes once escaped, and on
  Windows a file path at most 260 characters (`MAX_PATH`); longer keys are
  refused with `InvalidArgument`. `kIfAbsent` needs hard links, which FAT
  and exFAT lack.

### 4.3. Tests

[tests/object_store_test.cc](../tests/object_store_test.cc):

- **Contract tests**, run against both stores: reads and range reads,
  writers, conditional writes (including 8 threads racing for one key),
  deletes, listing by prefix and `start_after`, unusual and invalid keys,
  concurrent writers, and a reader that must never see a torn object while
  another thread keeps replacing it.
- **Local store tests**: objects survive the store; several stores on one
  directory, racing for one key; no temporary file outlives its writer;
  stale temporary files are removed; names on disk; length limits; stray
  files are not listed.
- **Fault injection**
  ([tests/fault_object_store.h](../tests/fault_object_store.h)): any request
  can fail, either before it reaches the store or after (a lost answer).
  Requests and bytes are counted, so later tests can assert how many
  requests an operation costs, and a hook runs before every request, e.g.
  to let a rival writer in first.

They pass on Windows (MinGW GCC) and on Linux under ASan with UBSan and
under TSan.

## 5. Tables in the object store (phase 3, implemented)

With `Options::object_store` set, every table of the database is an object
of that store, under `Options::object_prefix` (empty, or ending in `/`).
The WAL, the manifest, `CURRENT` and `LOCK` stay in the local directory, as
before; phase 4 moves them.

```text
<prefix>IDENTITY            the id of the database that owns the prefix
<prefix>sst/000123.sst      table 123
```

### 5.1. How it fits into the engine

The engine reaches all of its files through one `Env`. With an object
store that `Env` is a table store `Env`
([src/db/table_store.h](../src/db/table_store.h)): it passes every call to
the `Env` of the options, except the calls on table files, which it maps
to objects. The flush, compaction and recovery code is unchanged, and so is
the order in which a table is published:

1. the table is written to `000123.tmp` in the directory and synced;
2. it is opened again and checked against what the writer expected: every
   entry, the key range, the count, the filter;
3. the rename to `000123.sst` uploads it in `kIfAbsent` mode and removes
   the local file;
4. the manifest records it.

A crash between 3 and 4 leaves an object that no manifest names. The next
`Open` lists the prefix, counts the numbers it finds as used, and deletes
the tables that are not live, as it deletes such files in the directory.
An upload whose answer was lost (4.1) is deleted the same way, by the
writer at once or by the next `Open`.

### 5.2. One database per prefix

`Open` deletes the tables of the prefix that its manifest does not name. So
two databases given one prefix, say two copies of a service with their own
disks, would delete each other's tables. To prevent it:

- `CreateNew` gives the database a random 128-bit id and records it in the
  manifest (a new field, tag 9; its presence also says that the tables are
  in an object store);
- before it opens any table, `Open` reads `<prefix>IDENTITY`. It must hold
  the id of the database; if it is missing and the database has no tables
  yet, `Open` writes it in `kIfAbsent` mode. A database whose first `Open`
  failed, or lost the answer of that write, completes the claim the next
  time;
- another id is `InvalidArgument` ("the prefix belongs to another
  database"); so is a prefix that holds tables but no `IDENTITY` when a
  database without tables would claim it, because no database owns those
  tables and `Open` would delete them. A missing `IDENTITY` of a database
  with tables is `Corruption`. None of these deletes anything.

The prefix is not recorded: the objects may be moved to another prefix, or
another bucket, and the database opened there. A database keeps its tables
where it was created; opening it with or without an object store against
that is `InvalidArgument`. An engine of the version before this one refuses
such a database too, at the field it does not know.

This guards against configuration mistakes, not against two processes
writing one database from two copies of its directory: that is the single
writer of phase 4 (3.4).

### 5.3. What reads cost

| Operation | Requests |
|---|---|
| Open a table (at `Open`, after a flush or a compaction) | `GetSize`, then two range reads: the footer, then the filter and the index block together |
| `Get` of a present key | at most one range read; none if the block is cached |
| `Get` of an absent key | none if the Bloom filter rules it out (~99% at 10 bits per key) |
| Scan, compaction | reads ahead: 16 KiB, doubled at each read that follows the last one, up to 1 MiB; about 8 reads for a 2 MiB table instead of ~500 |
| `Open` of the database | the above per table, plus one read of `IDENTITY` and two listings |

Opening the file of a table makes no request, so the cache of open files
(`max_open_files`) costs nothing to refill. The readahead is
[sstable/buffered_file.h](../src/sstable/buffered_file.h); with local files
it is off, because the operating system reads ahead already. The filter
and the index block are read together for local tables as well.

### 5.4. Limits of this phase

- The local disk holds each table while it is written and checked.
- Without the local directory the tables are useless: the manifest is
  there. Phase 4 moves it.
- A failed upload stops the engine, like a failed write of a local table;
  retries with backoff belong to the store (phase 5).

### 5.5. Tests

- [tests/table_store_test.cc](../tests/table_store_test.cc): the `Env`
  (which calls go where, uploads of large tables, a table that exists, a
  failed upload, listings that skip foreign objects), the prefix rules, the
  claim (a rival that comes first, a lost answer, tables of nobody).
- [tests/buffered_file_test.cc](../tests/buffered_file_test.cc): the
  readahead and the prefetch.
- [tests/engine_object_test.cc](../tests/engine_object_test.cc): nothing
  but tables in the store; two databases on one prefix; a prefix with
  tables of nobody; moving the objects; missing objects; compaction deletes
  its inputs; orphans removed at `Open`; the exact requests of `Open`, of
  lookups, scans and compactions; every request of a workload failed in
  turn, with its answer dropped or lost (49 points), the same during
  recovery (35) and creation; a power cut before every mutating call on
  the local disk, with the objects of that moment (345 points).
- The engine properties of `lsm_property_tests` keep the tables in an
  object store in half of their runs, the concurrent ones included.
- `lsm_crashtest loop --objects` kills a writer whose tables are in a local
  object store: 40 kills and 59,530 operations on Windows, every
  acknowledged write recovered.

## 6. Roadmap

| Phase | Content | Status |
|---|---|---|
| 1 | `ObjectStore` interface, memory and local stores, fault injection, contract tests | **Done** |
| 2 | Atomic write batches (`WriteBatch`): several keys in one WAL record (WAL format version 2) | **Done** |
| 3 | Tables in the object store: uploaded when finished, read by range through the block cache; WAL and MANIFEST stay on the local disk | **Done** (5) |
| 4 | Manifests and WAL in the object store with epochs and fencing (3.4); the local disk becomes optional | Planned |
| 5 | S3 store: HTTP client, Signature V4, conditional and multipart uploads, retries with backoff; an optional dependency; CI against MinIO in a container | Planned |
| 6 | Disk cache, delayed garbage collection, read-only replicas, checkpoints and clones, compaction that weighs request costs | Planned |

## 7. Open questions

- Whether the WAL interval and size become options of `Options` or of a
  separate object storage configuration.
- Which HTTP and TLS library the S3 store uses (libcurl with OpenSSL is the
  likely choice); the core library must keep building without it.
- How a reader learns about new manifests: by polling `List`, or by a
  notification the writer publishes.
