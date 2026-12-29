# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 61: True Live-Row VACUUM Compaction & Footprint Metrics
=============================================================================
Demonstrates:
  1. Compact zigzag varint integer encoding reducing table footprint.
  2. Deleting 50% of rows across every page (high internal fragmentation).
  3. Running SQL VACUUM to repack live rows, relocate high pages low,
     truncate data.nm, and trim WAL segments on checkpoint.
  4. Reopening the compacted database and verifying exact row count and sums.
"""

import os
import shutil
import sys
import time

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo

DB_NAME = "example_61_vacuum_compaction"


def sizes_mb(db_dir: str) -> tuple[float, float]:
    data_path = os.path.join(db_dir, "data.nm")
    data_mb = os.path.getsize(data_path) / (1024 * 1024) if os.path.exists(data_path) else 0.0
    wal_bytes = 0
    wal_dir = os.path.join(db_dir, "wal")
    if os.path.isdir(wal_dir):
        for fn in os.listdir(wal_dir):
            wal_bytes += os.path.getsize(os.path.join(wal_dir, fn))
    return data_mb, wal_bytes / (1024 * 1024)


def main():
    print("=" * 80)
    print("Nemo Example 61: True Live-Row VACUUM Compaction & Footprint Metrics")
    print("=" * 80)

    db_dir = os.path.join(".nemo", DB_NAME)
    shutil.rmtree(db_dir, ignore_errors=True)

    total_rows = 120_000
    db = nemo.connect(DB_NAME, buffer_pool_mb=512, durability="normal", min_connections=1, max_connections=12)
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE ledger (id INT PRIMARY KEY, bucket INT, amount DOUBLE, note TEXT);"
        )
        chunk = 10_000
        for base in range(0, total_rows, chunk):
            batch = [
                (i, i % 10, float(i) * 0.75, f"entry_{i:06d}")
                for i in range(base, base + chunk)
            ]
            conn.executemany("INSERT INTO ledger VALUES (?, ?, ?, ?);", batch)

    db.checkpoint()
    full_mb, full_wal = sizes_mb(db_dir)
    print(f"\n[1] Initial {total_rows:,} rows:")
    print(f"   * data.nm: {full_mb:.2f} MB | WAL: {full_wal:.4f} MB")

    # Delete 50% evenly across all pages (buckets 0..4)
    with db.connect_sync() as conn:
        conn.execute("DELETE FROM ledger WHERE bucket < 5;")
    db.checkpoint()
    del_mb, del_wal = sizes_mb(db_dir)
    print("\n[2] After deleting 50% (buckets 0..4) before VACUUM:")
    print(f"   * data.nm: {del_mb:.2f} MB | WAL: {del_wal:.4f} MB")

    t0 = time.perf_counter()
    with db.connect_sync() as conn:
        conn.execute("VACUUM;")
    db.checkpoint()
    vac_ms = (time.perf_counter() - t0) * 1000.0
    vac_mb, vac_wal = sizes_mb(db_dir)
    saved_pct = (1.0 - vac_mb / max(full_mb, 1e-9)) * 100.0

    print(f"\n[3] After VACUUM ({vac_ms:.1f} ms) + checkpoint:")
    print(f"   * data.nm: {vac_mb:.2f} MB ({saved_pct:.1f}% reclaimed) | WAL: {vac_wal:.4f} MB")
    db.close()

    # Reopen and verify integrity
    db2 = nemo.connect(DB_NAME, buffer_pool_mb=512, durability="normal", min_connections=1, max_connections=12)
    with db2.connect_sync() as conn:
        cnt = conn.execute("SELECT COUNT(*) FROM ledger;").fetchone()[0]
        sum_b = conn.execute("SELECT SUM(bucket) FROM ledger;").fetchone()[0]
    db2.close()

    expected_sum = (total_rows // 10) * (5 + 6 + 7 + 8 + 9)
    print(f"\n[4] Reopen verification: rows={cnt:,}, SUM(bucket)={sum_b:,.0f}")
    assert cnt == total_rows // 2
    assert abs(sum_b - expected_sum) < 1e-3

    shutil.rmtree(db_dir, ignore_errors=True)
    print("\nExample 61 completed successfully!")


if __name__ == "__main__":
    main()
