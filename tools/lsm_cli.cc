// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// lsm_cli: look at and change a database by hand.
//
//   lsm_cli [--sync] DB_PATH                    interactive: commands from stdin
//   lsm_cli [--sync] DB_PATH COMMAND [ARGS...]  runs one command
//
// Commands:
//   put KEY VALUE        (interactive: VALUE is the rest of the line after one
//                        space, and may be empty)
//   get KEY
//   del KEY
//   scan [START [END]]   keys in [START, END); at most 1000 are shown
//   count                number of live keys
//   stats                files per level, last sequence number, background work
//   flush                write the MemTable to a Level-0 table
//   compact              flush, then compact Level 0 into Level 1
//   check                verify the invariants of the file set
//   help, quit
//
// The database is created if it does not exist. --sync fsyncs the WAL after
// every put and delete. Keys and values are text; bytes that are not
// printable are shown as \xHH. The exit code of a single command is 0 on
// success, 1 for NotFound and 2 for any other error.
#include <cstdio>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#define LSM_ISATTY(fd) _isatty(fd)
#define LSM_FILENO(f) _fileno(f)
#else
#include <unistd.h>
#define LSM_ISATTY(fd) isatty(fd)
#define LSM_FILENO(f) fileno(f)
#endif

#include "lsm/db.h"

namespace {

constexpr size_t kMaxShown = 1000;

std::string Printable(std::string_view s) {
  std::string out;
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    if (c == '\\') {
      out += "\\\\";
    } else if (c >= 0x20 && c < 0x7f) {
      out.push_back(ch);
    } else {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\x%02X", c);
      out += buf;
    }
  }
  return out;
}

int Report(const lsm::Status& s) {
  if (s.ok()) {
    std::printf("OK\n");
    return 0;
  }
  std::printf("%s\n", s.to_string().c_str());
  return s.is_not_found() ? 1 : 2;
}

void Help() {
  std::printf(
      "  put KEY VALUE        insert or overwrite\n"
      "  get KEY              print the value\n"
      "  del KEY              delete\n"
      "  scan [START [END]]   keys in [START, END), at most %zu shown\n"
      "  count                number of live keys\n"
      "  stats                files per level, sequence number, background "
      "work\n"
      "  flush                write the MemTable to a Level-0 table\n"
      "  compact              flush, then compact Level 0 into Level 1\n"
      "  check                verify the invariants of the file set\n"
      "  help, quit\n",
      kMaxShown);
}

int Scan(lsm::StorageEngine* db, const std::vector<std::string>& args) {
  std::unique_ptr<lsm::Iterator> it;
  if (args.size() >= 3) {
    it = db->Scan(args[1], args[2]);  // positioned at its first entry
  } else {
    it = db->NewIterator();
    if (args.size() == 2) {
      it->Seek(args[1]);
    } else {
      it->SeekToFirst();
    }
  }
  size_t shown = 0;
  size_t more = 0;
  for (; it->Valid(); it->Next()) {
    if (shown < kMaxShown) {
      std::printf("%s => %s\n", Printable(it->key()).c_str(),
                  Printable(it->value()).c_str());
      ++shown;
    } else {
      ++more;
    }
  }
  if (more > 0) {
    std::printf("... and %zu more\n", more);
  }
  if (!it->status().ok()) {
    return Report(it->status());
  }
  std::printf("(%zu keys)\n", shown + more);
  return 0;
}

