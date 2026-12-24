// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// Status: result of an operation (design doc, section 5).
#pragma once

#include <iosfwd>
#include <string>
#include <string_view>

namespace lsm {

enum class StatusCode {
  kOk = 0,
  kNotFound = 1,
  kCorruption = 2,
  kIOError = 3,
  kInvalidArgument = 4,
  // Extension over the design doc: a file written by a newer format version
  // (distinguishable from a damaged file).
  kNotSupported = 5,
  // A conditional write found its target taken: an object store write in
  // WriteMode::kIfAbsent to a key that already names an object.
  kAlreadyExists = 6,
  // Another engine has taken over the database, which lives in an object
  // store (docs/OBJECT_STORE.md 3.4): this one no longer writes to it.
  kFenced = 7,
};

// [[nodiscard]]: an ignored Status is a compiler warning. Deliberate
// "best effort" calls say so with IgnoreError().
class [[nodiscard]] Status {
 public:
  Status() : code_(StatusCode::kOk) {}
  Status(StatusCode code, std::string_view msg) : code_(code), msg_(msg) {}

  static Status OK() { return Status(); }
  static Status NotFound(std::string_view msg = {}) {
    return Status(StatusCode::kNotFound, msg);
  }
  static Status Corruption(std::string_view msg = {}) {
    return Status(StatusCode::kCorruption, msg);
  }
  static Status IOError(std::string_view msg = {}) {
    return Status(StatusCode::kIOError, msg);
  }
  static Status InvalidArgument(std::string_view msg = {}) {
    return Status(StatusCode::kInvalidArgument, msg);
  }
  static Status NotSupported(std::string_view msg = {}) {
    return Status(StatusCode::kNotSupported, msg);
  }
  static Status AlreadyExists(std::string_view msg = {}) {
    return Status(StatusCode::kAlreadyExists, msg);
  }
  static Status Fenced(std::string_view msg = {}) {
    return Status(StatusCode::kFenced, msg);
  }

  bool ok() const { return code_ == StatusCode::kOk; }
  bool is_not_found() const { return code_ == StatusCode::kNotFound; }
  bool is_corruption() const { return code_ == StatusCode::kCorruption; }
  bool is_io_error() const { return code_ == StatusCode::kIOError; }
  bool is_invalid_argument() const {
    return code_ == StatusCode::kInvalidArgument;
  }
  bool is_not_supported() const { return code_ == StatusCode::kNotSupported; }
  bool is_already_exists() const { return code_ == StatusCode::kAlreadyExists; }
  bool is_fenced() const { return code_ == StatusCode::kFenced; }

  StatusCode code() const { return code_; }
  const std::string& message() const { return msg_; }

  // Human readable form, e.g. "Corruption: block checksum mismatch".
  std::string to_string() const;

  // Marks a status as deliberately ignored (best-effort clean-up paths).
  void IgnoreError() const {}

  friend bool operator==(const Status& a, const Status& b) {
    return a.code_ == b.code_ && a.msg_ == b.msg_;
  }

 private:
  StatusCode code_;
  std::string msg_;
};

// Name of a code, e.g. "kCorruption".
const char* StatusCodeName(StatusCode code);

std::ostream& operator<<(std::ostream& os, StatusCode code);
std::ostream& operator<<(std::ostream& os, const Status& s);

}  // namespace lsm
