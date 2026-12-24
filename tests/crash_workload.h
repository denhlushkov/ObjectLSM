// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// A random workload whose result is known after every operation: what the
// tests run while the power, a file-system call or the process fails.
#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "engine_fixtures.h"
#include "lsm/db.h"
#include "lsm/write_batch.h"
#include "test_util.h"
#include "util/random.h"

namespace lsm::test {

struct WorkOp {
  enum Kind { kPut, kDelete, kBatch, kFlush, kCompact } kind = kPut;
  std::string key;
  std::string value;
  std::vector<WorkOp> writes;  // of a kBatch: each a kPut or a kDelete
};

// An operation that writes: it either takes effect whole or not at all.
inline bool IsWrite(const WorkOp& op) {
  return op.kind == WorkOp::kPut || op.kind == WorkOp::kDelete ||
         op.kind == WorkOp::kBatch;
}

inline std::vector<WorkOp> CrashWorkload(int n) {
  Random rnd(17);
  auto write = [&rnd](bool may_delete) {
    WorkOp op{WorkOp::kPut, NumberKey(rnd.Uniform(30)), "", {}};
    if (may_delete && rnd.OneIn(4)) {
      op.kind = WorkOp::kDelete;
    } else {
      op.value = RandomString(&rnd, 10 + rnd.Uniform(60));
    }
    return op;
  };
  std::vector<WorkOp> ops;
  for (int i = 0; i < n; ++i) {
    const uint64_t r = rnd.Uniform(25);
    WorkOp op;
    if (r == 0) {
      op.kind = WorkOp::kFlush;
    } else if (r == 1) {
      op.kind = WorkOp::kCompact;
    } else if (r < 6) {
      op = WorkOp{WorkOp::kDelete, NumberKey(rnd.Uniform(30)), "", {}};
    } else if (r < 10) {
      op.kind = WorkOp::kBatch;
      const uint64_t writes = 2 + rnd.Uniform(4);
      for (uint64_t w = 0; w < writes; ++w) {
        op.writes.push_back(write(/*may_delete=*/true));
      }
    } else {
      op = write(/*may_delete=*/false);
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
    case WorkOp::kBatch: {
      WriteBatch batch;
      for (const WorkOp& w : op.writes) {
        Status s = w.kind == WorkOp::kPut ? batch.Put(w.key, w.value)
                                          : batch.Delete(w.key);
        if (!s.ok()) {
          return s;
        }
      }
      return db->Write(batch);
    }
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
  } else if (op.kind == WorkOp::kBatch) {
    for (const WorkOp& w : op.writes) {
      ApplyOp(model, w);
    }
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
