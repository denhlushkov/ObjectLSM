// Key checks shared by the object store implementations.
#pragma once

#include <string_view>

#include "lsm/status.h"

namespace lsm {

// Checks text by the key rules of lsm/object_store.h, except that it may be
// empty: the rule for the prefix and start_after arguments of List. what
// names the argument in the message.
Status CheckObjectKeyText(std::string_view text, const char* what);

}  // namespace lsm
