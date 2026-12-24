// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// lsm_crashtest: kills a writing process at random moments, on the real
// file system, and checks that recovery keeps every acknowledged write.
//
//   lsm_crashtest loop  [--dir=PATH] [--rounds=N] [--min-ms=A] [--max-ms=B]
//                       [--seed=S] [--sync] [--objects | --diskless] [--keep]
//   lsm_crashtest write --dir=PATH --start=N [--sync] [--objects | --diskless]
//   lsm_crashtest check --dir=PATH [--acked=N] [--objects | --diskless]
//
// write: runs a deterministic workload from operation N on (puts, deletes
//   and batches of them over 2,000 keys, values that name their operation)
//   with small MemTables, so flushes and compactions run all the time. It
//   writes "start N" to PATH/acks.txt and, after each operation returns OK,
//   the operation's number, handed to the OS (and with --sync, synced to
//   disk); the database is PATH/db.
// loop: starts this program as a "write" child, kills it hard after a random
//   delay (TerminateProcess on Windows, SIGKILL elsewhere), reopens the
//   database and checks it, then starts the next round from the recovered
//   state. A round passes when
//     * the recovered keys and values equal the model after the acknowledged
//       operations, or after one more (the operation that was in flight; a
//       batch recovered in part matches neither);
//     * Get agrees with that model for every key, and CheckInvariants passes.
//   Kills land anywhere: in Open and recovery, in a write, a flush, a
//   compaction, a manifest update. The directory is removed after a
//   successful loop unless --keep is given; after a failure it is kept.
// check: the same check for a directory left by --keep, by a failure, or by
//   a writer that lost power; the count comes from PATH/acks.txt unless
//   --acked is given.
// --objects: the tables are objects of a local object store in PATH/objects
//   (NewLocalObjectStore), so a kill can also land in an upload or a delete.
// --diskless: all of the database is objects in PATH/objects, its WAL and
//   its manifests too, and there is no PATH/db (an empty path). It implies
//   --sync: a write returns once its WAL object exists.
//
// A killed process keeps everything it handed to the OS, so every
// acknowledged write must survive, with or without --sync. Losing data the
// OS had not written yet needs a power cut: run "write --sync" in a virtual
// machine, turn the machine off hard, boot it and run "check".
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "lsm/db.h"
#include "lsm/object_store.h"

namespace {

namespace fs = std::filesystem;
using Model = std::map<std::string, std::string>;
using ull = unsigned long long;

constexpr uint64_t kKeys = 2000;
// A writer stops by itself after this many operations, in case its driver
// died and nobody kills it.
constexpr uint64_t kWriterLimit = 5'000'000;

const char* g_argv0 = "lsm_crashtest";

struct Config {
  std::string dir;
  uint64_t rounds = 50;
  uint64_t start = 0;
  uint64_t acked = 0;
  bool has_acked = false;
  int min_ms = 20;
  int max_ms = 1000;
  uint64_t seed = 1;
  bool sync = false;
  bool objects = false;
  bool diskless = false;
  bool keep = false;
};

std::string DbPath(const std::string& dir) {
  return (fs::path(dir) / "db").generic_string();
}
std::string AckPath(const std::string& dir) {
  return (fs::path(dir) / "acks.txt").generic_string();
}
std::string ObjectsPath(const std::string& dir) {
  return (fs::path(dir) / "objects").generic_string();
}

lsm::Options EngineOptions(bool sync) {
  lsm::Options o;
  o.write_buffer_size = 64 * 1024;  // a flush every few hundred operations
  o.block_size = 1024;
  o.block_cache_capacity = 256 * 1024;
  o.level0_compaction_trigger = 2;
  o.level0_stop_writes_trigger = 6;
  o.target_file_size = 128 * 1024;
  o.level1_size = 128 * 1024;  // short runs reach several levels
  o.level_size_multiplier = 2;
  o.max_background_compactions = 3;
  o.sync_wal = sync;
  return o;
}

// Opens PATH/db; with --objects its tables are in PATH/objects, with
// --diskless all of it. *store must outlive *db.
lsm::Status OpenDb(const Config& cfg, bool sync,
                   std::unique_ptr<lsm::ObjectStore>* store,
                   std::unique_ptr<lsm::StorageEngine>* db) {
  lsm::Options options = EngineOptions(sync);
  if (cfg.objects || cfg.diskless) {
    lsm::Status s = lsm::NewLocalObjectStore(ObjectsPath(cfg.dir), store);
    if (!s.ok()) {
      return s;
    }
    options.object_store = store->get();
    if (lsm::CompressionSupported(lsm::Compression::kZstd)) {
      options.compression = lsm::Compression::kZstd;
    }
    options.object_prefix = "db/";
  }
  if (cfg.diskless) {
    options.wal_upload_interval_ms = 0;  // a write waits for its upload
    // Garbage outlives a run, and a later one deletes it.
    options.object_gc_delay_ms = 1000;
    return lsm::StorageEngine::Open("", options, db);
  }
  return lsm::StorageEngine::Open(DbPath(cfg.dir), options, db);
}

// ------------------------------------------------------------- workload

uint64_t Mix(uint64_t x) {  // splitmix64
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

std::string KeyName(uint64_t k) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "key%06llu", static_cast<ull>(k));
  return buf;
}

