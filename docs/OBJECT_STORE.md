# Object storage backend

This document describes how ObjectLSM moves its data into an object store
such as Amazon S3 or an S3-compatible service (MinIO, Garage, Ceph RGW and
others), and what exists so far. The engine's original design is
[DESIGN.md](DESIGN.md).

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
Phase 6 adds the disk cache (8.6).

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
using an older manifest. Phase 6 implements the delay (8.1), checkpoints
whose tables stay (8.3), and compactions that move a table instead of
rewriting it (8.5).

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
  // by default a Delete for each key; S3 takes 1000 at once
  Status DeleteMany(const std::vector<std::string>& keys,
                    std::vector<std::string>* failed);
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
  harmless. `DeleteMany` is not atomic: after an error it goes on with the
  other objects, and names those that failed.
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
| Open a table (at `Open`, or when a replica catches up) | one range read of its end: the filter, the index block and the footer; a second one if the end read was too short |
| Open a table that a flush, a compaction or a replay has just written | none |
| `Get` of a present key | at most one range read; none if the block is cached |
| `Get` of an absent key | none if the Bloom filter rules it out (~99% at 10 bits per key) |
| Scan, compaction | reads ahead: 16 KiB, doubled at each read that follows the last one, up to 1 MiB; about 8 reads for a 2 MiB table instead of ~500 |
| `Open` of the database | the above per table, up to 16 tables at a time, plus one read of `IDENTITY` and two listings |

A table is opened without asking for its size. The manifest records the
size, the number of entries and the keys, from which `TableTailSize`
([src/db/version_set.h](../src/db/version_set.h)) estimates how much of the
end holds the filter and the index: at least 64 KiB, at most 4 MiB. The
read asks for one byte more than the table should have, so a table that is
longer or shorter than the manifest says is `Corruption`, as is a missing
one. If the estimate was too low, e.g. because the table was written with
smaller blocks than `block_size` says now, one more read gets the rest.

A new table is checked in full before its upload (5.1), and the filter and
index that the check read are kept, so the uploaded table is not read back.
The engine thus trusts a store that said it stored the object: damage done
on the way shows up at the first read of a block, whose checksum fails, or
at the next `Open`.

Tables are opened by up to 16 threads, which live only as long as the
opening takes; the one that opens the database is one of them. If
several tables fail, the error is that of the first in the order of the
manifest, whatever the threads did.

Two options have other defaults with an object store, if the application
does not set them (`std::optional` in
[include/lsm/options.h](../include/lsm/options.h)):

| Option | In a directory | In an object store | Why |
|---|---|---|---|
| `target_file_size` | 2 MiB | 64 MiB | a database of 10 GiB is 160 objects instead of 5,120: fewer PUTs, listings, DELETEs and tables to open, and shorter manifests |
| `block_size` | 4 KiB | 16 KiB | a request costs the same for both, and the index, which stays in memory, is four times smaller |

A value that is set counts as it is, also if it is a default. Both may
change from one `Open` to the next: they apply to new tables only.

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
  readahead, the prefetch and its extension.
- [tests/table_test.cc](../tests/table_test.cc), `TableTailTest`: tables
  opened by their end, with every length of the first read.
- [tests/engine_object_test.cc](../tests/engine_object_test.cc): nothing
  but tables in the store; the sizes of tables and blocks that are not
  set; two databases on one prefix; a prefix with
  tables of nobody; moving the objects; missing objects; compaction deletes
  its inputs; orphans removed at `Open`; the exact requests of `Open`, of
  lookups, scans and compactions, of new tables and of a large index;
  tables opened in parallel, and which error comes back then; tables of
  another size or with a damaged end; every request of a workload failed in
  turn, with its answer dropped or lost (61 points), the same during
  recovery (40) and creation; a power cut before every mutating call on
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

The background thread deletes, outside the mutex. Since phase 6, it deletes
an object only `object_gc_delay_ms` after it became garbage, and every
manifest lists what is still to be deleted, so a failed delete is tried
again, also by a later writer (8.1).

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
  `write_buffer_size` of memory, a compaction up to `target_file_size`
  (64 MiB unless set).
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
| A larger write | `POST ?uploads`, then a `PUT ?partNumber&uploadId` for each part as the writer streams, up to `upload_parallelism` (4) at a time, then `POST ?uploadId` that completes it (with `If-None-Match: *` for `kIfAbsent`); `DELETE ?uploadId` if it fails or the writer is abandoned |
| `GetRange` | `GET` with `Range`; `HEAD` for 0 bytes; a range past the end is empty |
| `GetSize` | `HEAD` |
| `List` | `ListObjectsV2` with `start-after` and `encoding-type=url`, one request per 1000 keys |
| `Delete` | `DELETE` |
| `DeleteMany` | `POST ?delete` (`DeleteObjects`), one request per 1000 keys; `DELETE` for a single key |

