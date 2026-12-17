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

## 5. Roadmap

| Phase | Content | Status |
|---|---|---|
| 1 | `ObjectStore` interface, memory and local stores, fault injection, contract tests | **Done** |
| 2 | Atomic write batches (`WriteBatch`): several keys in one WAL record (WAL format version 2) | **Done** |
| 3 | Tables in the object store: uploaded when finished, read by range through the block cache; WAL and MANIFEST stay on the local disk | Planned |
| 4 | Manifests and WAL in the object store with epochs and fencing (3.4); the local disk becomes optional | Planned |
| 5 | S3 store: HTTP client, Signature V4, conditional and multipart uploads, retries with backoff; an optional dependency; CI against MinIO in a container | Planned |
| 6 | Disk cache, delayed garbage collection, read-only replicas, checkpoints and clones, compaction that weighs request costs | Planned |

## 6. Open questions

- Whether the WAL interval and size become options of `Options` or of a
  separate object storage configuration.
- Which HTTP and TLS library the S3 store uses (libcurl with OpenSSL is the
  likely choice); the core library must keep building without it.
- How a reader learns about new manifests: by polling `List`, or by a
  notification the writer publishes.