struct Write {
  bool del = false;
  std::string key;
  std::string value;
};

// Operation i of the workload: one in eight is a batch of 2 to 9 writes, the
// others are one write. One write in eight is a delete, the others put a
// value that names the operation and the place in it, so an older version is
// never mistaken for it.
std::vector<Write> OpAt(uint64_t i) {
  const uint64_t h = Mix(i);
  const uint64_t n = (h >> 56) % 8 == 0 ? 2 + (h >> 59) % 8 : 1;
  std::vector<Write> op;
  for (uint64_t j = 0; j < n; ++j) {
    const uint64_t hj = Mix(h + j);
    Write w;
    w.key = KeyName(hj % kKeys);
    w.del = (hj >> 32) % 8 == 0;
    if (!w.del) {
      w.value = "v" + std::to_string(i) + "." + std::to_string(j) + ":";
      w.value.append(20 + (hj >> 40) % 300, static_cast<char>('a' + i % 26));
    }
    op.push_back(std::move(w));
  }
  return op;
}

void Apply(Model* model, uint64_t i) {
  for (Write& w : OpAt(i)) {
    if (w.del) {
      model->erase(w.key);
    } else {
      (*model)[w.key] = std::move(w.value);
    }
  }
}

// Runs operation i: one write, or a batch.
lsm::Status Execute(lsm::StorageEngine* db, uint64_t i) {
  const std::vector<Write> op = OpAt(i);
  if (op.size() == 1) {
    return op[0].del ? db->Delete(op[0].key) : db->Put(op[0].key, op[0].value);
  }
  lsm::WriteBatch batch;
  for (const Write& w : op) {
    lsm::Status s = w.del ? batch.Delete(w.key) : batch.Put(w.key, w.value);
    if (!s.ok()) {
      return s;
    }
  }
  return db->Write(batch);
}

// --------------------------------------------------------------- writer

// Hands a line of the ack file to the OS (enough for a killed process) and,
// with sync, to the disk (needed for a power cut).
void WriteAck(std::FILE* acks, const std::string& line, bool sync) {
  std::fputs(line.c_str(), acks);
  std::fflush(acks);
  if (sync) {
#if defined(_WIN32)
    _commit(_fileno(acks));
#else
    fsync(fileno(acks));
#endif
  }
}

