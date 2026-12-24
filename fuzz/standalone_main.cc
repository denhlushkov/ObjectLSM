// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Runs a fuzz target without libFuzzer (any compiler; used by ctest):
//
//   fuzz_<name>_standalone [-runs=N] [-seed=S] [FILE|DIR]...
//   fuzz_<name>_standalone --write-seeds=DIR
//
// It runs the target on its seed inputs and on the given files (a crash
// reproducer from libFuzzer, or a corpus directory), then on N inputs made
// by deterministic random mutations of them: bit flips, changed bytes,
// cuts, inserted, erased and duplicated chunks, and splices of two inputs.
// --write-seeds writes the seed inputs as a starting corpus for libFuzzer.
// When an oracle fails, the input is saved as fuzz-crash-input in the
// current directory; pass that file to reproduce it.
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "fuzz_util.h"
#include "util/random.h"

namespace {

const std::string* g_current = nullptr;  // the input being run

extern "C" void SaveCurrentInput(int) {
  if (g_current != nullptr) {
    if (FILE* f = std::fopen("fuzz-crash-input", "wb")) {
      std::fwrite(g_current->data(), 1, g_current->size(), f);
      std::fclose(f);
      std::fprintf(stderr, "input saved as fuzz-crash-input (%zu bytes)\n",
                   g_current->size());
    }
  }
  std::signal(SIGABRT, SIG_DFL);
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

void Run(const std::string& input) {
  g_current = &input;
  LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(input.data()),
                         input.size());
}

std::string Mutate(const std::vector<std::string>& pool, lsm::Random* rnd) {
  std::string s = pool[rnd->Uniform(pool.size())];
  const uint64_t edits = 1 + rnd->Uniform(4);
  for (uint64_t e = 0; e < edits; ++e) {
    const size_t pos = s.empty() ? 0 : rnd->Uniform(s.size());
    switch (rnd->Uniform(7)) {
      case 0:  // flip one bit
        if (!s.empty()) {
          s[pos] = static_cast<char>(s[pos] ^ (1 << rnd->Uniform(8)));
        }
        break;
      case 1:  // set a byte to an interesting or random value
        if (!s.empty()) {
          static const uint8_t kValues[] = {0x00, 0x01, 0x7f, 0x80, 0xff};
          s[pos] = static_cast<char>(rnd->OneIn(2) ? kValues[rnd->Uniform(5)]
                                                   : rnd->Uniform(256));
        }
        break;
      case 2:  // cut
        s.resize(pos);
        break;
      case 3:  // insert random bytes
        for (uint64_t n = 1 + rnd->Uniform(8); n > 0; --n) {
          s.insert(s.begin() + static_cast<std::ptrdiff_t>(pos),
                   static_cast<char>(rnd->Uniform(256)));
        }
        break;
      case 4:  // erase a chunk
        s.erase(pos, 1 + rnd->Uniform(16));
        break;
      case 5:  // duplicate a chunk
        s.insert(pos, s.substr(pos, 1 + rnd->Uniform(32)));
        break;
      default: {  // splice with another input
        const std::string& other = pool[rnd->Uniform(pool.size())];
        const size_t from = other.empty() ? 0 : rnd->Uniform(other.size());
        s = s.substr(0, pos) + other.substr(from);
        break;
      }
    }
  }
  return s;
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGABRT, SaveCurrentInput);
  uint64_t runs = 10000;
  uint64_t seed = 1;
  std::vector<std::string> pool = lsm::fuzz::SeedInputs();
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg.rfind("-runs=", 0) == 0) {
      runs = std::stoull(arg.substr(6));
    } else if (arg.rfind("-seed=", 0) == 0) {
      seed = std::stoull(arg.substr(6));
    } else if (arg.rfind("--write-seeds=", 0) == 0) {
      const std::filesystem::path dir = arg.substr(14);
      std::filesystem::create_directories(dir);
      for (size_t n = 0; n < pool.size(); ++n) {
        std::ofstream out(dir / ("seed-" + std::to_string(n)),
                          std::ios::binary);
        out.write(pool[n].data(), static_cast<std::streamsize>(pool[n].size()));
      }
      std::printf("wrote %zu seeds to %s\n", pool.size(), dir.string().c_str());
      return 0;
    } else if (std::filesystem::is_directory(arg)) {
      for (const auto& entry : std::filesystem::directory_iterator(arg)) {
        if (entry.is_regular_file()) {
          pool.push_back(ReadFile(entry.path()));
        }
      }
    } else {
      pool.push_back(ReadFile(arg));
    }
  }
  if (pool.empty()) {
    pool.emplace_back();
  }
  for (const auto& input : pool) {
    Run(input);
  }
  lsm::Random rnd(seed);
  for (uint64_t i = 0; i < runs; ++i) {
    Run(Mutate(pool, &rnd));
  }
  std::printf("%zu inputs and %llu mutations: every oracle held\n", pool.size(),
              static_cast<unsigned long long>(runs));
  return 0;
}