Answers map to statuses: 404 of a read is `NotFound` (unless the bucket is
missing), 412 is `AlreadyExists`, 501 is `NotSupported`, and the rest is
`IOError` with the method, the key, the status and the code and message of
S3's `<Error>` document. Keys go into the path percent-encoded as they are,
so `a/../b` is a key of its own. Answers are not trusted: a range longer
than asked for, a listing out of order or that does not advance, a missing
`Content-Length`, `UploadId` or `ETag` are `IOError`.

**Parallel parts.** Each part under way has a thread of its writer, and an
`Append` that has another part ready waits for room. The first part that
fails cancels the retries of the others and fails the writer: a later
`Append`, or `Close`. An upload is aborted only once no request for a part
is under way, because S3 may keep a part that arrives after the abort. With
`upload_parallelism` = 1 the parts go one after another on the caller's
thread.

**Deleting many objects.** S3 demands the `Content-MD5` of a `DeleteObjects`
request ([src/util/md5.cc](../src/util/md5.cc)). It answers 200 and names
the objects that it did not delete, each with a code: the store tries those
with a code of 7.3 again, in a smaller request after a wait, and reports the
others. A service without the request (405 or 501) gets a `DELETE` for each
key, and the store asks it no more. XML cannot hold U+FFFE and U+FFFF, so an
object with one of them in its key is deleted by itself.

**Unsigned bodies.** By default the signature covers the SHA-256 of the
body, so S3 refuses a body that was damaged on the way. With `sign_payload`
off a request names `UNSIGNED-PAYLOAD` instead, which saves hashing every
byte that is uploaded. TLS alone protects the body then, so
`NewS3ObjectStore` takes the option only for an `https` endpoint; that is a
rule of this library. Whatever damages a body before TLS does shows later,
by the checksums of the engine's formats.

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
  It writes a small object, so it checks `PUT` alone. The table below is
  what the services document.
- Range reads. A service that ignores `Range` and sends the whole object
  still works, but each read then costs the whole object.

What the documentation of each service says about `If-None-Match: *`, read
in December 2026. None of it has been tested with this library yet: the
tests against a real service (7.6) decide, and `CheckConditionalWrites`
before the first use.