// Runs one command; returns the exit code (see the header comment).
int Execute(lsm::StorageEngine* db, const std::vector<std::string>& args) {
  const std::string& cmd = args[0];
  auto usage = [](const char* text) {
    std::printf("usage: %s\n", text);
    return 2;
  };
  if (cmd == "put") {
    return args.size() == 3 ? Report(db->Put(args[1], args[2]))
                            : usage("put KEY VALUE");
  }
  if (cmd == "get") {
    if (args.size() != 2) {
      return usage("get KEY");
    }
    std::string value;
    const lsm::Status s = db->Get(args[1], &value);
    if (!s.ok()) {
      return Report(s);
    }
    std::printf("%s\n", Printable(value).c_str());
    return 0;
  }
  if (cmd == "del") {
    return args.size() == 2 ? Report(db->Delete(args[1])) : usage("del KEY");
  }
  if (cmd == "scan") {
    return args.size() <= 3 ? Scan(db, args) : usage("scan [START [END]]");
  }
  if (cmd == "count") {
    auto it = db->NewIterator();
    size_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ++n;
    }
    if (!it->status().ok()) {
      return Report(it->status());
    }
    std::printf("%zu\n", n);
    return 0;
  }
  if (cmd == "stats") {
    const lsm::EngineStats st = db->GetStats();
    for (size_t level = 0; level < st.levels.size(); ++level) {
      std::printf("level %zu files:        %zu (%llu bytes)\n", level,
                  st.levels[level].files,
                  static_cast<unsigned long long>(st.levels[level].bytes));
    }
    std::printf("last sequence:        %llu\n",
                static_cast<unsigned long long>(st.last_sequence));
    std::printf("flushes (this run):   %llu\n",
                static_cast<unsigned long long>(st.flushes));
    std::printf("compactions (run):    %llu\n",
                static_cast<unsigned long long>(st.compactions));
    std::printf("entries dropped:      %llu\n",
                static_cast<unsigned long long>(st.compaction_entries_dropped));
    std::printf("tables moved:         %llu\n",
                static_cast<unsigned long long>(st.compaction_tables_moved));
    return 0;
  }
  if (cmd == "flush") {
    return Report(db->FlushMemTable());
  }
  if (cmd == "compact") {
    return Report(db->CompactAll());
  }
  if (cmd == "check") {
    return Report(db->CheckInvariants());
  }
  if (cmd == "help") {
    Help();
    return 0;
  }
  std::printf("unknown command '%s' (try help)\n", cmd.c_str());
  return 2;
}

// Splits an interactive line. For put, the value is the rest of the line
// after the key and one space, so it may contain spaces. A line that ends
// right after the key has no value: the result has two words only.
std::vector<std::string> SplitLine(const std::string& line) {
  std::istringstream in(line);
  std::vector<std::string> args;
  std::string word;
  if (!(in >> word)) {
    return args;
  }
  args.push_back(word);
  if (word == "put") {
    std::string key;
    if (!(in >> key)) {
      return args;
    }
    args.push_back(key);
    std::string rest;
    if (std::getline(in, rest)) {
      args.push_back(rest.substr(1));
    }
    return args;
  }
  while (in >> word) {
    args.push_back(word);
  }
  return args;
}

int Interactive(lsm::StorageEngine* db) {
  const bool tty = LSM_ISATTY(LSM_FILENO(stdin)) != 0;
  if (tty) {
    std::printf("type help for the commands, quit to leave\n");
  }
  std::string line;
  while (true) {
    if (tty) {
      std::printf("lsm> ");
      std::fflush(stdout);
    }
    if (!std::getline(std::cin, line)) {
      break;
    }
    const std::vector<std::string> args = SplitLine(line);
    if (args.empty()) {
      continue;
    }
    if (args[0] == "quit" || args[0] == "exit") {
      break;
    }
    Execute(db, args);
    std::fflush(stdout);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  lsm::Options options;
  int first = 1;
  if (first < argc && std::string_view(argv[first]) == "--sync") {
    options.sync_wal = true;
    ++first;
  }
  if (first >= argc) {
    std::fprintf(stderr, "usage: %s [--sync] DB_PATH [COMMAND [ARGS...]]\n",
                 argv[0]);
    Help();
    return 2;
  }
  const std::string path = argv[first];
  std::unique_ptr<lsm::StorageEngine> db;
  lsm::Status s = lsm::StorageEngine::Open(path, options, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "open %s: %s\n", path.c_str(), s.to_string().c_str());
    return 2;
  }
  int code = 0;
  if (first + 1 < argc) {
    std::vector<std::string> args(argv + first + 1, argv + argc);
    code = Execute(db.get(), args);
  } else {
    code = Interactive(db.get());
  }
  s = db->Close();
  if (!s.ok()) {
    std::fprintf(stderr, "close: %s\n", s.to_string().c_str());
    return 2;
  }
  return code;
}
