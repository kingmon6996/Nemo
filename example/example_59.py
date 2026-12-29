# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 59: WAL Checkpoint Truncation, Compact Storage & VACUUM
=============================================================================
Demonstrates:
  1. Compact on-disk row storage (4-byte slots, 6-byte headers, varint lengths).
  2. Single-record InsertAutoCommit WAL framing.
  3. Active WAL segment rotation and truncation during db.checkpoint().
  4. Reclaiming trailing unused data pages using SQL VACUUM.
  5. Verifying full durability across database reopen.
"""

import os
import shutil
import sys

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo

DB_NAME = "example_59_wal_vacuum"


def folder_breakdown(path: str) -> tuple[int, int, int]:
    total = 0
    data_bytes = 0
    wal_bytes = 0
    for root, _, files in os.walk(path):
        for fname in files:
            fpath = os.path.join(root, fname)
            size = os.path.getsize(fpath)
            total += size
            if fname == "data.nm":
                data_bytes += size
            elif fname.endswith(".wal"):
                wal_bytes += size
    return total, data_bytes, wal_bytes


def main():
    print("=" * 80)
    print("Nemo Example 59: WAL Checkpoint Truncation & VACUUM")
    print("=" * 80)

    db_dir = os.path.join(".nemo", DB_NAME)
    shutil.rmtree(db_dir, ignore_errors=True)

    row_count = 3000
    db = nemo.connect(DB_NAME, buffer_pool_mb=512, durability="normal", min_connections=1, max_connections=12)
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE audit_log (id INTEGER PRIMARY KEY, user TEXT, action TEXT, payload TEXT);"
        )
        stmt = conn.prepare(
            "INSERT INTO audit_log (id, user, action, payload) VALUES (?, ?, ?, ?);"
        )
        for i in range(1, row_count + 1):
            stmt.execute((i, f"user_{i}", "write", f'{{"seq":{i},"ok":true}}'))

    db.flush()
    total_before, data_before, wal_before = folder_breakdown(db_dir)
    print("\n[1] After inserting 3,000 rows (before checkpoint):")
    print(f"   * Total: {total_before:,} B | data.nm: {data_before:,} B | WAL: {wal_before:,} B")

    db.checkpoint()
    total_after, data_after, wal_after = folder_breakdown(db_dir)
    print("\n[2] After db.checkpoint() (active WAL rotated & old segments removed):")
    print(f"   * Total: {total_after:,} B | data.nm: {data_after:,} B | WAL: {wal_after:,} B")
    assert wal_after < wal_before or wal_after < 65536

    with db.connect_sync() as conn:
        conn.execute("VACUUM;")
        cnt = conn.execute("SELECT COUNT(*) FROM audit_log;").fetchone()[0]
    assert cnt == row_count
    db.close()

    # Reopen and verify all rows survived checkpoint truncation + VACUUM
    db2 = nemo.connect(DB_NAME, buffer_pool_mb=512, durability="normal", min_connections=1, max_connections=12)
    with db2.connect_sync() as conn:
        reopened_cnt = conn.execute("SELECT COUNT(*) FROM audit_log;").fetchone()[0]
    db2.close()
    print(f"\n[3] Reopened after checkpoint + VACUUM: verified {reopened_cnt:,} / {row_count:,} rows.")
    assert reopened_cnt == row_count

    shutil.rmtree(db_dir, ignore_errors=True)
    print("\nExample 59 completed successfully!")


if __name__ == "__main__":
    main()
