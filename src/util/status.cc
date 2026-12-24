// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "lsm/status.h"

#include <ostream>

namespace lsm {

std::string Status::to_string() const {
  const char* prefix = "Unknown";
  switch (code_) {
    case StatusCode::kOk:
      return "OK";
    case StatusCode::kNotFound:
      prefix = "NotFound";
      break;
    case StatusCode::kCorruption:
      prefix = "Corruption";
      break;
    case StatusCode::kIOError:
      prefix = "IO error";
      break;
    case StatusCode::kInvalidArgument:
      prefix = "Invalid argument";
      break;
    case StatusCode::kNotSupported:
      prefix = "Not supported";
      break;
    case StatusCode::kAlreadyExists:
      prefix = "Already exists";
      break;
    case StatusCode::kFenced:
      prefix = "Fenced";
      break;
  }
  std::string result(prefix);
  if (!msg_.empty()) {
    result.append(": ");
    result.append(msg_);
  }
  return result;
}

const char* StatusCodeName(StatusCode code) {
  switch (code) {
    case StatusCode::kOk:
      return "kOk";
    case StatusCode::kNotFound:
      return "kNotFound";
    case StatusCode::kCorruption:
      return "kCorruption";
    case StatusCode::kIOError:
      return "kIOError";
    case StatusCode::kInvalidArgument:
      return "kInvalidArgument";
    case StatusCode::kNotSupported:
      return "kNotSupported";
    case StatusCode::kAlreadyExists:
      return "kAlreadyExists";
    case StatusCode::kFenced:
      return "kFenced";
  }
  return "kUnknown";
}

std::ostream& operator<<(std::ostream& os, StatusCode code) {
  return os << StatusCodeName(code);
}

std::ostream& operator<<(std::ostream& os, const Status& s) {
  return os << s.to_string();
}

}  // namespace lsm
