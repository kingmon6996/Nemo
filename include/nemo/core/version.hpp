// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_CORE_VERSION_HPP
#define NEMO_CORE_VERSION_HPP

#include <string_view>

namespace nemo {

constexpr int VERSION_MAJOR = 0;
constexpr int VERSION_MINOR = 2;
constexpr int VERSION_PATCH = 6;

// Storage format version (independent from library version)
constexpr int STORAGE_FORMAT_VERSION = 2;

// Returns the human-readable library version string (e.g., "0.2.6")
std::string_view version() noexcept;

} // namespace nemo

#endif // NEMO_CORE_VERSION_HPP
