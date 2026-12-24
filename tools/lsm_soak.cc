// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// lsm_soak: a long random workload on the real file system, checked against
// std::map after every operation (D-01 on disk, for as long as you like).
//
//   lsm_soak [--dir=PATH] [--ops=N] [--seconds=S] [--keys=K] [--seed=S]
//            [--reopen-every=N] [--keep]
//
// Operations: 45 % Put, 15 % Delete, 32 % Get, 8 % Scan of up to 50 keys,
// over K keys (default 50,000) with values of 0 to 1,000 bytes; the engine is
// closed and reopened every N operations (default 100,000). The run stops
// after --ops operations (default 1,000,000; 0 = no limit) or --seconds
// seconds, whichever comes first. Every 10 seconds it prints the throughput,
// the files per level and the size of the database directory, so a slowdown
// or a directory that keeps growing shows up during a long run. At the end
// it checks the invariants and compares a full scan before and after a final
// reopen. The directory is removed after a successful run unless --keep is
// given; after a mismatch it is kept for inspection (e.g. with lsm_cli).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "lsm/db.h"

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Model = std::map<std::string, std::string>;
using ull = unsigned long long;

struct Config {
  std::string dir;
  uint64_t ops = 1'000'000;
  uint64_t seconds = 0;
  uint64_t keys = 50'000;
  uint64_t seed = 1;
  uint64_t reopen_every = 100'000;
  bool keep = false;
};

lsm::Options EngineOptions() {
  lsm::Options o;
  o.write_buffer_size = 256 * 1024;  // frequent flushes and compactions
  o.block_cache_capacity = 4 * 1024 * 1024;
  o.target_file_size = 512 * 1024;
  o.level1_size = 1024 * 1024;  // several levels
  o.level_size_multiplier = 4;
  return o;
}

std::string KeyName(uint64_t k) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "k%08llu", static_cast<ull>(k));
  return buf;
}

std::string Shorten(std::string_view s) {
  return s.size() <= 32 ? std::string(s) : std::string(s.substr(0, 32)) + "...";
}

uint64_t DirSize(const std::string& dir) {
  uint64_t total = 0;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (entry.is_regular_file(ec)) {
      total += entry.file_size(ec);
    }
  }
  return total;
}

class Soak {
 public:
  explicit Soak(Config cfg) : cfg_(std::move(cfg)), rnd_(cfg_.seed) {}

  int Run() {
    if (cfg_.dir.empty()) {
      const auto stamp = Clock::now().time_since_epoch().count();
      cfg_.dir =
          (fs::temp_directory_path() / ("lsm_soak_" + std::to_string(stamp)))
              .generic_string();
    }
    std::error_code ec;
    if (fs::exists(cfg_.dir, ec)) {
      std::fprintf(stderr, "%s already exists; use a new --dir\n",
                   cfg_.dir.c_str());
      return 2;
    }
    std::printf(
        "soak in %s: %s operations, %s seconds, %llu keys, reopen every %llu\n",
        cfg_.dir.c_str(),
        cfg_.ops ? std::to_string(cfg_.ops).c_str() : "unlimited",
        cfg_.seconds ? std::to_string(cfg_.seconds).c_str() : "unlimited",
        static_cast<ull>(cfg_.keys), static_cast<ull>(cfg_.reopen_every));
    std::fflush(stdout);
    if (!Open()) {
      return 1;
    }
    start_ = last_report_ = Clock::now();
    uint64_t i = 0;
    for (; cfg_.ops == 0 || i < cfg_.ops; ++i) {
      if (i % 256 == 0) {
        const auto now = Clock::now();
        if (cfg_.seconds > 0 &&
            now - start_ >= std::chrono::seconds(cfg_.seconds)) {
          break;
        }
        if (now - last_report_ >= std::chrono::seconds(10)) {
          Report(i, now);
        }
      }
      if (!Step(i)) {
        std::fprintf(stderr, "failed at operation %llu; kept %s\n",
                     static_cast<ull>(i), cfg_.dir.c_str());
        return 1;
      }
      if (cfg_.reopen_every > 0 && (i + 1) % cfg_.reopen_every == 0 &&
          !Reopen()) {
        return 1;
      }
    }
    Report(i, Clock::now());
    if (!Finish()) {
      std::fprintf(stderr, "final check failed; kept %s\n", cfg_.dir.c_str());
      return 1;
    }
    const double secs =
        std::chrono::duration<double>(Clock::now() - start_).count();
    std::printf(
        "passed: %llu operations in %.1f s (%.0f ops/s), every result matched "
        "std::map; %llu flushes, %llu compactions, %.1f MB on disk\n",
        static_cast<ull>(i), secs, static_cast<double>(i) / secs,
        static_cast<ull>(flushes_), static_cast<ull>(compactions_),
        static_cast<double>(DirSize(cfg_.dir)) / 1e6);
    if (!cfg_.keep) {
      fs::remove_all(cfg_.dir, ec);
    }
    return 0;
  }

 private:
  bool Check(const lsm::Status& s, const char* what) {
    if (!s.ok()) {
      std::fprintf(stderr, "%s: %s\n", what, s.to_string().c_str());
    }
    return s.ok();
  }

  bool Open() {
    return Check(lsm::StorageEngine::Open(cfg_.dir, EngineOptions(), &db_),
                 "open");
  }

  bool Reopen() {
    const lsm::EngineStats st = db_->GetStats();
    flushes_ += st.flushes;
    compactions_ += st.compactions;
    if (!Check(db_->Close(), "close")) {
      return false;
    }
    db_.reset();
    return Open();
  }

