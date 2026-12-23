// Recovery of the MemTables that were not flushed when the engine stopped:
// which WAL files Open replays, and the replay itself (design doc 9.2).
//
// The rule behind every check: what Open recovers is the sequence of
// acknowledged writes up to some point, without a gap. The only writes that
// may be missing are the last ones, which the crash cut off. A log that is
// missing, or that is cut short although later writes exist, breaks this, so
// Open refuses it with Corruption and changes no file.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "db/builder.h"
#include "db/version_set.h"
#include "format/dbformat.h"
#include "lsm/env.h"
#include "lsm/object_store.h"
#include "lsm/options.h"
#include "lsm/status.h"

namespace lsm {

struct ReplayedLog {
  FileNumber number;
  // The size that the manifest recorded when the log was closed; nothing for
  // the newest log, and for a log that the manifest does not name.
  std::optional<uint64_t> final_size;
  // True for a log that the manifest should name but does not. A log gets its
  // first record only after the manifest named it, so this one was created
  // just before a crash and is empty. If it is not, the manifest lost its end.
  bool unnamed = false;
};

// Chooses the logs to replay, oldest first: every WAL file among `names` (the
// files of the database directory) with a number of at least log_number.
// Corruption if a log that the manifest names is not there.
//
// Older versions of the engine named no logs: their manifests have a
// log_number above 0 and no live logs, which a manifest of this version never
// has. All their logs are replayed, and none counts as unnamed.
Status ChooseLogs(const std::vector<std::string>& names, FileNumber log_number,
                  const LiveLogs& live_logs, std::vector<ReplayedLog>* logs);

struct ReplayResult {
  std::vector<FileMetaData> tables;  // Level-0 tables with the replayed writes
  TableIndexes indexes;              // of those tables
  SequenceNumber last_sequence = 0;
};

// Replays logs (from ChooseLogs) into new Level-0 tables of dbname. The writes
// get the sequence numbers after last_sequence, in order. Returns Corruption,
// with the name of the file, if
//  * a record is damaged;
//  * a closed log does not have its recorded size, or does not end cleanly;
//  * an unnamed log holds a record;
//  * a log is cut short (torn tail) and a later log holds a record. A torn
//    tail after which nothing was written is the trace of a crash: accepted.
// On failure the tables that were written are removed again.
Status ReplayLogs(Env& env, const std::string& dbname, const Options& options,
                  const InternalKeyComparator& icmp,
                  const std::vector<ReplayedLog>& logs,
                  SequenceNumber last_sequence,
                  const std::function<FileNumber()>& new_file_number,
                  ReplayResult* result);

// What ReplayWalObjects found besides the writes.
struct WalObjectsReplayed {
  // This writer's fence: the WAL object after the last one replayed.
  uint64_t fence = 0;
  // The replayed objects that hold writes; they are obsolete once the tables
  // are recorded. Fences hold none.
  std::vector<uint64_t> data_objects;
};

// The same for a database in an object store (db/object_log.h): replays the
// WAL objects of prefix from wal_start on, then fences them. The objects
// must be numbered wal_start, wal_start + 1, ... without a gap, and their
// epochs must not decrease. The fence is an object without writes, written
// by `writer` in kIfAbsent mode after the last one: a writer that took the
// database over earlier fails to write that number, and learns that it is
// fenced. If such a writer wrote the number first, its object is replayed
// too, and the fence goes after it. Returns
//  * Corruption: a missing or damaged object, or epochs that decrease;
//  * Fenced: an object of a later epoch than writer's: another writer has
//    taken the database over since.
// On failure the tables that were written are removed again.
Status ReplayWalObjects(ObjectStore& store, const std::string& prefix,
                        uint64_t wal_start, const WriterTag& writer, Env& env,
                        const std::string& dbname, const Options& options,
                        const InternalKeyComparator& icmp,
                        SequenceNumber last_sequence,
                        const std::function<FileNumber()>& new_file_number,
                        ReplayResult* result, WalObjectsReplayed* replayed);

}  // namespace lsm
