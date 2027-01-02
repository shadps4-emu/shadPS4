# SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

find_package(PkgConfig QUIET)
pkg_search_module(NGHTTP2 QUIET IMPORTED_TARGET libnghttp2)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(NGHTTP2
    REQUIRED_VARS NGHTTP2_LINK_LIBRARIES
    VERSION_VAR NGHTTP2_VERSION
)

if (NGHTTP2_FOUND AND NOT TARGET nghttp2::nghttp2)
    add_library(nghttp2::nghttp2 ALIAS PkgConfig::NGHTTP2)
endif()
