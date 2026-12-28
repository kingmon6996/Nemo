// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/core/config.hpp"
#include "nemo/core/constants.hpp"

namespace nemo {

Config::Config()
    : m_page_size(core::DEFAULT_PAGE_SIZE)
    , m_buffer_pool_size(core::DEFAULT_BUFFER_POOL_SIZE)
    , m_max_connections(100) // Sensible default
{
}

} // namespace nemo