// The ack file holds "start N" and then the number of every operation that
// returned OK, in order. With --sync, an operation's line is synced after
// the operation itself, and the next operation starts only then; so after a
// power cut the database holds at most one operation past the last line.
int RunWriter(const Config& cfg) {
  std::error_code ec;
  fs::create_directories(cfg.dir, ec);
  std::unique_ptr<lsm::ObjectStore> store;
  std::unique_ptr<lsm::StorageEngine> db;
  lsm::Status s = OpenDb(cfg, cfg.sync, &store, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "writer: open: %s\n", s.to_string().c_str());
    return 1;
  }
  std::FILE* acks = std::fopen(AckPath(cfg.dir).c_str(), "ab");
  if (acks == nullptr) {
    std::fprintf(stderr, "writer: cannot open %s\n", AckPath(cfg.dir).c_str());
    return 1;
  }
  WriteAck(acks, "start " + std::to_string(cfg.start) + "\n", cfg.sync);
  for (uint64_t i = cfg.start; i < cfg.start + kWriterLimit; ++i) {
    s = Execute(db.get(), i);
    if (!s.ok()) {
      std::fprintf(stderr, "writer: operation %llu: %s\n", static_cast<ull>(i),
                   s.to_string().c_str());
      return 1;
    }
    WriteAck(acks, std::to_string(i) + "\n", cfg.sync);
  }
  std::fclose(acks);
  return db->Close().ok() ? 0 : 1;
}

// The number of acknowledged operations according to the last complete
// line of the ack file: N for "start N", N + 1 for "N". False if the file
// has no complete line.
bool ReadAcked(const std::string& path, uint64_t* acked) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return false;
  }
  std::string data;
  char buf[1 << 16];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
    data.append(buf, n);
  }
  std::fclose(f);
  bool found = false;
  size_t pos = 0;
  for (size_t nl = data.find('\n'); nl != std::string::npos;
       nl = data.find('\n', pos)) {
    const std::string line = data.substr(pos, nl - pos);
    if (line.rfind("start ", 0) == 0) {
      *acked = std::strtoull(line.c_str() + 6, nullptr, 10);
    } else {
      *acked = std::strtoull(line.c_str(), nullptr, 10) + 1;
    }
    found = true;
    pos = nl + 1;
  }
  return found;
}

// ---------------------------------------------------------------- check

std::string Shorten(const std::string& s) {
  return s.size() <= 32 ? s : s.substr(0, 32) + "...";
}

void ReportDifference(const Model& state, const Model& expected,
                      uint64_t acked) {
  std::fprintf(stderr,
               "recovered state (%zu keys) is neither the model after %llu "
               "operations (%zu keys) nor after %llu\n",
               state.size(), static_cast<ull>(acked), expected.size(),
               static_cast<ull>(acked + 1));
  auto a = state.begin();
  auto b = expected.begin();
  while (a != state.end() || b != expected.end()) {
    if (b == expected.end() || (a != state.end() && a->first < b->first)) {
      std::fprintf(stderr, "  first difference: extra key %s = %s\n",
                   a->first.c_str(), Shorten(a->second).c_str());
      return;
    }
    if (a == state.end() || b->first < a->first) {
      std::fprintf(stderr, "  first difference: missing key %s (expected %s)\n",
                   b->first.c_str(), Shorten(b->second).c_str());
      return;
    }
    if (a->second != b->second) {
      std::fprintf(stderr, "  first difference: key %s is %s, expected %s\n",
                   a->first.c_str(), Shorten(a->second).c_str(),
                   Shorten(b->second).c_str());
      return;
    }
    ++a;
    ++b;
  }
}

struct CheckResult {
  uint64_t recovered = 0;  // operations reflected by the recovered state
  std::string levels;      // files of each level
};

