# ObjectLSM

An embedded LSM-tree key-value storage engine written in C++20 that keeps
its data in an object store such as Amazon S3, or in a directory on a local
disk. It has no runtime dependencies (libcurl is optional, for the S3 store, as
are LZ4 and zstd, for compressed tables).

The design document is [docs/DESIGN.md](docs/DESIGN.md).
Section 9 of it records what is implemented, the decisions and format
details fixed during implementation, the mapping of tests to the
verification catalogue, and the results of the quality gates.

The engine is moving its storage to object stores such as Amazon S3: see
[docs/OBJECT_STORE.md](docs/OBJECT_STORE.md) for the design and the roadmap.
Its six phases are implemented: the object store interface, atomic write
batches, tables kept in an object store, a database that lives only in an
object store, with a single writer that fences the one before, the store on
Amazon S3 and S3-compatible services, and then read-only replicas,
checkpoints, clones, delayed garbage collection, cheaper compactions and a
disk cache.

## Status

All milestones **M0–M5** of the design are implemented:

| Module | Contents |
|---|---|
| `src/util/` | Status, varint/fixed coding, CRC32 (IEEE 802.3), MurmurHash3, arena, a `shared_ptr` with lock-free loads (hazard pointers) |
| `src/env/` | File system abstraction with a documented contract: real files (`Env::Default()`) and in-memory (`NewMemEnv()`) |
| `src/objstore/` | Object store abstraction ([include/lsm/object_store.h](include/lsm/object_store.h)) with atomic and conditional writes: in memory (`NewMemObjectStore()`), in a local directory (`NewLocalObjectStore()`) and in an S3 bucket (`NewS3ObjectStore()`, [include/lsm/s3_object_store.h](include/lsm/s3_object_store.h)): Signature V4, multipart uploads, retries; HTTP through [include/lsm/http.h](include/lsm/http.h), with a libcurl client; a disk cache in front of any of them (`NewCachedObjectStore()`, [include/lsm/cached_object_store.h](include/lsm/cached_object_store.h)) |
| `src/format/` | Internal keys (user key, sequence number, type) and their order |
| `src/memtable/` | Concurrent SkipList (p = 1/4, max height 16, bidirectional iterators); MemTable with tombstones and a flush threshold |
| `src/wal/` | Write-ahead log writer and reader: versioned file header, header and record CRCs, torn-tail detection, batch records |
| `src/filter/` | Bloom filter: 10 bits/key and 7 probes using Kirsch–Mitzenmacher double hashing |
| `src/cache/` | Sharded LRU block cache (hash table + intrusive doubly linked list); cache of open table files (`max_open_files`) |
| `src/sstable/` | Prefix-compressed data blocks with restart points, optionally compressed with LZ4 or zstd; index, filter and a versioned footer; table builder and reader; buffered reads with readahead, and windows fetched ahead for compactions |
| `src/compaction/` | K-way merging iterator, compaction iterator, the choice of what to compact among seven levels, and which compactions may run at once; tables that overlap nothing move instead of being rewritten |
| `src/db/` | File names, flush, MANIFEST/CURRENT (`VersionSet`), WAL replay (`recovery`), the `StorageEngine` (`DBImpl`) with a flush thread and compaction threads, snapshot iterators, `WriteBatch`, tables in an object store (`table_store`), the manifests and WAL objects of a diskless database (`object_log`), its garbage collection, read-only replicas (`db_replica`), checkpoints (`checkpoint`, `db_checkpoint`) and clones (`clone`) |

The public API is in [include/lsm/db.h](include/lsm/db.h):

```cpp
std::unique_ptr<lsm::StorageEngine> db;
lsm::Options options;  // 4 MB MemTable, 4 KB blocks (16 KB in an object store),
                       // 32 MB cache, 10 bloom bits/key
lsm::Status s = lsm::StorageEngine::Open("/path/to/db", options, &db);
s = db->Put("key", "value");
std::string value;
s = db->Get("key", &value);           // OK, or NotFound
s = db->Delete("key");
lsm::WriteBatch batch;                // atomic: all of it or none, also after a crash
s = batch.Put("a", "1");
s = batch.Delete("b");
s = db->Write(batch);
for (auto it = db->Scan("a", "m"); it->Valid(); it->Next()) {  // [a, m)
  // it->key(), it->value(); check it->status() at the end
}
s = db->Close();
```

