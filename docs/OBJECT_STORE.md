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

Phase 4 implements this; 6.3 describes how, with the cases it adds.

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
| `NewS3ObjectStore(options)` | Production: Amazon S3 and S3-compatible services | Section 7 |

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

- **Contract tests**, run against every store (the S3 stores of 7.6 too): reads and range reads,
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
before. A diskless database (6) has no directory at all.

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
  there. A diskless database (6) needs no directory.
- A failed upload stops the engine, like a failed write of a local table;
  the S3 store retries each request first (7.3).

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

## 6. A diskless database (phase 4, implemented)

`StorageEngine::Open` with an empty path and `Options::object_store` set
opens a database that lives only in the store. It has no directory and
writes no local file:

```text
<prefix>IDENTITY                        the id of the database (5.2)
<prefix>manifest/00000000000000000042   a state of the database
<prefix>wal/00000000000000001337        a group of writes, or a fence
<prefix>sst/000123.sst                  a table
```

A database with a directory keeps it, and a diskless one stays diskless:
`Open` refuses the other kind with `InvalidArgument`, by its `IDENTITY`.

```cpp
std::unique_ptr<lsm::ObjectStore> store;
s = lsm::NewLocalObjectStore("/mnt/shared/objects", &store);  // or NewS3ObjectStore (7)
lsm::Options options;
options.object_store = store.get();
options.object_prefix = "databases/orders/";
options.wal_upload_interval_ms = 100;  // the default
std::unique_ptr<lsm::StorageEngine> db;
s = lsm::StorageEngine::Open("", options, &db);  // "": no directory
```

### 6.1. Formats

Both kinds of log object are written once, in `kIfAbsent` mode, and never
changed ([src/db/object_log.h](../src/db/object_log.h)).

- **A manifest object** is a log in the format of a local log, holding one
  record: a PUT with an empty key whose value is a `VersionEdit` with the
  whole state. It is a snapshot, not an edit, so `Open` reads one object
  and the older ones can be deleted. Besides the fields of a local
  manifest it has two new ones: tag 10, the **writer** (varint64 epoch
  of at least 1, then the length-prefixed id: 32 random hexadecimal
  digits), and tag 11, the **WAL start** (varint64 of at least 1: the
  first WAL object whose writes are not in tables). Its log number is 0.
- **A WAL object** is a 52-byte header and a log:

  ```text
  magic "LSMW" | format version u32 (1) | epoch u64 | writer id (32 bytes)
  | CRC32 of the bytes before it u32            (little-endian)
  ```

  The log holds the records of one group: PUT, DELETE and BATCH records,
  as in a local log. A **fence** is a WAL object with no records.

### 6.2. Writes

- A write appends its record to the open group in memory and inserts its
  entries into the MemTable, under the engine's mutex as before.
- The WAL thread uploads the groups one at a time, in order. The open group
  is due once `wal_upload_interval_ms` (default 100, at most 60,000) has
  passed since the previous upload started, and at once when `Sync`,
  `Close` or a writer with `sync_wal` waits for it. The writes that arrive
  during an upload form the next group, so with an interval of 0 the
  engine commits in groups.
- Without `sync_wal` a write returns, and is visible, at once. A crash of
  the process loses the groups that were not uploaded yet. With `sync_wal`
  a write returns, and becomes visible, once its group is uploaded, so a
  reader never sees a write that a crash could take back.
- A switch of the MemTable seals the open group: the group gets the next
  id and waits in a queue for its upload, and the next MemTable's writes go
  to a new group. A flush then records as the WAL start the first id of
  the next MemTable, whether the groups before it are uploaded by then or
  not. With `sync_wal` a flush first waits until every write of its
  MemTable is uploaded: a compaction keeps only the newest write of a key,
  so a table may hold only writes that readers can see.
- An upload whose answer was lost is read back, and the same bytes count as
  success. A failed upload stops the writes: a replay stops at the first
  missing id, so nothing may follow it.

### 6.3. Taking over, and fencing the writer before

`Open` makes the opening process the only writer:

1. It lists `manifest/` and reads the newest one, n. If there is none, it
   creates the database, provided that the prefix has no `IDENTITY`.
2. It writes manifest n+1 in `kIfAbsent` mode: the same state, with the
   next epoch and its own new id. If another writer took n+1 first, it
   starts over, at most 100 times in all.
3. It lists `manifest/` after n+1. A writer that took the database over
   since the first listing may have deleted its own claim of n+1 already,
   which let this claim in. A newer manifest means exactly that: the claim
   is garbage, which no writer reads, and `Open` starts over.