// Opens the database and checks it against the model after `acked`
// operations and after acked + 1. *model holds the state after *model_n
// operations (*model_n <= acked); both are advanced to the recovered state.
bool CheckRecovery(const Config& cfg, uint64_t acked, Model* model,
                   uint64_t* model_n, CheckResult* out) {
  while (*model_n < acked) {
    Apply(model, (*model_n)++);
  }
  Model plus = *model;
  Apply(&plus, acked);

  std::unique_ptr<lsm::ObjectStore> store;
  std::unique_ptr<lsm::StorageEngine> db;
  lsm::Status s = OpenDb(cfg, false, &store, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "check: open: %s\n", s.to_string().c_str());
    return false;
  }
  Model state;
  {
    auto it = db->NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      state.emplace(std::string(it->key()), std::string(it->value()));
    }
    if (!it->status().ok()) {
      std::fprintf(stderr, "check: scan: %s\n",
                   it->status().to_string().c_str());
      return false;
    }
  }
  if (state == *model) {
    out->recovered = acked;
  } else if (state == plus) {
    *model = std::move(plus);
    *model_n = acked + 1;
    out->recovered = acked + 1;
  } else {
    ReportDifference(state, *model, acked);
    return false;
  }
  for (uint64_t k = 0; k < kKeys; ++k) {
    const std::string key = KeyName(k);
    std::string value;
    s = db->Get(key, &value);
    const auto it = model->find(key);
    const bool ok =
        it == model->end() ? s.is_not_found() : (s.ok() && value == it->second);
    if (!ok) {
      std::fprintf(
          stderr, "check: Get(%s) = %s %s, expected %s\n", key.c_str(),
          s.to_string().c_str(), Shorten(value).c_str(),
          it == model->end() ? "NotFound" : Shorten(it->second).c_str());
      return false;
    }
  }
  s = db->CheckInvariants();
  if (!s.ok()) {
    std::fprintf(stderr, "check: invariants: %s\n", s.to_string().c_str());
    return false;
  }
  const lsm::EngineStats stats = db->GetStats();
  out->levels.clear();
  for (const auto& level : stats.levels) {
    out->levels +=
        (out->levels.empty() ? "" : "/") + std::to_string(level.files);
  }
  s = db->Close();
  if (!s.ok()) {
    std::fprintf(stderr, "check: close: %s\n", s.to_string().c_str());
    return false;
  }
  return true;
}

// ---------------------------------------------------------- child process

#if defined(_WIN32)
// Quotes one argument so that the C runtime of the child splits it back
// unchanged (backslashes are literal except before a quote).
std::string Quote(const std::string& arg) {
  std::string out = "\"";
  size_t backslashes = 0;
  for (const char c : arg) {
    if (c == '\\') {
      ++backslashes;
      continue;
    }
    if (c == '"') {
      out.append(backslashes * 2 + 1, '\\');
    } else {
      out.append(backslashes, '\\');
    }
    out.push_back(c);
    backslashes = 0;
  }
  out.append(backslashes * 2, '\\');
  out.push_back('"');
  return out;
}

class Child {
 public:
  bool Start(const std::vector<std::string>& args) {
    char self[MAX_PATH];
    const DWORD n = GetModuleFileNameA(nullptr, self, MAX_PATH);
    if (n == 0 || n == MAX_PATH) {
      return false;
    }
    std::string cmd = Quote(self);
    for (const auto& a : args) {
      cmd += " " + Quote(a);
    }
    std::vector<char> line(cmd.begin(), cmd.end());
    line.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(self, line.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        nullptr, &si, &pi)) {
      return false;
    }
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    return true;
  }
  // False once the child has exited; exit_code() is then set.
  bool Running() {
    if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) {
      return true;
    }
    DWORD code = 0;
    GetExitCodeProcess(process_, &code);
    exit_code_ = static_cast<int>(code);
    return false;
  }
  // Ends the child at once (no destructors, no buffers flushed) and waits
  // until the OS has released its files.
  void Kill() {
    TerminateProcess(process_, 137);
    WaitForSingleObject(process_, INFINITE);
    CloseHandle(process_);
    process_ = nullptr;
  }
  int exit_code() const { return exit_code_; }

 private:
  HANDLE process_ = nullptr;
  int exit_code_ = 0;
};
#else
class Child {
 public:
  bool Start(const std::vector<std::string>& args) {
    std::vector<std::string> all = {g_argv0};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& a : all) {
      argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    pid_ = fork();
    if (pid_ < 0) {
      return false;
    }
    if (pid_ == 0) {
#if defined(__linux__)
      execv("/proc/self/exe", argv.data());
#endif
      execv(g_argv0, argv.data());
      _exit(127);
    }
    return true;
  }
  bool Running() {
    int status = 0;
    if (waitpid(pid_, &status, WNOHANG) == 0) {
      return true;
    }
    exited_ = true;
    exit_code_ =
        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return false;
  }
  void Kill() {
    if (!exited_) {
      kill(pid_, SIGKILL);
      int status = 0;
      waitpid(pid_, &status, 0);
    }
  }
  int exit_code() const { return exit_code_; }

