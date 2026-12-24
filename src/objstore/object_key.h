// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Key checks shared by the object store implementations.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// Checks text by the key rules of lsm/object_store.h, except that it may be
// empty: the rule for the prefix and start_after arguments of List. what
// names the argument in the message.
Status CheckObjectKeyText(std::string_view text, const char* what);

// The checks of ObjectStore::DeleteMany: InvalidArgument if one of keys is
// not valid, and then *failed, if not null, holds all of them; else it is
// empty.
Status CheckObjectKeys(const std::vector<std::string>& keys,
                       std::vector<std::string>* failed);

}  // namespace lsm
