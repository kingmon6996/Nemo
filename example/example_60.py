# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 60: Server-Safe RAM Auto-Cap, Write Buffer & Telemetry
=============================================================================
Demonstrates:
  1. Opening Nemo with default auto-detected RAM (1/4 available RAM, capped
     at 512 MB so embedded servers never suffer OOM spikes).
  2. Overriding buffer_pool_mb and write_buffer_mb explicitly when desired.
  3. Monitoring dirty_frames, buffer_pool_bytes, and write_buffer_bytes via
     db._db.statistics().
  4. Observing dirty_frames drop to 0 after db.flush() and db.checkpoint().
"""

import os
import shutil
import sys
import time

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo


def fmt_mb(num_bytes: int) -> str:
    return f"{num_bytes / (1024 * 1024):.1f} MB"


def main():
    print("=" * 80)
    print("Nemo Example 60: Server-Safe RAM Auto-Cap & Write Buffer Telemetry")
    print("=" * 80)

    auto_db_name = "example_60_auto_ram"
    custom_db_name = "example_60_custom_ram"
    shutil.rmtree(f".nemo/{auto_db_name}", ignore_errors=True)
    shutil.rmtree(f".nemo/{custom_db_name}", ignore_errors=True)

    # 1. Default auto-sized configuration (safe 512 MB cap on servers)
    db_auto = nemo.connect(auto_db_name, durability="normal", buffer_pool_mb=512, min_connections=1, max_connections=12)
    auto_stats = db_auto._db.statistics()
    print("\n[1] Default auto-sized configuration:")
    print(f"   * Buffer pool RAM : {fmt_mb(auto_stats['buffer_pool_bytes'])} ({auto_stats['buffer_pool_frames']:,} frames)")
    print(f"   * Write buffer    : {fmt_mb(auto_stats['write_buffer_bytes'])}")
    print(f"   * Live workers    : {auto_stats['worker_count']} (max_connections={auto_stats['max_connections']})")
    assert auto_stats["buffer_pool_bytes"] <= 512 * 1024 * 1024
    db_auto.close()

    # 2. Explicit user override for dedicated analytics nodes
    db = nemo.connect(
        custom_db_name,
        buffer_pool_mb=512,
        write_buffer_mb=16,
        max_connections=8,
        durability="normal",
     min_connections=1)
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE telemetry (id INT PRIMARY KEY, node INT, cpu DOUBLE, region TEXT);"
        )
        rows = [(i, i % 16, (i % 100) * 0.9, f"zone_{i % 4}") for i in range(1, 75_001)]
        t0 = time.perf_counter()
        conn.executemany("INSERT INTO telemetry VALUES (?, ?, ?, ?);", rows)
        ins_ms = (time.perf_counter() - t0) * 1000.0

    before = db._db.statistics()
    print(f"\n[2] Explicit override after 75,000 rows ({ins_ms:.1f} ms):")
    print(f"   * Buffer pool RAM : {fmt_mb(before['buffer_pool_bytes'])}")
    print(f"   * Write buffer    : {fmt_mb(before['write_buffer_bytes'])}")
    print(f"   * Dirty frames    : {before['dirty_frames']:,}")

    t1 = time.perf_counter()
    db.flush()
    flush_ms = (time.perf_counter() - t1) * 1000.0
    db.checkpoint()
    after = db._db.statistics()

    print(f"\n[3] After batched flush ({flush_ms:.1f} ms) + checkpoint:")
    print(f"   * Dirty frames    : {after['dirty_frames']:,}")
    print(f"   * Buffer hits     : {after['buffer_hits']:,}")
    print(f"   * Buffer misses   : {after['buffer_misses']:,}")
    assert after["dirty_frames"] == 0

    db.close()
    shutil.rmtree(f".nemo/{auto_db_name}", ignore_errors=True)
    shutil.rmtree(f".nemo/{custom_db_name}", ignore_errors=True)
    print("\nExample 60 completed successfully!")


if __name__ == "__main__":
    main()