 private:
  pid_t pid_ = -1;
  bool exited_ = false;
  int exit_code_ = 0;
};
#endif

// ----------------------------------------------------------------- loop

int RunLoop(Config cfg) {
  if (cfg.dir.empty()) {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    cfg.dir =
        (fs::temp_directory_path() / ("lsm_crashtest_" + std::to_string(stamp)))
            .generic_string();
  }
  std::error_code ec;
  if (fs::exists(DbPath(cfg.dir), ec) || fs::exists(ObjectsPath(cfg.dir), ec)) {
    std::fprintf(stderr, "%s already holds a database; use a new --dir\n",
                 cfg.dir.c_str());
    return 2;
  }
  fs::create_directories(cfg.dir, ec);
  if (ec) {
    std::fprintf(stderr, "cannot create %s: %s\n", cfg.dir.c_str(),
                 ec.message().c_str());
    return 2;
  }
  std::printf(
      "crash loop in %s: %llu rounds, kill after %d-%d ms, sync_wal %s, "
      "%s\n",
      cfg.dir.c_str(), static_cast<ull>(cfg.rounds), cfg.min_ms, cfg.max_ms,
      cfg.sync ? "on" : "off",
      cfg.diskless  ? "everything in an object store"
      : cfg.objects ? "tables in an object store"
                    : "tables on the disk");
  std::fflush(stdout);

  std::mt19937_64 rnd(cfg.seed);
  Model model;
  uint64_t model_n = 0;
  uint64_t next = 0;
  uint64_t empty_rounds = 0;
  for (uint64_t round = 1; round <= cfg.rounds; ++round) {
    if (std::FILE* f = std::fopen(AckPath(cfg.dir).c_str(), "wb")) {
      std::fclose(f);
    }
    std::vector<std::string> args = {"write", "--dir=" + cfg.dir,
                                     "--start=" + std::to_string(next)};
    if (cfg.sync) {
      args.push_back("--sync");
    }
    if (cfg.objects) {
      args.push_back("--objects");
    }
    if (cfg.diskless) {
      args.push_back("--diskless");
    }
    Child child;
    if (!child.Start(args)) {
      std::fprintf(stderr, "round %llu: cannot start the writer\n",
                   static_cast<ull>(round));
      return 2;
    }
    const int delay =
        cfg.min_ms + static_cast<int>(rnd() % static_cast<uint64_t>(
                                                  cfg.max_ms - cfg.min_ms + 1));
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!child.Running()) {
        std::fprintf(
            stderr,
            "round %llu: the writer exited by itself (code %d); kept %s\n",
            static_cast<ull>(round), child.exit_code(), cfg.dir.c_str());
        return 1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    child.Kill();

    uint64_t acked = next;  // if killed before its first line (in Open)
    ReadAcked(AckPath(cfg.dir), &acked);
    if (acked == next) {
      ++empty_rounds;
    }
    CheckResult r;
    if (!CheckRecovery(cfg, acked, &model, &model_n, &r)) {
      std::fprintf(
          stderr,
          "round %llu failed after %llu acknowledged operations; kept %s\n",
          static_cast<ull>(round), static_cast<ull>(acked), cfg.dir.c_str());
      return 1;
    }
    std::printf(
        "round %3llu: killed after %4d ms, %8llu acknowledged (+%llu), "
        "recovered %llu, files by level %s\n",
        static_cast<ull>(round), delay, static_cast<ull>(acked),
        static_cast<ull>(acked - next), static_cast<ull>(r.recovered),
        r.levels.c_str());
    std::fflush(stdout);
    next = r.recovered;
  }
  std::printf(
      "passed: %llu kills, %llu operations, every acknowledged write recovered "
      "(%llu kills came before the first write of their round)\n",
      static_cast<ull>(cfg.rounds), static_cast<ull>(next),
      static_cast<ull>(empty_rounds));
  if (!cfg.keep) {
    fs::remove_all(cfg.dir, ec);
  }
  return 0;
}

