// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "lsm/env.h"

#include <memory>

namespace lsm {

// Windows separates names by either slash.
#if defined(_WIN32)
constexpr char kSlashes[] = "/\\";
#else
constexpr char kSlashes[] = "/";
#endif

std::string DirName(const std::string& path) {
  const size_t name_end = path.find_last_not_of(kSlashes);
  if (name_end == std::string::npos) {
    return path.substr(0, 1);  // "" or the root
  }
  const size_t slash = path.find_last_of(kSlashes, name_end);
  if (slash == std::string::npos) {
    return std::string();
  }
  const size_t dir_end = path.find_last_not_of(kSlashes, slash);
  return path.substr(0, dir_end == std::string::npos ? 1 : dir_end + 1);
}

Status WriteStringToFile(Env* env, std::string_view data,
                         const std::string& fname, bool sync) {
  std::unique_ptr<WritableFile> file;
  Status s = env->NewWritableFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  s = file->Append(data);
  if (s.ok() && sync) {
    s = file->Sync();
  }
  if (s.ok()) {
    s = file->Close();
  }
  file.reset();
  if (!s.ok()) {
    env->RemoveFile(fname).IgnoreError();  // best effort
  }
  return s;
}

Status ReadFileToString(Env* env, const std::string& fname, std::string* data) {
  data->clear();
  std::unique_ptr<SequentialFile> file;
  Status s = env->NewSequentialFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  constexpr size_t kBufferSize = 8192;
  auto space = std::make_unique<char[]>(kBufferSize);
  while (true) {
    std::string_view fragment;
    s = file->Read(kBufferSize, &fragment, space.get());
    if (!s.ok() || fragment.empty()) {
      break;
    }
    data->append(fragment.data(), fragment.size());
  }
  return s;
}

}  // namespace lsm
