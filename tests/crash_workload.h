// A random workload whose result is known after every operation: what the
// tests run while the power, a file-system call or the process fails.
#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "engine_fixtures.h"
#include "lsm/db.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm::test {

struct WorkOp {
  enum Kind { kPut, kDelete, kFlush, kCompact } kind;
  std::string key;
  std::string value;
};

inline std::vector<WorkOp> CrashWorkload(int n) {
  Random rnd(17);
  std::vector<WorkOp> ops;
  for (int i = 0; i < n; ++i) {
    WorkOp op{WorkOp::kPut, NumberKey(rnd.Uniform(30)), ""};
    const uint64_t r = rnd.Uniform(25);
    if (r == 0) {
      op.kind = WorkOp::kFlush;
    } else if (r == 1) {
      op.kind = WorkOp::kCompact;
    } else if (r < 6) {
      op.kind = WorkOp::kDelete;
    } else {
      op.value = RandomString(&rnd, 10 + rnd.Uniform(60));
    }
    ops.push_back(std::move(op));
  }
  return ops;
}

inline Status Execute(StorageEngine* db, const WorkOp& op) {
  switch (op.kind) {
    case WorkOp::kPut:
      return db->Put(op.key, op.value);
    case WorkOp::kDelete:
      return db->Delete(op.key);
    case WorkOp::kFlush:
      return db->FlushMemTable();
    case WorkOp::kCompact:
      return db->CompactAll();
  }
  return Status::OK();
}

inline void ApplyOp(KVMap* model, const WorkOp& op) {
  if (op.kind == WorkOp::kPut) {
    (*model)[op.key] = op.value;
  } else if (op.kind == WorkOp::kDelete) {
    model->erase(op.key);
  }
}

inline KVMap ModelAfter(const std::vector<WorkOp>& ops, size_t n) {
  KVMap model;
  for (size_t i = 0; i < n && i < ops.size(); ++i) {
    ApplyOp(&model, ops[i]);
  }
  return model;
}

}  // namespace lsm::test