Every method may be called from any number of threads. A read sees the
state of one moment, and `Get` takes no lock to pin it. Keys are ordered
bytewise, or by a `Comparator` of yours; `Scan` and the iterators return them
in that order. The contracts are in the comments of
[include/lsm/](include/lsm/), each option with its range.

`Open` refuses a database that lost a file, or whose files do not fit
together, with `Corruption` and the name of the file, and changes nothing.
The end of the newest log may be cut off: that is what a crash leaves. Files
in the directory that the engine did not write are ignored and kept.

Logs and manifests are written in WAL format version 2, which added the
records of write batches. This version reads databases of the version before
it; that one refuses a database once this version has opened it, with
`NotSupported`.

## Using it in your project

You need CMake ≥ 3.21 and a C++20 compiler. Let CMake download and build
the library with your project:

```cmake
include(FetchContent)
FetchContent_Declare(objectlsm
  GIT_REPOSITORY https://github.com/denhlushkov/lsm-hdv.git
  GIT_TAG        <a tag or a commit>)
FetchContent_MakeAvailable(objectlsm)

target_link_libraries(my_program PRIVATE objectlsm::lsm)
```

Your project gets the library only: its tests, fuzz targets, benchmarks,
tools and install rules are off, and the build type stays yours. To install
the library with your project, set `LSM_INSTALL` to `ON`.

