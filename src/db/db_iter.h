// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The engine's user-facing iterator: turns a merged stream of internal keys
// into user keys at one snapshot sequence number.
//
// For each user key it yields the newest version with sequence <= the
// snapshot, and skips the key if that version is a tombstone. Bounds are
// [lower, upper) on user keys.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "format/dbformat.h"
#include "lsm/iterator.h"

namespace lsm {

// pin keeps alive what `internal` reads (MemTables, tables, caches); it is
// released after `internal` is destroyed.
std::unique_ptr<Iterator> NewDBIterator(std::shared_ptr<const void> pin,
                                        std::unique_ptr<Iterator> internal,
                                        const Comparator* user_comparator,
                                        SequenceNumber snapshot,
                                        std::optional<std::string> lower,
                                        std::optional<std::string> upper);

}  // namespace lsm