4. It claims `IDENTITY` (5.2) and opens the tables.
5. It lists `wal/` from the WAL start and replays every object into
   tables. The ids must follow one another without a gap. An object of a
   later epoch than its own means that another writer took the database
   over meanwhile (`Fenced`); an object of its own epoch, or of an epoch
   below one before it, is `Corruption`.
6. It writes a fence at the next id. If that id exists, because the writer
   before uploaded it just now, it replays that object as well and tries
   the next id.
7. It writes manifest n+2: the replayed tables, and the WAL start after the
   fence. It lists `manifest/` once more: if a newer writer took over
   meanwhile, `Open` fails with `Fenced`. Then it deletes what became
   obsolete (6.4).

The writer before, perhaps a process that stalled and woke up, learns that
it was fenced:

- Its next WAL upload has the id of the fence and fails with
  `AlreadyExists`. Fences are never deleted, so this holds however late it
  wakes up.
- Its next manifest has the number of the claim, n+1. If the new writer has
  already deleted that manifest, the write succeeds, but no writer reads
  it: `Open` reads the newest. So after each flush and compaction a writer
  lists `manifest/` after its own manifest, and a newer one means `Fenced`.
- `Fenced` is sticky: every later call returns it, `Close` included.

Nothing the writer before does after that reaches the new writer:

- With `sync_wal`, a write it acknowledged is in an uploaded object, which
  the new writer replays. A later write fails.
- Its compaction deletes the tables it replaced only after the listing of
  `manifest/` found no newer manifest: the new writer's tables may still
  use them. If the listing fails, they stay.
- Each epoch numbers its tables from (epoch − 1) · 2^32 up, so the new
  writer never picks a number that the writer before may still upload.
- At `Open`, a table that the state does not use is deleted only after the
  listing found no manifest newer than its own. A writer that takes the
  database over later numbers its tables above every table listed, so the
  listing holds none of its tables.

### 6.4. What is deleted

| Object | Deleted |
|---|---|
| Manifest | once the same writer wrote a newer one |
| WAL object with writes | once the WAL start is past it |
| Fence | never: a few dozen bytes for each `Open` |
| Table | once no version uses it (5.1); a table that no manifest names, at the next `Open` |

The background thread deletes, outside the mutex. A failed delete leaves an
object that no writer reads. Such objects stay, as do the late objects of
a fenced writer, until the garbage collection of phase 6.

### 6.5. What writes cost

| Operation | Requests |
|---|---|
| Writes without `sync_wal` | one PUT per group: at most one per interval, and one per switch of the MemTable |
| A write with `sync_wal` | one PUT, shared with the writes that wait at the same time |
| Flush | the table, the manifest, one listing of `manifest/`, and the deletes |
| Compaction | the tables, the manifest, one listing, and the deletes |
| `Open` | a listing of `manifest/` and a read of the newest, the claim and a listing after it, the identity, the tables (5.3), a listing of `wal/` and a read of each object, the fence, the manifest, a listing of `manifest/`, and the deletes |

### 6.6. Limits of this phase

- A table is written in memory before its upload: a flush needs up to
  `write_buffer_size` of memory, a compaction up to `target_file_size`.
- A manifest is written under the engine's mutex, so writes wait for that
  request during a flush or a compaction.
- `Open` writes its claim even if it then fails, e.g. with `Corruption`.
- A failed upload stops the engine, once the S3 store has retried it
  (7.3).
- Each `Open` leaves a fence of about 60 bytes.

### 6.7. Tests

- [tests/object_log_test.cc](../tests/object_log_test.cc): the keys and
  their order, both formats with known answers, every prefix and every
  changed byte, the conditional write with its answer lost, the listings.
- [tests/version_test.cc](../tests/version_test.cc): tags 10 and 11.
- [tests/engine_diskless_test.cc](../tests/engine_diskless_test.cc): no
  local file is touched; the options; the kinds of database do not mix;
  reopen with and without `sync_wal`; what is deleted and that fences stay;
  a crash loses only the groups not uploaded; the interval; a write with
  `sync_wal` stays invisible until its upload; one request for each synced
  write, fewer for concurrent ones; fencing: the writer before fails to
  write, to flush and to compact, never deletes a table of the new writer,
  and its WAL object that races the fence is replayed; table numbers by
  epoch; a missing or damaged WAL object, a damaged manifest, an epoch that
  is later or falls; races of `Open` with another writer at each request
  that matters: a claim lost, the newest manifest deleted before its read,
  a claim in a number that the other writer freed, a takeover at the end
  of `Open`, a failed `Open` that still fences the writer before, a WAL
  object deleted after its listing; every request of a workload failed in turn, with its
  answer dropped or lost, the same during recovery and creation; a crash of
  the process before every request of a workload.
