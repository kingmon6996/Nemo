// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/sql/source_location.hpp"
#include <sstream>

namespace nemo::sql {

std::string SourceLocation::to_string() const {
    std::stringstream ss;
    ss << "line " << line << ", column " << column;
    return ss.str();
}

} // namespace nemo::sql