  bool Step(uint64_t i) {
    const uint64_t kind = rnd_() % 100;
    const uint64_t k = rnd_() % cfg_.keys;
    const std::string key = KeyName(k);
    if (kind < 45) {
      std::string value = "v" + std::to_string(i) + ":";
      value.append(rnd_() % 1000, static_cast<char>('a' + i % 26));
      if (!Check(db_->Put(key, value), "put")) {
        return false;
      }
      model_[key] = std::move(value);
      return true;
    }
    if (kind < 60) {
      if (!Check(db_->Delete(key), "delete")) {
        return false;
      }
      model_.erase(key);
      return true;
    }
    if (kind < 92) {
      std::string value;
      const lsm::Status s = db_->Get(key, &value);
      const auto it = model_.find(key);
      if (it == model_.end() ? s.is_not_found()
                             : (s.ok() && value == it->second)) {
        return true;
      }
      std::fprintf(
          stderr, "Get(%s) = %s %s, expected %s\n", key.c_str(),
          s.to_string().c_str(), Shorten(value).c_str(),
          it == model_.end() ? "NotFound" : Shorten(it->second).c_str());
      return false;
    }
    const std::string end = KeyName(k + 1 + rnd_() % 50);
    auto it = db_->Scan(key, end);
    auto expected = model_.lower_bound(key);
    const auto stop = model_.lower_bound(end);
    for (; it->Valid(); it->Next(), ++expected) {
      if (expected == stop || it->key() != expected->first ||
          it->value() != expected->second) {
        std::fprintf(stderr, "Scan(%s, %s) returned %s = %s, expected %s\n",
                     key.c_str(), end.c_str(), Shorten(it->key()).c_str(),
                     Shorten(it->value()).c_str(),
                     expected == stop ? "the end" : expected->first.c_str());
        return false;
      }
    }
    if (!Check(it->status(), "scan")) {
      return false;
    }
    if (expected != stop) {
      std::fprintf(stderr, "Scan(%s, %s) ended before %s\n", key.c_str(),
                   end.c_str(), expected->first.c_str());
      return false;
    }
    return true;
  }

  void Report(uint64_t done, Clock::time_point now) {
    const double total = std::chrono::duration<double>(now - start_).count();
    const double window =
        std::chrono::duration<double>(now - last_report_).count();
    const lsm::EngineStats st = db_->GetStats();
    std::string levels;
    for (const auto& level : st.levels) {
      levels += (levels.empty() ? "" : "/") + std::to_string(level.files);
    }
    std::printf(
        "[%6.0f s] %10llu ops, %7.0f ops/s (last %.0f s: %7.0f ops/s), "
        "%zu keys, files by level %s, %.1f MB on disk\n",
        total, static_cast<ull>(done),
        total > 0 ? static_cast<double>(done) / total : 0, window,
        window > 0 ? static_cast<double>(done - reported_ops_) / window : 0,
        model_.size(), levels.c_str(),
        static_cast<double>(DirSize(cfg_.dir)) / 1e6);
    std::fflush(stdout);
    last_report_ = now;
    reported_ops_ = done;
  }

  bool FullScanMatches(const char* when) {
    auto it = db_->NewIterator();
    auto expected = model_.begin();
    for (it->SeekToFirst(); it->Valid(); it->Next(), ++expected) {
      if (expected == model_.end() || it->key() != expected->first ||
          it->value() != expected->second) {
        std::fprintf(stderr, "full scan %s: %s differs from the model\n", when,
                     Shorten(it->key()).c_str());
        return false;
      }
    }
    if (!Check(it->status(), "full scan")) {
      return false;
    }
    if (expected != model_.end()) {
      std::fprintf(stderr, "full scan %s: missing %s\n", when,
                   expected->first.c_str());
      return false;
    }
    return true;
  }

  bool Finish() {
    return Check(db_->CheckInvariants(), "invariants") &&
           FullScanMatches("before reopen") && Reopen() &&
           FullScanMatches("after reopen") && Check(db_->Close(), "close");
  }

  Config cfg_;
  std::mt19937_64 rnd_;
  Model model_;
  std::unique_ptr<lsm::StorageEngine> db_;
  Clock::time_point start_;
  Clock::time_point last_report_;
  uint64_t reported_ops_ = 0;
  uint64_t flushes_ = 0;
  uint64_t compactions_ = 0;
};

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
  if (arg == "--keep") {
    cfg->keep = true;
    return true;
  }
  if (value("--dir", &v)) {
    cfg->dir = v;
    return true;
  }
  if (value("--ops", &v)) return number(v, &cfg->ops);
  if (value("--seconds", &v)) return number(v, &cfg->seconds);
  if (value("--seed", &v)) return number(v, &cfg->seed);
  if (value("--reopen-every", &v)) return number(v, &cfg->reopen_every);
  if (value("--keys", &v)) {
    return number(v, &cfg->keys) && cfg->keys > 0 && cfg->keys < 50'000'000;
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  Config cfg;
  for (int i = 1; i < argc; ++i) {
    if (!ParseFlag(argv[i], &cfg)) {
      std::fprintf(
          stderr,
          "bad argument: %s\nusage: %s [--dir=PATH] [--ops=N] [--seconds=S] "
          "[--keys=K] [--seed=S] [--reopen-every=N] [--keep]\n",
          argv[i], argv[0]);
      return 2;
    }
  }
  return Soak(std::move(cfg)).Run();
}