Or install it once, and find it:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/objectlsm
cmake --build build --target lsm
cmake --install build --component objectlsm
```

```cmake
find_package(objectlsm 0.2 REQUIRED)  # with CMAKE_PREFIX_PATH=/opt/objectlsm
target_link_libraries(my_program PRIVATE objectlsm::lsm)
```

Before 1.0, `find_package` takes only the minor version it asks for. A
library built with libcurl, LZ4 or zstd (`LSM_WITH_CURL`, `LSM_WITH_LZ4`,
`LSM_WITH_ZSTD`) needs them in the project that uses it too. [examples/consumer/](examples/consumer/) is a small
project that does both; `cmake -P scripts/consumer_test.cmake` builds and
runs it both ways, and so does CI.

## Tables in an object store

With `Options::object_store` set, every table is an object of that store,
under `Options::object_prefix`. The WAL and the manifest stay in the
directory:

```cpp
std::unique_ptr<lsm::ObjectStore> store;
s = lsm::NewLocalObjectStore("/mnt/shared/objects", &store);  // or S3: below
lsm::Options options;
options.object_store = store.get();
options.object_prefix = "databases/orders/";  // empty, or ending in "/"
s = lsm::StorageEngine::Open("/var/lib/orders", options, &db);
```

A table is written to the directory first, checked, then uploaded whole as
`<prefix>sst/000123.sst`, and the local copy is removed. Reads are range
reads through the block cache. The index and filter of every table stay in
memory, so a lookup costs at most one request, and a key that is absent
usually none. Scans and compactions read ahead, up to 1 MiB at a time.

`<prefix>IDENTITY` names the database that owns the prefix. A second
database given the same prefix is refused with `InvalidArgument`; it cannot
delete the first one's tables. A database keeps its tables where it was
created: opening it with the other setting fails with `InvalidArgument`.
An engine of the version before this one refuses such a database too: its
manifest has a field that the older engine does not know (`Corruption`).

## A database without a directory

With an empty path, all of the database is objects of the store: the
tables, the manifests and the WAL. Nothing is written to a local disk:

```cpp
options.object_store = store.get();
options.object_prefix = "databases/orders/";
options.wal_upload_interval_ms = 100;  // the default
s = lsm::StorageEngine::Open("", options, &db);
```

Writes are collected in memory and uploaded as one WAL object per group: at
most once per `wal_upload_interval_ms`, or at once when `Sync` or `Close`
waits for them. Without `sync_wal` a write returns at once, and a crash of
the process loses the writes not uploaded yet; with `sync_wal` it returns
once its group is uploaded, and concurrent writes share one upload.

`Open` takes the database over: it writes the next manifest with the next
epoch, replays the WAL objects, and fences them with an empty one. A process
that had the database open before fails from then on with `Fenced`, and
none of its later writes reaches the database. Conditional writes
(`If-None-Match: *` in S3) are all it needs: no lock service and no lease.
The formats and the rules are in
[docs/OBJECT_STORE.md](docs/OBJECT_STORE.md), section 6.

## Objects in S3

`NewS3ObjectStore` keeps the objects in a bucket of Amazon S3 or of an
S3-compatible service. Both setups above work on it:

```cpp
lsm::S3Options s3;
s3.endpoint = "https://s3.eu-central-1.amazonaws.com";  // or "http://127.0.0.1:9000"
s3.region = "eu-central-1";
s3.bucket = "my-bucket";
s3.credentials = {access_key_id, secret_access_key, ""};
std::unique_ptr<lsm::ObjectStore> store;
s = lsm::NewS3ObjectStore(s3, &store);
s = lsm::CheckConditionalWrites(*store, "databases/orders/.check");
options.object_store = store.get();
```

The store signs its requests with Signature V4, uploads large objects in
parts (four at a time, `S3Options::upload_parallelism`), deletes up to 1000
objects per request, and retries what S3 asks it to retry, after random,
growing waits. Over `https`, `S3Options::sign_payload = false` saves hashing
the bodies.
It sends them through libcurl when the build has it (`LSM_WITH_CURL`), or
through any `lsm::HttpClient` passed in `S3Options::http`. A diskless
database needs conditional writes (`If-None-Match: *`), which some
S3-compatible services ignore: `CheckConditionalWrites` tells. Give the
bucket a lifecycle rule that aborts incomplete multipart uploads. The
details are in [docs/OBJECT_STORE.md](docs/OBJECT_STORE.md), section 7.

The object store contract and the engine tests also run against a real
service when these variables name it: `LSM_TEST_S3_ENDPOINT`,
`LSM_TEST_S3_BUCKET`, `LSM_TEST_S3_ACCESS_KEY`, `LSM_TEST_S3_SECRET_KEY`,
and optionally `LSM_TEST_S3_REGION` and `LSM_TEST_S3_VIRTUAL_HOSTED=1`.
They write under `lsm-test/` in the bucket and delete what they wrote:

```sh
build/tests/lsm_tests --gtest_filter='*s3_remote*'
```

`build/tests/lsm_fake_s3_server` serves the fake S3 of the tests on a local
port and prints those variables, for a run without a real service.

## Replicas, checkpoints, clones and a disk cache

A diskless database can be shared: other processes read it while its writer
goes on, and objects that no state needs any more are deleted only
`object_gc_delay_ms` (60 s by default) after that, so those readers find
them.

```cpp
// A read-only replica: it looks for changes at least every
// replica_refresh_ms (1 s by default; 0: only on Refresh).
lsm::Options replica = options;
replica.read_only = true;
s = lsm::StorageEngine::Open("", replica, &reader);

// A checkpoint: a state whose tables the writer keeps.
s = db->CreateCheckpoint("before-migration");
replica.checkpoint = "before-migration";  // a replica of that state

// A clone: a new database that starts from the checkpoint and reads its
// tables where they are, without copying one.
lsm::Options clone = options;
clone.object_prefix = "databases/orders-test/";
s = lsm::StorageEngine::CloneCheckpoint(clone, "databases/orders/",
                                        "before-migration");
```

With an object store, a compaction moves a table that overlaps nothing into
Level 1 instead of rewriting it. A disk cache in front of any store
(`NewCachedObjectStore`, [include/lsm/cached_object_store.h](include/lsm/cached_object_store.h))
keeps chunks of the tables on a local disk, so a range is requested once:

```cpp
lsm::DiskCacheOptions cache;
cache.dir = "/var/cache/orders";
cache.capacity = uint64_t{100} << 30;
std::unique_ptr<lsm::CachedObjectStore> cached;
s = lsm::NewCachedObjectStore(store.get(), cache, &cached);
options.object_store = cached.get();
```

The rules, the costs and the limits are in
[docs/OBJECT_STORE.md](docs/OBJECT_STORE.md), section 8.

## Building and testing

You need CMake ≥ 3.21 and a C++20 compiler (tested with GCC 16 / MinGW-w64
on Windows, and with GCC 11 and Clang 14 on Linux). The build fetches
GoogleTest and RapidCheck with git. Ninja is optional; any CMake generator
works.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # add -G Ninja if you have it
cmake --build build
ctest --test-dir build --output-on-failure
```

