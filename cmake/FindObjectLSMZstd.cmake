# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# zstd, for lsm/compression.h. Its own build with make installs no CMake
# package, so this looks for the header and the library: ObjectLSM::Zstd.
find_path(ZSTD_INCLUDE_DIR zstd.h)
find_library(ZSTD_LIBRARY NAMES zstd libzstd zstd_static)
mark_as_advanced(ZSTD_INCLUDE_DIR ZSTD_LIBRARY)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(ObjectLSMZstd
  REQUIRED_VARS ZSTD_LIBRARY ZSTD_INCLUDE_DIR)

if(ObjectLSMZstd_FOUND AND NOT TARGET ObjectLSM::Zstd)
  add_library(ObjectLSM::Zstd UNKNOWN IMPORTED)
  set_target_properties(ObjectLSM::Zstd PROPERTIES
    IMPORTED_LOCATION "${ZSTD_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${ZSTD_INCLUDE_DIR}")
endif()
