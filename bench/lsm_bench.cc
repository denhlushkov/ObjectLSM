// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Benchmarks of design doc 6.2, L8:
//   B-01  sequential write throughput (ops/s; target >= 150,000 ops/s)
//   B-02  random read latency, cold and hot block cache (p50, p99, p99.9)
//   B-03  read latency while a compaction runs, against a quiet engine
//         (both from the same warm block cache)
//   B-04  write amplification of random writes, for databases of growing size
//
//   lsm_bench [--num=N] [--value_size=B] [--reads=R] [--max_mb=M] [--dir=PATH]
//             [--mem]
//
// B-04 writes 4, 16, 64, ... MB, up to --max_mb, with a write buffer and tables
// of 256 KiB, so that a small database has as many levels as one 16 times as
// large with the default options.
//
// --mem runs on the in-memory file system (the engine without disk cost).
// The real file system run uses a fresh directory under --dir (default: the
// temp directory) and removes it afterwards. "Cold" means a freshly opened
// engine with an empty block cache; the operating system's page cache is
// not dropped.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"
#include "lsm/env.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Config {
  int num = 200000;
  size_t value_size = 100;
  int reads = 100000;
  int max_mb = 64;
  std::string dir;
  bool mem = false;
};

std::string Key(uint64_t i) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "key%012llu",
                static_cast<unsigned long long>(i));
  return buf;
}

struct Percentiles {
  double p50, p99, p999, max;
};

Percentiles Summarize(std::vector<double> us) {
  std::sort(us.begin(), us.end());
  auto at = [&](double q) {
    return us[std::min(us.size() - 1, static_cast<size_t>(
                                          q * static_cast<double>(us.size())))];
  };
  return {at(0.50), at(0.99), at(0.999), us.back()};
}

void PrintLatency(const char* name, const Percentiles& p) {
  std::printf(
      "  %-34s p50 %8.2f us   p99 %8.2f us   p99.9 %8.2f us   max %9.2f us\n",
      name, p.p50, p.p99, p.p999, p.max);
}

void Check(const lsm::Status& s, const char* what) {
  if (!s.ok()) {
    std::fprintf(stderr, "%s: %s\n", what, s.to_string().c_str());
    std::exit(1);
  }
}

std::unique_ptr<lsm::StorageEngine> OpenEngine(const std::string& path,
                                               const lsm::Options& options) {
  std::unique_ptr<lsm::StorageEngine> db;
  Check(lsm::StorageEngine::Open(path, options, &db), "open");
  return db;
}

// Random Gets of loaded keys; returns the latency of each in microseconds.
std::vector<double> TimeReads(lsm::StorageEngine* db, int num, int reads,
                              uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<double> us;
  us.reserve(static_cast<size_t>(reads));
  std::string value;
  for (int i = 0; i < reads; ++i) {
    const std::string key = Key(rng() % static_cast<uint64_t>(num));
    const auto start = Clock::now();
    const lsm::Status s = db->Get(key, &value);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start)
                     .count());
    if (!s.ok()) {
      std::fprintf(stderr, "get %s: %s\n", key.c_str(), s.to_string().c_str());
      std::exit(1);
    }
  }
  return us;
}

void Run(const Config& cfg, lsm::Env* env, const std::string& path) {
  lsm::Options options;
  options.env = env;
  const std::string value(cfg.value_size, 'v');

  // B-01: sequential writes.
  {
    auto db = OpenEngine(path, options);
    const auto start = Clock::now();
    for (int i = 0; i < cfg.num; ++i) {
      Check(db->Put(Key(static_cast<uint64_t>(i)), value), "put");
    }
    const double secs =
        std::chrono::duration<double>(Clock::now() - start).count();
    const double mb = static_cast<double>(cfg.num) *
                      static_cast<double>(Key(0).size() + cfg.value_size) / 1e6;
    std::printf(
        "B-01 sequential writes (%d x %zu-byte values, no fsync per write)\n",
        cfg.num, cfg.value_size);
    std::printf("  %-34s %10.0f ops/s   %7.1f MB/s   (%.2f s)\n", "Put",
                cfg.num / secs, mb / secs, secs);
    Check(db->CompactAll(), "compact");
    const lsm::EngineStats stats = db->GetStats();
    size_t files = 0;
    for (const auto& level : stats.levels) {
      files += level.files;
    }
    std::printf("  %-34s %llu flushes, %llu compactions, %zu files\n",
                "background work",
                static_cast<unsigned long long>(stats.flushes),
                static_cast<unsigned long long>(stats.compactions), files);
    Check(db->Close(), "close");
  }

  // B-02: random reads with a cold, then a hot block cache.
  {
    auto db = OpenEngine(path, options);
    std::printf("B-02 random reads (%d Gets of present keys)\n", cfg.reads);
    PrintLatency("cold cache (fresh engine)",
                 Summarize(TimeReads(db.get(), cfg.num, cfg.reads, 1)));
    PrintLatency("hot cache (same keys again)",
                 Summarize(TimeReads(db.get(), cfg.num, cfg.reads, 1)));
    Check(db->Close(), "close");
  }

  // B-03: reads while a compaction rewrites the data, against a quiet engine.
  {
    lsm::Options busy = options;
    busy.level0_compaction_trigger = 100;  // compact only when asked
    busy.level0_stop_writes_trigger = 101;
    auto db = OpenEngine(path, busy);
    // Overwrite a quarter of the keys in four flushed tables, so the
    // compaction merges Level 0 with all of Level 1.
    for (int t = 0; t < 4; ++t) {
      for (int i = t; i < cfg.num; i += 16) {
        Check(db->Put(Key(static_cast<uint64_t>(i)), value), "put");
      }
      Check(db->FlushMemTable(), "flush");
    }
    // Both measurements start from a warm block cache: a full scan opens
    // every table and reads every block once. Reads during the compaction
    // then also pay for the output tables, whose blocks are not cached yet.
    {
      auto it = db->NewIterator();
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
      }
      Check(it->status(), "warm-up scan");
    }
    std::printf("B-03 read latency during a compaction (%d Gets, warm cache)\n",
                cfg.reads);
    PrintLatency("quiet (no background work)",
                 Summarize(TimeReads(db.get(), cfg.num, cfg.reads, 2)));

    std::atomic<bool> compacting{true};
    double compaction_secs = 0;
    std::thread compactor([&] {
      const auto start = Clock::now();
      Check(db->CompactAll(), "compact");
      compaction_secs =
          std::chrono::duration<double>(Clock::now() - start).count();
      compacting = false;
    });
    std::vector<double> during;
    std::mt19937_64 rng(3);
    std::string v;
    while (compacting.load() || during.size() < 1000) {
      const std::string key = Key(rng() % static_cast<uint64_t>(cfg.num));
      const auto start = Clock::now();
      Check(db->Get(key, &v), "get");
      during.push_back(
          std::chrono::duration<double, std::micro>(Clock::now() - start)
              .count());
      if (during.size() >= static_cast<size_t>(cfg.reads) * 10) {
        break;
      }
    }
    compactor.join();
    PrintLatency("during the compaction", Summarize(during));
    std::printf("  %-34s %.2f s, %zu reads during it\n", "compaction time",
                compaction_secs, during.size());
    Check(db->Close(), "close");
  }
}

