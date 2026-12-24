# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# LZ4, for lsm/compression.h. Its own build with make installs no CMake package,
# so this looks for the header and the library: ObjectLSM::Lz4.
find_path(LZ4_INCLUDE_DIR lz4.h)
find_library(LZ4_LIBRARY NAMES lz4 liblz4)
mark_as_advanced(LZ4_INCLUDE_DIR LZ4_LIBRARY)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(ObjectLSMLz4
  REQUIRED_VARS LZ4_LIBRARY LZ4_INCLUDE_DIR)

if(ObjectLSMLz4_FOUND AND NOT TARGET ObjectLSM::Lz4)
  add_library(ObjectLSM::Lz4 UNKNOWN IMPORTED)
  set_target_properties(ObjectLSM::Lz4 PROPERTIES
    IMPORTED_LOCATION "${LZ4_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${LZ4_INCLUDE_DIR}")
endif()