ctest runs the GoogleTest cases (`lsm_tests`), the RapidCheck properties
(`lsm_property_tests`), a smoke run of each of the 6 fuzz targets, and short
runs of the three tools on the real file system (see below). On Linux it also
runs `lsm_syscall_tests`: the engine on the real file system while each system
call in turn fails, or is the last one before the process dies. A few other
tests need a POSIX system too; on Windows they are left out. To replay a
failing property, pass the seed that RapidCheck prints:

```sh
RC_PARAMS="seed=123456789" build/tests/lsm_property_tests
```

Options:

| Option | Default | Meaning |
|---|---|---|
| `LSM_BUILD_TESTS` | `ON` * | Build the GoogleTest suite |
| `LSM_WITH_RAPIDCHECK` | `ON` | Build the property-based tests |
| `LSM_WITH_ROCKSDB` | `OFF` | Also compare range scans with RocksDB (D-02); needs its headers and library, e.g. `apt install librocksdb-dev` |
| `LSM_BUILD_FUZZERS` | `ON` * | Build the fuzz targets with a standalone driver (any compiler; runs in ctest) |
| `LSM_LIBFUZZER` | `OFF` | Also build libFuzzer binaries of the fuzz targets (clang) |
| `LSM_BUILD_BENCHMARKS` | `ON` * | Build `bench/lsm_bench` (B-01…B-04) |
| `LSM_BUILD_TOOLS` | `ON` * | Build `lsm_cli`, `lsm_crashtest` and `lsm_soak` (`tools/`) |
| `LSM_INSTALL` | `ON` * | Install the library, its headers and its CMake package |
| `LSM_COVERAGE` | `OFF` | Instrument for coverage: `llvm-cov` with clang, `gcov` with GCC |
| `LSM_MULL` | `OFF` | Mutation testing of the core library with Mull (clang); set `LSM_MULL_PLUGIN` to the Mull IR frontend |
| `LSM_SANITIZE` | empty | Sanitizers to enable, e.g. `address,undefined` or `thread` (GCC/Clang) |
| `LSM_WERROR` | `OFF` | Treat warnings as errors |
| `LSM_WITH_CURL` | `AUTO` | The libcurl client of the S3 store: `AUTO` builds it if CMake finds libcurl (e.g. `apt install libcurl4-openssl-dev`), `ON` requires it, `OFF` leaves it out |
| `LSM_WITH_LZ4`, `LSM_WITH_ZSTD` | `AUTO` | The codecs of `Options::compression`, in the same way (e.g. `apt install liblz4-dev libzstd-dev`) |

\* `OFF` in a project that takes the library in with `FetchContent` or
`add_subdirectory`.

On Linux, sanitizer runs may need address-space randomization turned off:
`setarch "$(uname -m)" -R ctest --test-dir build`. `scripts/valgrind.sh build`
runs every test program of a Debug build under Valgrind (memcheck).

The sources are formatted with clang-format 14 ([.clang-format](.clang-format),
Google style); CI checks it.

## Testing in a real environment

The unit tests run mostly on an in-memory file system, which makes their
crash and fault loops exhaustive. The programs in [tools/](tools/) run the
engine on the real file system, in real processes. They work the same on
Windows and Linux, and are built into `build/tools/`.

**Use it by hand** with `lsm_cli`. Give it a command, or none for an
interactive shell:

```sh
lsm_cli C:/data/mydb put city Kyiv
lsm_cli C:/data/mydb get city
lsm_cli C:/data/mydb              # interactive: put, get, del, scan, count,
                                  # stats, flush, compact, check, help, quit
```

`put KEY VALUE` needs both arguments. To store an empty value, pass `""` as
the argument, or type `put KEY` and one space in the interactive shell;
`put KEY` alone prints the usage in both modes.

**Kill a writer at random moments** with `lsm_crashtest`:

```sh
lsm_crashtest loop --rounds=200             # kill after 20-1000 ms, 200 times
lsm_crashtest loop --rounds=50 --sync       # with fsync after every write
lsm_crashtest loop --rounds=50 --objects    # tables in a local object store
lsm_crashtest loop --rounds=50 --diskless   # all of it in a local object store
```