| Service | `PUT` | Complete of a multipart upload | Notes |
|---|---|---|---|
| [Amazon S3](https://docs.aws.amazon.com/AmazonS3/latest/userguide/conditional-writes.html) | yes | yes | 412 if the object exists |
| [Cloudflare R2](https://developers.cloudflare.com/r2/api/s3/conditional-operations/) | yes | yes | a complete that fails with 412 ends the upload |
| [OVHcloud](https://docs.ovhcloud.com/en/guides/storage-and-backup/object-storage/s3-conditional-writes) | yes | yes | not for objects encrypted with SSE-C |
| [CoreWeave](https://docs.coreweave.com/products/storage/object-storage/buckets/conditional-requests.md) | yes | yes | |
| [Tigris](https://www.tigrisdata.com/docs/objects/conditionals/) | yes | not mentioned | global and dual-region buckets are strongly consistent within one region only |
| [Google Cloud Storage](https://docs.cloud.google.com/storage/docs/request-preconditions), XML API | not mentioned: its own header is `x-goog-if-generation-match: 0` | **no**: 400 | not usable without a directory |
| [Apache Ozone](https://ozone.apache.org/blog/2026/07/08/ozone-s3-conditional-request) | announced for 2.2 | announced for 2.2 | |
| [MinIO](https://www.min.io/blog/leading-the-way-minios-conditional-write-feature-for-modern-data-workloads) | yes, by its blog | not mentioned | |
| [Ceph RGW](https://docs.ceph.com/en/latest/radosgw/s3/objectops/), [Garage](https://garagehq.deuxfleurs.fr/documentation/reference-manual/s3-compatibility/), [Backblaze B2](https://www.backblaze.com/docs/cloud-storage-s3-compatible-api) | not mentioned | not mentioned | test before use |

What it means for a database without a directory:

- Manifests and WAL objects decide who the writer is, and nearly always
  fit into one `PUT` (up to `part_size`, 16 MiB).
- A table is larger than a part by default (64 MiB), so it is completed as a
  multipart upload in `kIfAbsent` mode too. A service that refuses the
  header there fails every flush or compaction that writes such a table; one
  that ignores it would replace a table of the same number, which no other
  writer uses (each epoch has numbers of its own, 6.2).
- Amazon S3 may answer a complete with 409 `ConditionalRequestConflict` if
  the key is deleted at that moment, and then asks for a new upload. The
  store repeats only the complete, so the write fails, with an error and
  never as a success. The engine does not delete a key that it is writing.

### 7.5. Limits of this phase

- At most 10,000 parts: 156 GiB with the default parts. A writer holds the
  parts under way in memory, and the one it fills: 80 MiB with the defaults,
  for an object that large.
- A read returns its range in memory; there is no streaming read.
- Credentials are static or come from `credentials_provider` before each
  request; reading them from the environment, files or instance metadata is
  for the application.
- No server-side encryption options and no checksums of downloads beyond
  those of the engine's own formats (every table block, manifest and WAL
  record has a CRC32). Uploads are protected by the SHA-256 of the body
  that the signature covers, unless `sign_payload` is off.

### 7.6. Tests

- [tests/s3_protocol_test.cc](../tests/s3_protocol_test.cc): SHA-256,
  HMAC (RFC 4231), MD5 (RFC 1321) and Base64 (RFC 4648) with known answers,
  the Signature V4 examples of the S3
  documentation, the canonical request, URL encoding, dates, the XML
  parser and each S3 document.
- [tests/fake_s3.h](../tests/fake_s3.h): a fake S3 service in memory. It
  checks the signature of every request, the hash of its body or that an
  unsigned one came over `https`, and the clock skew, and keeps the rules the
  store relies on: conditional writes, multipart uploads (part sizes and
  order), ranges, listing pages, `DeleteObjects` (its `Content-MD5`, the
  limit of 1000 keys, objects it refuses to delete), missing buckets.
  It can refuse a request, lose its answer, or answer 500, 503 `SlowDown`
  or an `<Error>` in a 200.
- [tests/s3_object_store_test.cc](../tests/s3_object_store_test.cc): the
  requests of each call, multipart uploads (abandoned, failed, completed
  twice, their parts in parallel), deletions of many objects (in batches,
  partly refused, on a service without them), signed and unsigned bodies,
  retries and their waits, lost answers, a clock that is off,
  credentials that change, the statuses of error answers, answers that
  cannot be trusted, the part limit, `CheckConditionalWrites`. With
  libcurl, the same service over TCP
  ([tests/http_test_server.h](../tests/http_test_server.h)): connections
  closed before the request is read, before the answer and in the middle of
  it, concurrent requests, every client option.
- `ObjectStoreContractTest.IfAbsentIsDecidedForLargeObjectsToo` completes
  conditional uploads of 6 MiB, which are multipart uploads on every
  service: a smaller part than 5 MiB is refused.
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

## 8. Sharing a database, and fewer requests (phase 6, implemented)

Phase 6 lets other processes use a diskless database (6) while its writer
goes on: replicas read it, checkpoints keep a state, clones start from one.
It also makes requests rarer: compactions move tables instead of rewriting
them, and a disk cache answers repeated reads.

### 8.1. Delayed garbage collection

A reader other than the writer, a replica (8.2) or a read of an older
state, may still need an object that the writer no longer does. So the
writer deletes garbage only `object_gc_delay_ms` after it became garbage
(default 60,000, at most a week; 0 deletes it as soon as nothing in the
process reads it):

| Object | Garbage once |
|---|---|
| Table | a compaction replaced it, and no checkpoint names it (8.3) |
| Manifest | the same writer wrote a newer one |
| WAL objects with writes | the WAL start is past them |
| Fence | never (6.3) |

- **Every manifest holds the list** (tag 12): the kind, a range of numbers,
  and the moment the objects became garbage, in milliseconds of the
  writer's clock. A writer that takes the database over goes on with the
  list, so it deletes what the writer before could not, at the moment that
  writer recorded.
- **A thread deletes** what is due, outside the mutex, and sleeps until the
  next entry is due, at most a minute. `Close` deletes what is due as well.
  All that is due goes in one `DeleteMany`, which on S3 is one request per
  1000 objects.
- **Not before the check.** The garbage that a manifest adds waits until
  the writer has listed `manifest/` after it and found no newer one (6.3):
  until then another writer may have taken over, and use it.
- **Not while read.** A table that a read of this process still uses, an
  iterator for instance, is kept until the read ends; the thread looks
  again every 100 ms.
- **Not while uploaded.** A WAL object whose upload is in flight is not
  deleted: the upload would create it again.
- A failed delete is tried again a second later; an object that cannot be
  deleted keeps no other one. An entry that names what
  the state uses (the engine never writes one) is dropped, and nothing is
  deleted for it.
- The clocks of the writers that follow one another should agree to well
  within the delay: one ahead deletes earlier, by the difference. One
  behind finds garbage from the future, as after a clock that stepped back:
  it counts from that moment on, so it waits at most the delay again.

### 8.2. Read-only replicas

```cpp
lsm::Options options;
options.object_store = store.get();
options.object_prefix = "databases/orders/";
options.read_only = true;
options.replica_refresh_ms = 1000;  // the default; 0: only on Refresh()
options.replica_min_refresh_ms = 1000;  // the default
std::unique_ptr<lsm::StorageEngine> replica;
s = lsm::StorageEngine::Open("", options, &replica);
```

A replica takes nothing over and writes nothing, so any number of them can
run beside the writer, on any machine
([src/db/db_replica.cc](../src/db/db_replica.cc)):

- **`Open`** reads the newest manifest, opens its tables, and builds a
  MemTable from the WAL objects from the manifest's WAL start on.
- **It catches up** in the background, and on `Refresh`. It lists
  `manifest/` after its own; if there is a newer one, it follows the newest:
  it opens the new tables, keeps open those it shares with the old state,
  and builds its MemTable again from the WAL objects it has read. Then it
  reads the WAL objects after the last one it read.
- **One listing.** At S3 a listing costs about as much as twelve GETs. The ids
  of WAL objects have no gaps, so in the background the replica does not list
  `wal/`: it asks for the next object by its key, until there is none. After
  16 objects it lists the rest, so that a catch-up ends however fast the
  writer uploads. A GET that finds nothing cannot tell a lost object from one
  not written yet, so `Open` and `Refresh` still list `wal/`, and report a
  lost object as `Corruption`. `manifest/` is always listed: a late replica
  may find the manifest after its own deleted already.
- **The interval** is `replica_min_refresh_ms` after a catch-up that found
  something new, and doubles after each one that did not, up to
  `replica_refresh_ms`. The two are equal by default, so the interval is
  fixed until the application raises `replica_refresh_ms`: say 30 s for a
  database that is quiet for hours. A write after a quiet period may then
  stay unseen that long, and the writer's `object_gc_delay_ms` must exceed
  it.
- **Sequence numbers** are not in the WAL: a write gets the next number
  after the last write of its manifest, at the replica as at the writer. A
  replica publishes a new last number only with the state that holds it, so
  a read never pairs a new table with an old number, which a compaction may
  have left without a version of a key.
- **What it sees**: the writes that the writer has uploaded; with
  `sync_wal` on the writer, every write that returned. A read that starts
  after `Refresh` returned sees every write uploaded when `Refresh` started.
  Iterators keep their state across catch-ups.
- **A late replica** finds a WAL object or a table deleted. Then a newer
  manifest exists, and it follows that one instead. The writer's
  `object_gc_delay_ms` must be longer than `replica_refresh_ms` and than
  the longest read of a replica; a read that still finds a table gone fails
  with `Corruption`, naming it.
- After a takeover, a replica follows the new writer. Writes,
  `FlushMemTable` and `CompactAll` return `NotSupported`.

### 8.3. Checkpoints

```cpp
s = db->CreateCheckpoint("before-migration");  // through the writer

options.read_only = true;
options.checkpoint = "before-migration";  // a replica of it
s = lsm::StorageEngine::Open("", options, &snapshot);

std::vector<std::string> names;
s = db->ListCheckpoints(&names);  // in byte order
s = db->DeleteCheckpoint("before-migration");
```

A checkpoint is a state that stays: the object
`<prefix>checkpoint/<name>`, a manifest object whose tables hold the whole
state, with no WAL to replay and no garbage
([src/db/db_checkpoint.cc](../src/db/db_checkpoint.cc)). `CreateCheckpoint`
flushes the MemTable first, so the tables hold every write that returned
before the call. A name is 1 to 128 letters, digits, `.`, `_` and `-`, the
first a letter or a digit; a name that is taken is `AlreadyExists`.

- **The writer keeps the tables of every checkpoint it knows of**, also
  once a compaction made them garbage: garbage collection skips them. When
  the checkpoint is deleted, their delay starts again from the deletion,
  since a replica of the checkpoint may still read them.
- **It knows of the checkpoints by listing them**: at `Open`, when it
  deletes one, and, while it knows of any, every `object_gc_delay_ms` (at
  least a second, at most a minute). So it learns of a checkpoint deleted
  through a replica, or by a clone (8.4). A checkpoint that cannot be read
  stops `Open` with `Corruption`, naming it; a replica can delete it.
- **A writer that was taken over** may write a checkpoint after the new
  writer listed them, which then does not keep its tables. So after the
  write, the writer checks that no newer manifest exists; if one does, it
  deletes the checkpoint and returns `Fenced`. A manifest that a
  background thread of its own wrote during the check does not count: it checks again
  after that one.
- A write whose answer was lost is read back. After a failed attempt the
  writer keeps the tables until an attempt succeeds, until
  `DeleteCheckpoint` deletes that name, or until it is opened again: the
  write may still arrive, so a listing that lacks it changes nothing.
- A replica of a checkpoint reads a state that never changes: it has
  nothing to catch up, and runs no thread.

### 8.4. Clones

```cpp
lsm::Options clone = options;
clone.object_prefix = "databases/orders-test/";
s = lsm::StorageEngine::CloneCheckpoint(clone, "databases/orders/",
                                        "before-migration");
s = lsm::StorageEngine::Open("", clone, &db);  // a database of its own
```

A clone is a new database that starts with the state of a checkpoint of
another one, its source, in the same store. It copies no table: it reads
the source's tables where they are, and writes its own under its prefix
([src/db/clone.cc](../src/db/clone.cc)).

- **Its manifest** gives each table of the checkpoint a number of its own,
  from 2 on, and records for each its **origin** and its number there (tags
  13 and 14). Its own tables get later numbers. A clone of a clone has
  tables of several origins: the source, and the databases that the
  source's tables came from.
- **An anchor in each origin** keeps the tables for the clone: the
  checkpoint `clone-<id of the clone>`. In the source it is a copy of the
  checkpoint; in an origin of the source, a copy of the source's anchor
  there. Since an origin's writer learns of a deletion only by listing
  (8.3), the clone then checks that each original is still there as it was;
  otherwise it deletes its copies and fails with `InvalidArgument`. Last,
  the clone's first manifest, written in `kIfAbsent` mode, makes the clone,
  and fails if the prefix holds a database. A database made at the prefix
  meanwhile may have deleted its first manifest already, so the clone then
  reads the newest manifest after its own, if any: one of the clone (a
  writer opened it already) is fine, one of another database fails the
  clone, which deletes its manifest and its anchors.
- **The clone lets go** of a table of an origin like any garbage, but only
  forgets it. Once neither its state nor a checkpoint of its own uses a
  table of an origin, it deletes its anchor there, and the origin's writer
  deletes those tables after its own delay.
- Checkpoints, replicas and clones of a clone work as for any database.

### 8.5. Compaction that weighs requests

In an object store, a rewrite of a table costs a read and a write of all of
it. So there a compaction moves a Level-0 table into Level 1 as it is, with
no request, when it overlaps no other Level-0 table, no Level-1 table, and
not the range that the merge of the other inputs covers
([src/compaction/compaction.cc](../src/compaction/compaction.cc)). Tables
of the levels below move by the rule of 9.2, also in a directory. The
manifest records a move as a delete and an add of the same table, which is
not garbage. `EngineStats::compaction_tables_moved` counts the moves, and
`lsm_cli stats` prints them.

### 8.6. A disk cache

[include/lsm/cached_object_store.h](../include/lsm/cached_object_store.h)
wraps any store in a cache of chunks of its objects on a local disk:

```cpp
lsm::DiskCacheOptions cache;
cache.dir = "/var/cache/orders";
cache.capacity = uint64_t{100} << 30;  // 100 GiB
std::unique_ptr<lsm::CachedObjectStore> cached;
s = lsm::NewCachedObjectStore(s3.get(), cache, &cached);
options.object_store = cached.get();
```

- **Reads** are widened to whole chunks (`chunk_size`, 1 MiB by default).
  The chunks on the disk are read there; each run of missing ones is one
  range request, and its chunks are kept. A chunk is a file: its bytes and
  their CRC-32. One that cannot be read back intact is requested again.
  Once a read reached the end of an object, the cache knows its size and
  answers `GetSize`.
- **Writes** go to the store. One that succeeds keeps the new object
  (`cache_writes`), so a compaction reads from the disk what a flush wrote.
- **Room**: at most `capacity` bytes of chunks; the least recently used go
  first. A file that a read still uses goes when the read ends.
- **One version per read.** A write or a delete through the cache drops
  the chunks of its key. A read that ran while a write or a delete of its
  key was under way may hold bytes of two versions: it is dropped, and the
  range is read from the store in one request. So the contract of 4.1 holds
  for the cache, and the contract tests run against it.
- **Only keys that nobody else changes.** A write or a delete that bypasses
  the cache is not seen while the key's chunks are on the disk. By default
  only tables are cached: a table is written once, under a number that is
  never used again. Manifests, WAL objects and checkpoints are not.
  Deleting a database and creating another at its prefix breaks the rule
  while a cache of the old one is open.
- **It starts empty**: a cache deletes the chunks left in its directory
  when it opens, and its own when it is destroyed, because a cache kept
  across restarts could not know whether another process replaced one of
  its keys meanwhile. One cache at a time uses a directory (a lock file).
- A disk that fails or is full only makes the cache keep less
  (`DiskCacheStats::disk_errors`).

### 8.7. What it costs

| Operation | Requests |
|---|---|
| Garbage collection | a DELETE per table and per manifest; for a range of WAL objects, a listing and a DELETE per object with writes |
| A replica catching up in the background | a listing of `manifest/` and a GET that finds no WAL object, every `replica_min_refresh_ms` to `replica_refresh_ms`; a GET per new WAL object, and a listing of `wal/` if there are 16 or more; for a new manifest, a GET, and one GET per new table (5.3) |
| `Refresh` | the same, but always a listing of `wal/`, and no GET that finds nothing |
| `CreateCheckpoint` | a flush, a PUT, a listing of `manifest/` |
| `DeleteCheckpoint` | a DELETE; through the writer, a listing of `checkpoint/` and a GET of each checkpoint it does not know |
| `ListCheckpoints` | a listing of `checkpoint/` |
| A writer that knows of checkpoints | a listing of `checkpoint/` every `object_gc_delay_ms` (1 to 60 s) |
| `CloneCheckpoint` | a GET of the checkpoint; per origin, a PUT of the anchor and a GET to check the original, and a GET of the source's anchor in the origins beyond the source; a listing and a HEAD at the new prefix; a PUT of the manifest and a listing after it (a GET if there is a newer one) |
| A table that a compaction moves | none |
| A read of chunks on the disk | none |

Compression makes the tables, and so the storage and the traffic, smaller:
`Options::compression` = `kZstd` ([DESIGN.md](DESIGN.md), 9.2, item 43). The
chunks of a disk cache hold the tables as they are stored.

### 8.8. Limits of this phase

- A replica learns of new writes by polling; a refresh interval of a
  second costs a listing and a GET a second for each replica.
- The delay of garbage collection counts on the clocks of the writers.
- The disk cache starts empty after every restart (8.6).
- A clone lives in the store of its source: a clone into another store
  would have to copy the tables.
- Checkpoints, replicas and clones need a diskless database.

### 8.9. Tests

- [tests/engine_diskless_test.cc](../tests/engine_diskless_test.cc): the
  delay, and that every manifest records the garbage; a later `Open`
  deletes what an earlier writer left; a table that a read uses is kept
  until the read ends; garbage of a manifest not checked yet waits for the
  check; garbage from the future waits no longer than the delay; a failed
  delete is tried again; a list that names what the state uses deletes
  nothing; a compaction moves the tables that overlap nothing.
- [tests/engine_replica_test.cc](../tests/engine_replica_test.cc): a
  replica reads what was uploaded and catches up on `Refresh` and in the
  background, follows flushes, compactions and the next writer, writes
  nothing, keeps its iterators, follows a newer manifest when it is late,
  keeps its state when a WAL object is lost, and its readers see a prefix of
  the writes while it catches up; each request of a catch-up fails in turn;
  a damaged WAL object or manifest, a table gone and a WAL object of an
  earlier epoch are `Corruption` naming the object (for a table, its
  manifest); a manifest, a table or a WAL object deleted just before the
  replica reads it means a newer manifest.
- [tests/engine_checkpoint_test.cc](../tests/engine_checkpoint_test.cc):
  a replica reads a checkpoint while the writer goes on; deleting one lets
  its tables go, after the delay from the deletion, also through a replica;
  a copy made before the deletion keeps them; a writer taken over deletes
  the checkpoint it wrote; a failed attempt, whose tables outlive the
  listings that lack it, and a lost answer; a damaged
  checkpoint, one that is no state and one whose tables are gone; a name
  that another process took; a checkpoint deleted while the writer lists
  them; checkpoints made while writes go on hold a prefix of them.
- [tests/engine_clone_test.cc](../tests/engine_clone_test.cc): a clone
  starts with the checkpoint and goes its own way; the source keeps the
  tables for it; a clone of a clone keeps tables in each origin, with its
  own anchors; replicas of a clone; a checkpoint deleted while it is cloned
  fails the clone, and so does one replaced by another state; a failed
  anchor leaves nothing; what is checked before anything is written; a
  database made at the prefix meanwhile fails the clone, while a writer
  that opens the clone at once does not.
- [tests/compaction_test.cc](../tests/compaction_test.cc): which tables
  move and which are merged.
- [tests/cached_object_store_test.cc](../tests/cached_object_store_test.cc):
  the requests that the cache saves, chunks and runs, the end of an object,
  writes kept or not, writes and deletes that drop chunks, failed and
  refused writes, eviction, a damaged and a failing disk, the directory,
  reads while the object changes, three races held at the exact moment, and
  the engine opened again on the cache reading no table from the store.
  The object store contract tests run against the cache too.
- [tests/version_test.cc](../tests/version_test.cc): tags 12, 13 and 14.
- The engine properties delete garbage at once or after 1 or 20 ms;
  `lsm_crashtest` keeps it for a second, so a later run deletes what an
  earlier one left.
- The crash test of 6.7 now counts a write as acknowledged only if it
  returned before the crash. Before, the count stopped after the copy of
  the objects, so a write that returned during the copy counted, while its
  WAL object was not in the copy: under load the test failed, though the
  engine was right.
- Two defects that the tests of the races found: a replica that found a
  WAL object deleted between its listing and its read returned `NotFound`
  instead of following the newer manifest; and a clone succeeded while a
  database made at its prefix meanwhile, with no delay, had deleted its
  first manifest already (8.4).
- A third defect showed in CI, under Valgrind, which slows the tests down:
  a listing of the checkpoints a second after a failed `CreateCheckpoint`
  let the tables of that attempt go, though its write could still arrive
  (8.3). Now only checkpoints that existed are let go when a listing lacks
  them.
- The next run there found a fourth: a flush that ended while
  `CreateCheckpoint` checked for a newer manifest wrote one, which the check
  took for another writer's. The writer deleted its checkpoint and was
  `Fenced` for good, with nobody else there. Two tests hold a flush, and a
  flush and then a takeover, at that moment.
- A fifth came from a machine whose clock steps back half a second twice a
  minute: what had become garbage before a step was from the future after
  it, and stayed until the clock had caught up, also with no delay (8.1).
- The fault-injecting store calls its hook outside its lock, and the hook
  may now be set while the engine's threads make requests: TSan found a
  test that set it while the garbage collector deleted.

## 9. Levels and parallel compaction (phase 7, implemented)

Until this phase the engine had two levels. A compaction took all of Level 0
and every Level-1 table that it overlapped, so with random keys each one
rewrote the whole database: with the default Level 0 of 16 MiB, a database
of 10 GiB wrote every byte about 640 times. One thread did every flush and
every compaction, so a flush waited for a long compaction, and writers with
it. Now the cost of a write grows with the number of levels, not with the
size of the database.

### 9.1. Levels

There are seven levels (`kNumLevels`). Level 0 holds flushed tables, which may overlap. In
each level from 1 to 6 the tables are sorted and disjoint, and a user key
appears at most once. For one key a lower level number means newer data; a
read asks the levels in that order and stops at the first answer, so it
probes at most one table (its filter first) in each level below 0.

| Level | Target size |
|---|---|
| 0 | `level0_compaction_trigger` tables |
| 1 | `level1_size` |
| *n* + 1 | `level_size_multiplier` (10) times Level *n* |
| 6 | none: it is the last |

`level1_size` not set means the larger of what a compaction of Level 0
brings, `level0_compaction_trigger * write_buffer_size`, and
`target_file_size`: 16 MiB in a directory and 64 MiB in an object store. A
Level 1 much larger than Level 0 would make that one step expensive again.

**Expected cost.** A byte is written once by the flush, about
1 + `level1_size` / (size of Level 0) times into Level 1, and at most about
1 + multiplier times into each level below. That is a sum over the levels
that hold data, whose number grows with the logarithm of the size, instead
of a cost in proportion to the size.

### 9.2. What a compaction takes

Each level has a score: the number of its tables over the trigger (Level 0),
or its size over its target. Tables that a running compaction reads do not
count. The level with the highest score of 1 or more is compacted into the
next one:

- **From Level 0**: all of its tables, as before, with the Level-1 tables that
  overlap them. One such compaction runs at a time. A flush may add newer
  tables meanwhile; they stay.
- **From Level *n* >= 1**: one table, with the tables of Level *n* + 1 that
  overlap it. The one whose overlap is smallest in proportion to its size
  is taken: that is the cheapest way to make room, and it needs no cursor in
  the manifest.
- **Moves**: a table of Level *n* >= 1 that overlaps nothing in the next
  level moves there as it is, in a directory too: it costs an edit of the
  manifest. All the moves that bring the level back to its target go into
  one edit. From Level 0 the rules of 8.5 stay.

`CompactAll` flushes, and then compacts each level into the next, down to
the deepest one that holds data. If nothing is written meanwhile, every key
has one version in the end. A tombstone may be left, which hides nothing: a
table that moves keeps the ones it has. While `CompactAll` prepares a step,
no other compaction starts; while it runs one, others may, by the rules of
9.4.

### 9.3. When a tombstone may go

A compaction keeps the newest version of each key among its inputs. If that
is a tombstone, an older version may be in a level below the output, and
would come back to life without it. So a tombstone is dropped only if no
table in the levels below the output level covers its key. It is enough to
ask the Version that the compaction started from: data moves only
downwards, and every table that could bring an older version of the key into
those levels meanwhile overlaps the compaction, which has it as an input.

Older versions among the inputs are dropped as before. A reader pins its tables
before it takes its sequence number, so what a compaction drops is shadowed
for it by a newer version (`DBImpl::PinSnapshot`); the number of levels does
not matter to that.

### 9.4. Threads

One thread flushes, and `max_background_compactions` (2) threads compact. A
flush never waits for a compaction any more, except at
`level0_stop_writes_trigger`.

Two compactions may run at once if

1. they have no input table in common, and
2. when they write to the same level, the key ranges that they may write
   (from the smallest to the largest key of all their inputs) are disjoint.

The second rule keeps every level disjoint. What runs is kept in memory under
the engine's mutex; a crash leaves output tables that no manifest names,
which the next `Open` deletes, as before.

Level 0 goes first: while it has reached its trigger and has to wait for a
compaction from Level 1, no other compaction from Level 1 starts, or a
steady stream of them could keep it waiting until writers stop.

Every change of the state still goes through `LogAndApply` under the mutex,
one at a time. What several threads needed:

- An edit deletes its inputs from the *current* Version, not from the one
  that the compaction started with.
- `ConfirmGarbage` releases the mutex while it lists the manifests. Another
  thread may write a manifest meanwhile, and what that one made garbage is
  not covered by the listing. So a check confirms only the garbage of the
  manifests that existed when it began.
- An error of any thread stops them all (`bg_error_`): the ones that are
  still running change nothing any more. `Close` waits for all of them.

What moves only is not a running compaction: it is done as soon as its edit
is applied, without releasing the mutex.

A diskless database holds a table in memory until it is uploaded: one
`target_file_size` per running compaction.

### 9.5. Reading ahead

A compaction reads its inputs from start to end. In an object store it used
to ask for 1 MiB at a time and wait for each answer. Now each input keeps two
windows: while the merge consumes one, a thread fetches the next
([src/sstable/prefetching_file.h](../src/sstable/prefetching_file.h)). The
first windows of all Level-0 tables are fetched at the same time. A window
is 4 MiB, or less with many inputs: all windows of a compaction share 32 MiB,
so twelve tables of Level 0 do not take more memory than two of Level 1. In a
directory the system reads ahead by itself, and nothing changes.

### 9.6. Databases of earlier versions

The manifest records the level of each table already, so its format does not
change. A database with two levels opens as it is. Its Level 1 is probably
far above its target; the tables move down without being rewritten, because
the levels below are empty.

The other way does not work: an earlier version reports a table in Level 2 or
deeper as `Corruption` of the manifest. That includes replicas, so they are
upgraded before the writer.

### 9.7. Tests and the benchmark

- [tests/compaction_test.cc](../tests/compaction_test.cc), `PickTest`: the
  limits, the choice of the level and the table, moves, the rules of 9.4 and
  the tombstone rule, each with the case that a wrong rule gets wrong.
- [tests/engine_levels_test.cc](../tests/engine_levels_test.cc): random
  writes and deletes with small levels, so that they reach Level 3 and
  deeper, with one and four threads, in a directory and in a store; a
  tombstone over a version five levels down; compactions held at their first
  read, to see that three run at once, that `CompactAll` waits for them and
  that an error of one stops the others; the requests of a compaction that
  reads ahead; write amplification; and a database that the version before
  this phase wrote
  ([tests/two_level_database.h](../tests/two_level_database.h)).
- `DisklessTest.GarbageOfAManifestWrittenDuringACheckWaits`: the garbage rule
  of 9.4.
- [tests/prefetching_file_test.cc](../tests/prefetching_file_test.cc): one
  window ahead, reads of any size, errors.
- The properties of the engine draw `level1_size`, the multiplier and one to
  four threads; `lsm_crashtest` and `lsm_soak` run with small levels.

`lsm_bench` measures the write amplification (B-04): the bytes that flushes
and compactions write, per byte that the flushes write. The keys are random,
and Level 0 is compacted at 1 MiB, so 256 MB here have as many levels as
4 GB with the default options in a directory. "Two levels" is an estimate of
what the engine wrote before: each compaction rewrites the data of half the
final size on average.

| Data | Amplification | Two levels | MB in Levels 1, 2, 3, 4 |
|---|---|---|---|
| 4 MB | 3.0 | 4 | 0.8, 3.2 |
| 16 MB | 5.2 | 10 | 1.0, 10.3, 5.6 |
| 64 MB | 7.5 | 35 | 0.8, 10.3, 56.6 |
| 256 MB | 10.4 | 134 | 0.8, 10.4, 104.7, 153.7 |

Four times the data adds two to three to the amplification, while with two
levels it multiplies it by almost four.
### 9.8. Not in this phase

- Splitting one compaction among threads, by key ranges.
- Slowing writers down before Level 0 stops them.
- Manifests that hold only changes: each manifest object of a diskless
  database still names every table, about 100 bytes each.

## 10. Roadmap

| Phase | Content | Status |
|---|---|---|
| 1 | `ObjectStore` interface, memory and local stores, fault injection, contract tests | **Done** |
| 2 | Atomic write batches (`WriteBatch`): several keys in one WAL record (WAL format version 2) | **Done** |
| 3 | Tables in the object store: uploaded when finished, read by range through the block cache; WAL and MANIFEST stay on the local disk | **Done** (5) |
| 4 | Manifests and WAL in the object store with epochs and fencing (3.4); the local disk becomes optional | **Done** (6) |
| 5 | S3 store: HTTP client, Signature V4, conditional and multipart uploads, retries with backoff; libcurl as an optional dependency; CI against a fake S3 service over TCP, and against a real one when configured | **Done** (7) |
| 6 | Disk cache, delayed garbage collection, read-only replicas, checkpoints and clones, compaction that weighs request costs | **Done** (8) |
| 7 | Seven levels, compactions of one table that run in parallel, reading ahead | **Done** (9) |

## 11. Open questions

- Whether a WAL group should also be uploaded once it reaches a size, not
  only after `wal_upload_interval_ms`.
- Which S3-compatible services honour `If-None-Match: *` in fact, on both
  `PUT` and the complete of a multipart upload. 7.4 lists what they
  document; the job `s3-service` has to confirm it for each of them.
- How a reader learns about new manifests: by polling `List`, or by a
  notification the writer publishes.
- How the disk cache could survive a restart (8.6). It would need keys that
  no object ever reuses, e.g. tables named by the database's id and a
  number, or a cheap way to tell that an object is still the one it cached.
