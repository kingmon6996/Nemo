# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 57: Demand-Driven Adaptive Workers & Connection Pooling
=============================================================================
Demonstrates:
  1. Starting with 1 active worker thread by default (never sized by CPU count).
  2. Connection-driven dynamic worker scaling (no min_workers/max_workers inputs).
  3. Configuring lazy connection pools with min_connections=1 and max_connections.
  4. Inspecting live runtime statistics via db._db.statistics().
  5. Safe concurrent writes across threads sharing an adaptive pool.
"""

import os
import shutil
import sys
import threading
from concurrent.futures import ThreadPoolExecutor

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo

DB_NAME = "example_57_adaptive_workers"


def main():
    print("=" * 80)
    print("Nemo Example 57: Adaptive Demand-Driven Workers & Connection Pooling")
    print("=" * 80)

    shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)

    # Open with connection bounds only: no min_workers/max_workers input needed.
    # Starts with 1 idle worker and scales dynamically from connections and load.
    db = nemo.connect(
        DB_NAME,
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=8,
        durability="normal",
    )

    stats = db._db.statistics()
    print("\n[1] Initial runtime statistics (idle):")
    print(f"   * Live workers    : {stats['worker_count']} (max_connections={stats['max_connections']})")
    print(f"   * Busy workers    : {stats['busy_workers']}")
    print(f"   * Queued tasks    : {stats['queued_tasks']}")
    print(f"   * Buffer pool RAM : {stats['buffer_pool_bytes'] // (1024 * 1024)} MB")
    print(f"   * Write buffer    : {stats['write_buffer_bytes'] // (1024 * 1024)} MB")
    assert stats["worker_count"] == 1
    assert stats["max_connections"] == 8

    with db.connect_sync() as conn:
        conn.execute("CREATE TABLE events (id INTEGER PRIMARY KEY, worker_id INTEGER, payload TEXT);")

    # Adaptive pool starts with min_connections=1 and grows up to max_connections=4 only as needed.
    print("\n[2] Running 4 concurrent writers via adaptive connection pool...")
    rows_per_worker = 250
    lock = threading.Lock()
    inserted_total = 0

    with db.create_pool_sync(max_connections=4, min_connections=1) as pool:
        def writer(wid: int) -> int:
            with pool.acquire() as conn:
                stmt = conn.prepare("INSERT INTO events (id, worker_id, payload) VALUES (?, ?, ?);")
                base = wid * rows_per_worker
                for i in range(1, rows_per_worker + 1):
                    stmt.execute((base + i, wid, f"event_w{wid}_{i}"))
            return rows_per_worker

        with ThreadPoolExecutor(max_workers=4) as executor:
            for count in executor.map(writer, range(4)):
                with lock:
                    inserted_total += count

    db.flush()
    db.checkpoint()

    with db.connect_sync() as conn:
        total = conn.execute("SELECT COUNT(*) FROM events;").fetchone()[0]
    print(f"   -> Inserted and verified {total:,} events (expected {inserted_total:,}).")
    assert total == inserted_total == 1000

    db.close()
    shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
    print("\nExample 57 completed successfully!")


if __name__ == "__main__":
    main()