Each round starts a writer process. The writer runs puts and deletes with
small MemTables, so flushes and compactions run all the time, and records
every operation that returned OK. The loop kills the writer hard
(`TerminateProcess` on Windows, `SIGKILL` on Linux), reopens the database,
and checks it:

- every acknowledged write is there, plus at most the one in flight;
- nothing else is there;
- `Get` agrees for every key, and `CheckInvariants` passes.

A kill can land anywhere: in recovery, in a write, a flush, a compaction or
a manifest update. If a round fails, the directory is kept, and you can
inspect it with `lsm_cli DIR/db` or re-run `lsm_crashtest check`.

**Run a long workload** with `lsm_soak`. It runs random puts, deletes, gets
and scans on disk, compares every result with a `std::map`, and reopens the
engine regularly:

```sh
lsm_soak --seconds=3600 --keys=200000       # an hour; prints progress every 10 s
```

Watch the printed throughput and directory size. A run that slows down or
keeps growing points to a leak of files or memory.

**Power cuts.** A killed process cannot lose data that the OS already holds;
only a power cut can. To test one, use a virtual machine:

1. Inside the VM, start a writer: `lsm_crashtest write --dir=/data/pc --start=0 --sync`.
   It fsyncs every write, then fsyncs a line for it in `/data/pc/acks.txt`.
2. After a few seconds, turn the VM off hard (Hyper-V "Turn Off", VirtualBox
   "Power off"; not a shutdown).
3. Boot the VM and run `lsm_crashtest check --dir=/data/pc`. It reads the
   count from `acks.txt` and fails if any acknowledged write was lost.

## Fuzzing

Each target in [fuzz/](fuzz/) (`wal_reader`, `block`, `table`,
`version_edit`, `recovery`, `s3_xml`) checks a status oracle, not only the
absence of crashes. With clang:

```sh
cmake -S . -B build-fuzz -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_COMPILER=clang++ \
      -DLSM_LIBFUZZER=ON -DLSM_SANITIZE=address,undefined -DLSM_BUILD_TESTS=OFF
cmake --build build-fuzz
build-fuzz/fuzz/fuzz_table_standalone --write-seeds=corpus/table   # seed corpus
build-fuzz/fuzz/fuzz_table -max_total_time=600 corpus/table
```

Without libFuzzer, `fuzz_<target>_standalone [-runs=N] [-seed=S] [FILE|DIR]...`
runs deterministic mutations of the seeds and of the given inputs, and saves
a failing input as `fuzz-crash-input`.

## Coverage, mutation testing and benchmarks

- **Coverage (gate G-01):** configure with clang and `-DLSM_COVERAGE=ON`,
  build, then run `scripts/coverage.sh build` (set `LLVM_SUFFIX=-18` for
  versioned LLVM tools). It runs ctest, prints line and branch coverage of
  `src/`, writes an HTML report to `build/coverage-html`, and fails below
  92 % of lines or 90 % of branches.
- **Mutation testing (G-02):** see [mull.yml](mull.yml) and the `mutation`
  jobs in [.github/workflows/ci.yml](.github/workflows/ci.yml): one per
  module, each mutating only that module and running only its unit tests. A
  job fails below 80 % (85 % for `sstable`, `memtable`, `wal` and
  `compaction`). Results are in [docs/DESIGN.md](docs/DESIGN.md), section
  9.5; every mutant that survived is triaged in section 9.9.
- **Benchmarks:** `build/bench/lsm_bench [--num=N] [--value_size=B]
  [--reads=R] [--dir=PATH] [--mem]` in a Release build.

CI ([.github/workflows/ci.yml](.github/workflows/ci.yml)) builds and tests
with GCC (there also against RocksDB), with clang under ASan+UBSan and under
TSan, and with MinGW on Windows; it also runs Valgrind, the coverage gate,
libFuzzer on every target, Mull and the benchmarks. It starts on a push to
`main`, on a pull request, and by hand (Actions → CI → Run workflow).

## License

ObjectLSM is licensed under the [Apache License, Version 2.0](LICENSE).
Copyright 2026 Denys Hlushkov; see [NOTICE](NOTICE).
