// Iterator over a whole sorted level as one sequence.
//
// The tables of Level 1 are sorted and do not overlap, so at most one of them
// can hold a given key. The iterator opens the table it needs and goes on to
// the next one when that table ends: a scan of one entry reads blocks of one
// table, however many the level has (design doc 9.2).
#pragma once

#include <memory>
#include <vector>

#include "db/version_set.h"
#include "lsm/comparator.h"
#include "lsm/iterator.h"

namespace lsm {

// files is sorted by key and without overlaps, as Version::files[1]; it must
// stay alive and unchanged as long as the iterator. comparator orders the
// internal keys. Errors are sticky (lsm/iterator.h).
std::unique_ptr<Iterator> NewLevelIterator(
    const std::vector<std::shared_ptr<TableFile>>* files,
    const Comparator* comparator);

}  // namespace lsm