// ----------------------------------------------------------------- main

int Usage() {
  std::fprintf(
      stderr,
      "usage:\n"
      "  %s loop  [--dir=PATH] [--rounds=N] [--min-ms=A] [--max-ms=B] "
      "[--seed=S]"
      " [--sync] [--objects | --diskless] [--keep]\n"
      "  %s write --dir=PATH --start=N [--sync] [--objects | --diskless]\n"
      "  %s check --dir=PATH [--acked=N] [--objects | --diskless]\n",
      g_argv0, g_argv0, g_argv0);
  return 2;
}

bool ParseFlag(std::string_view arg, Config* cfg) {
  auto value = [&](std::string_view name, std::string* out) {
    if (arg.size() > name.size() + 1 && arg.substr(0, name.size()) == name &&
        arg[name.size()] == '=') {
      *out = std::string(arg.substr(name.size() + 1));
      return true;
    }
    return false;
  };
  auto number = [](const std::string& s, uint64_t* out) {
    char* end = nullptr;
    *out = std::strtoull(s.c_str(), &end, 10);
    return !s.empty() && *end == '\0';
  };
  std::string v;
  uint64_t n = 0;
  if (arg == "--sync") {
    cfg->sync = true;
  } else if (arg == "--objects") {
    cfg->objects = true;
  } else if (arg == "--diskless") {
    cfg->diskless = true;
    cfg->sync = true;
  } else if (arg == "--keep") {
    cfg->keep = true;
  } else if (value("--dir", &v)) {
    cfg->dir = v;
  } else if (value("--rounds", &v)) {
    return number(v, &cfg->rounds);
  } else if (value("--start", &v)) {
    return number(v, &cfg->start);
  } else if (value("--acked", &v)) {
    cfg->has_acked = true;
    return number(v, &cfg->acked);
  } else if (value("--seed", &v)) {
    return number(v, &cfg->seed);
  } else if (value("--min-ms", &v)) {
    if (!number(v, &n) || n > 600000) return false;
    cfg->min_ms = static_cast<int>(n);
  } else if (value("--max-ms", &v)) {
    if (!number(v, &n) || n > 600000) return false;
    cfg->max_ms = static_cast<int>(n);
  } else {
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  g_argv0 = argv[0];
  if (argc < 2) {
    return Usage();
  }
  const std::string mode = argv[1];
  Config cfg;
  for (int i = 2; i < argc; ++i) {
    if (!ParseFlag(argv[i], &cfg)) {
      std::fprintf(stderr, "bad argument: %s\n", argv[i]);
      return Usage();
    }
  }
  if (cfg.max_ms < cfg.min_ms) {
    std::fprintf(stderr, "--max-ms must not be below --min-ms\n");
    return 2;
  }
  if (mode == "loop") {
    return RunLoop(cfg);
  }
  if (cfg.dir.empty()) {
    return Usage();
  }
  if (mode == "write") {
    return RunWriter(cfg);
  }
  if (mode == "check") {
    if (!cfg.has_acked && !ReadAcked(AckPath(cfg.dir), &cfg.acked)) {
      std::fprintf(stderr, "%s has no acknowledgements; pass --acked=N\n",
                   AckPath(cfg.dir).c_str());
      return 2;
    }
    std::printf("checking against %llu acknowledged operations\n",
                static_cast<ull>(cfg.acked));
    Model model;
    uint64_t model_n = 0;
    CheckResult r;
    if (!CheckRecovery(cfg, cfg.acked, &model, &model_n, &r)) {
      return 1;
    }
    std::printf("recovered %llu operations; files by level %s\n",
                static_cast<ull>(r.recovered), r.levels.c_str());
    return 0;
  }
  return Usage();
}