- The engine properties of `lsm_property_tests` run a third of their cases
  on a diskless database, half of them with `sync_wal`, the concurrent ones
  included. They found the bug that the flush with `sync_wal` now avoids.
- `lsm_crashtest loop --diskless` kills a writer whose whole database is in
  a local object store: 40 kills and 2,819 operations on Windows, every
  acknowledged write recovered.

## 7. The S3 store (phase 5, implemented)

[include/lsm/s3_object_store.h](../include/lsm/s3_object_store.h) keeps
the objects in a bucket of Amazon S3 or of an S3-compatible service.

```cpp
lsm::S3Options s3;
s3.endpoint = "https://s3.eu-central-1.amazonaws.com";
s3.region = "eu-central-1";
s3.bucket = "my-bucket";
s3.credentials = {access_key_id, secret_access_key, ""};
std::unique_ptr<lsm::ObjectStore> store;
s = lsm::NewS3ObjectStore(s3, &store);
// A diskless database needs conditional writes: check the service once.
s = lsm::CheckConditionalWrites(*store, "databases/orders/.check");
```

### 7.1. How it is built

- The core has no dependency: SHA-256 and HMAC
  ([src/util/sha256.cc](../src/util/sha256.cc)), AWS Signature Version 4
  ([src/objstore/s3_signer.cc](../src/objstore/s3_signer.cc)), a small XML
  parser for the answers ([src/objstore/s3_xml.cc](../src/objstore/s3_xml.cc))
  and the store itself.
- Requests go through `HttpClient`
  ([include/lsm/http.h](../include/lsm/http.h)): send a request, receive the
  whole response. The library has one on libcurl (`NewCurlHttpClient`:
  HTTP/1.1, TLS, connections kept alive, timeouts), built when CMake finds
  libcurl: `-DLSM_WITH_CURL=AUTO` (the default), `ON` (required) or `OFF`.
  Without it the library still builds, and the S3 store works with any
  `HttpClient` the application passes in `S3Options::http`.

### 7.2. Requests

| Call | Requests |
|---|---|
| A write of up to `part_size` bytes (16 MiB) | `PUT`; with `If-None-Match: *` for `kIfAbsent` |
| A larger write | `POST ?uploads`, then a `PUT ?partNumber&uploadId` for each part as the writer streams, then `POST ?uploadId` that completes it (with `If-None-Match: *` for `kIfAbsent`); `DELETE ?uploadId` if it fails or the writer is abandoned |
| `GetRange` | `GET` with `Range`; `HEAD` for 0 bytes; a range past the end is empty |
| `GetSize` | `HEAD` |
| `List` | `ListObjectsV2` with `start-after` and `encoding-type=url`, one request per 1000 keys |
| `Delete` | `DELETE` |

Answers map to statuses: 404 of a read is `NotFound` (unless the bucket is
missing), 412 is `AlreadyExists`, 501 is `NotSupported`, and the rest is
`IOError` with the method, the key, the status and the code and message of
S3's `<Error>` document. Keys go into the path percent-encoded as they are,
so `a/../b` is a key of its own. Answers are not trusted: a range longer
than asked for, a listing out of order or that does not advance, a missing
`Content-Length`, `UploadId` or `ETag` are `IOError`.

### 7.3. Retries

- A request is retried, up to `max_attempts` (10) in all, when it gets no
  answer, or 408, 429, 500, 502, 503 or 504, or one of the error codes that
  S3 asks to retry (`SlowDown`, `InternalError`, `RequestTimeout`,
  `OperationAborted`, `ConditionalRequestConflict` and others). The wait
  before retry *k* is random in [0, min(5 s, 50 ms · 2^k)] ("full jitter").
- `RequestTimeTooSkewed`: the store corrects its clock by the `Date` of the
  answer and signs again.
- A complete of a multipart upload may fail with an `<Error>` document in a
  200 answer; it is retried too.
- A lost answer is the hard case. A `kIfAbsent` write whose answer was lost
  is retried, and the retry finds its own object: `AlreadyExists`. The
  engine reads such an object back: if it holds the same bytes, the write
  succeeded (tables, manifests and WAL objects alike; 6.2). An application
  that uses `kIfAbsent` must do the same.
- A multipart upload whose process dies keeps its parts, which S3 bills,
  until a lifecycle rule removes them: give the bucket one that aborts
  incomplete multipart uploads after a day.

### 7.4. What a service must offer

- Strong read-after-write consistency and listings in byte order, as
  Amazon S3 has.
