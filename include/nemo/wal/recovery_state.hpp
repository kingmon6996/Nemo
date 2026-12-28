// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_WAL_RECOVERY_STATE_HPP
#define NEMO_WAL_RECOVERY_STATE_HPP

namespace nemo::wal {

enum class RecoveryState {
    NotRequired,
    Required,
    Analysis,
    Redo,
    Undo,
    Complete,
    Failed
};

} // namespace nemo::wal

#endif // NEMO_WAL_RECOVERY_STATE_HPP
