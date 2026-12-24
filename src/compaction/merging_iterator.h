// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// K-way merge of sorted iterators (design doc, section 2.1.4) with a
// std::priority_queue holding the current entry of every child.
//
// The children are ordered by recency: children[0] is the newest source.
// For equal keys the newer child comes first (internal keys are unique
// across sources, so this only matters for plain-key merges).
// Forward-only. Errors are sticky (lsm/iterator.h): the first child error
// stops the merge.
#pragma once

#include <memory>
#include <vector>

#include "lsm/comparator.h"
#include "lsm/iterator.h"

namespace lsm {

std::unique_ptr<Iterator> NewMergingIterator(
    const Comparator* comparator,
    std::vector<std::unique_ptr<Iterator>> children);

}  // namespace lsm