- Conditional writes: `If-None-Match: *` on `PUT` and on the complete of a
  multipart upload, which Amazon S3 has. Some S3-compatible services ignore
  the header and replace the object; on them two writers of a diskless
  database would not fence each other. `CheckConditionalWrites` writes one
  object twice and tells (`NotSupported` if the second write succeeded).
- Range reads. A service that ignores `Range` and sends the whole object
  still works, but each read then costs the whole object.

### 7.5. Limits of this phase

- At most 10,000 parts: 156 GiB with the default parts. A writer holds one
  part in memory.
- A read returns its range in memory; there is no streaming read.
- Credentials are static or come from `credentials_provider` before each
  request; reading them from the environment, files or instance metadata is
  for the application.
- No server-side encryption options and no checksums of downloads beyond
  those of the engine's own formats (every table block, manifest and WAL
  record has a CRC32). Uploads are protected by the SHA-256 of the body
  that the signature covers.

### 7.6. Tests

- [tests/s3_protocol_test.cc](../tests/s3_protocol_test.cc): SHA-256 and
  HMAC with known answers (RFC 4231), the Signature V4 examples of the S3
  documentation, the canonical request, URL encoding, dates, the XML
  parser and each S3 document.
- [tests/fake_s3.h](../tests/fake_s3.h): a fake S3 service in memory. It
  checks the signature and body hash of every request and the clock skew,
  and keeps the rules the store relies on: conditional writes, multipart
  uploads (part sizes and order), ranges, listing pages, missing buckets.
  It can refuse a request, lose its answer, or answer 500, 503 `SlowDown`
  or an `<Error>` in a 200.
- [tests/s3_object_store_test.cc](../tests/s3_object_store_test.cc): the
  requests of each call, multipart uploads (abandoned, failed, completed
  twice), retries and their waits, lost answers, a clock that is off,
  credentials that change, the statuses of error answers, answers that
  cannot be trusted, the part limit, `CheckConditionalWrites`. With
  libcurl, the same service over TCP
  ([tests/http_test_server.h](../tests/http_test_server.h)): connections
  closed before the request is read, before the answer and in the middle of
  it, concurrent requests, every client option.
- The contract tests (4.3) and
  [tests/engine_s3_test.cc](../tests/engine_s3_test.cc) run on S3 stores of
  three kinds: `s3`, the fake in process; `s3-curl`, the fake over TCP
  with libcurl; and `s3-remote`, a real service that the variables
  `LSM_TEST_S3_ENDPOINT`, `LSM_TEST_S3_BUCKET`, `LSM_TEST_S3_ACCESS_KEY`
  and `LSM_TEST_S3_SECRET_KEY` (and optionally `LSM_TEST_S3_REGION` and
  `LSM_TEST_S3_VIRTUAL_HOSTED=1`) name. The engine test also fails each
  request of a workload once (lost, refused, 500, 503): the workload must
  succeed, and must reopen to the same state. That found a table upload
  that failed when its answer was lost.
- [fuzz/s3_xml_fuzzer.cc](../fuzz/s3_xml_fuzzer.cc): the XML parser and the
  S3 documents, URL decoding and the `Date` header on arbitrary bytes.
- CI: the Linux jobs build with libcurl and run the `s3-remote` tests
  against [tests/fake_s3_server.cc](../tests/fake_s3_server.cc), the fake
  on a TCP port. The `s3-service` job runs them against a real service
  when the repository sets those variables and secrets.

## 8. Roadmap

| Phase | Content | Status |
|---|---|---|
| 1 | `ObjectStore` interface, memory and local stores, fault injection, contract tests | **Done** |
| 2 | Atomic write batches (`WriteBatch`): several keys in one WAL record (WAL format version 2) | **Done** |
| 3 | Tables in the object store: uploaded when finished, read by range through the block cache; WAL and MANIFEST stay on the local disk | **Done** (5) |
| 4 | Manifests and WAL in the object store with epochs and fencing (3.4); the local disk becomes optional | **Done** (6) |
| 5 | S3 store: HTTP client, Signature V4, conditional and multipart uploads, retries with backoff; libcurl as an optional dependency; CI against a fake S3 service over TCP, and against a real one when configured | **Done** (7) |
| 6 | Disk cache, delayed garbage collection, read-only replicas, checkpoints and clones, compaction that weighs request costs | Planned |

## 9. Open questions

- Whether a WAL group should also be uploaded once it reaches a size, not
  only after `wal_upload_interval_ms`.
- Which S3-compatible services honour `If-None-Match: *` on both `PUT` and
  the complete of a multipart upload. `CheckConditionalWrites` tells for
  one service; a list needs each of them tested.
- How a reader learns about new manifests: by polling `List`, or by a
  notification the writer publishes.