// B-04: what the engine writes per byte that is written to it. The tables are
// always in memory: only bytes are counted.
void RunWriteAmplification(const Config& cfg) {
  const std::string value(cfg.value_size, 'v');
  std::printf("B-04 write amplification (random keys, Level 0 of 1 MiB)\n");
  std::printf("  %8s %10s %14s   %s\n", "data", "amplif.", "two levels",
              "MB by level");
  for (int mb = 4; mb <= cfg.max_mb; mb *= 4) {
    const auto env = lsm::NewMemEnv();
    lsm::Options options;
    options.env = env.get();
    options.write_buffer_size = 256 * 1024;
    options.target_file_size = 256 * 1024;
    auto db = OpenEngine("/bench4", options);
    const size_t entry = Key(0).size() + cfg.value_size;
    const size_t n = static_cast<size_t>(mb) * 1000 * 1000 / entry;
    std::mt19937_64 rng(4);
    for (size_t i = 0; i < n; ++i) {
      Check(db->Put(Key(rng() % 1000000000000), value), "put");
    }
    Check(db->FlushMemTable(), "flush");
    // The compactions that are still due count too: until none has ended for
    // a while.
    lsm::EngineStats stats = db->GetStats();
    for (uint64_t before = 0; stats.compactions != before;) {
      before = stats.compactions;
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      stats = db->GetStats();
    }
    const double flushed = static_cast<double>(stats.flush_bytes_written);
    // Each compaction of Level 0 (four tables) rewrites the whole Level 1,
    // which is half of the final size on average.
    const double two_levels =
        2 +
        flushed / 2 / (4.0 * static_cast<double>(options.write_buffer_size));
    std::string levels;
    for (const auto& level : stats.levels) {
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%.1f ",
                    static_cast<double>(level.bytes) / 1e6);
      levels += buf;
    }
    std::printf(
        "  %5d MB %10.1f %14.1f   %s\n", mb,
        (flushed + static_cast<double>(stats.compaction_bytes_written)) /
            flushed,
        two_levels, levels.c_str());
    std::fflush(stdout);
    Check(db->Close(), "close");
  }
}

}  // namespace

int main(int argc, char** argv) {
  Config cfg;
  for (int i = 1; i < argc; ++i) {
    const char* a = argv[i];
    if (std::strncmp(a, "--num=", 6) == 0) {
      cfg.num = std::atoi(a + 6);
    } else if (std::strncmp(a, "--value_size=", 13) == 0) {
      cfg.value_size = static_cast<size_t>(std::atoi(a + 13));
    } else if (std::strncmp(a, "--reads=", 8) == 0) {
      cfg.reads = std::atoi(a + 8);
    } else if (std::strncmp(a, "--max_mb=", 9) == 0) {
      cfg.max_mb = std::atoi(a + 9);
    } else if (std::strncmp(a, "--dir=", 6) == 0) {
      cfg.dir = a + 6;
    } else if (std::strcmp(a, "--mem") == 0) {
      cfg.mem = true;
    } else {
      std::fprintf(stderr,
                   "usage: %s [--num=N] [--value_size=B] [--reads=R] "
                   "[--max_mb=M] [--dir=PATH] [--mem]\n",
                   argv[0]);
      return 2;
    }
  }
  if (cfg.num <= 0 || cfg.reads <= 0) {
    std::fprintf(stderr, "--num and --reads must be positive\n");
    return 2;
  }
  if (cfg.mem) {
    auto env = lsm::NewMemEnv();
    std::printf("file system: in memory\n");
    Run(cfg, env.get(), "/bench");
    RunWriteAmplification(cfg);
    return 0;
  }
  const auto base = cfg.dir.empty() ? std::filesystem::temp_directory_path()
                                    : std::filesystem::path(cfg.dir);
  const auto path =
      base /
      ("lsm_bench_" + std::to_string(Clock::now().time_since_epoch().count()));
  std::printf("file system: %s\n", path.string().c_str());
  Run(cfg, lsm::Env::Default(), path.generic_string());
  RunWriteAmplification(cfg);
  std::error_code ec;
  std::filesystem::remove_all(path, ec);
  return 0;
}
