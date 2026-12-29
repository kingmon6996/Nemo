# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 62: High-Concurrency Mixed Reader/Writer Pooling
=============================================================================
Demonstrates:
  1. Connection-driven dynamic worker elasticity without manual worker knobs.
  2. Mixed concurrent writer and reader threads running simultaneously.
  3. Cross-connection read-your-own-writes consistency with dynamic micro-batches.
  4. Fast lock-free O(1) COUNT(*) and sharded BufferPool reads under write load.
"""

import os
import shutil
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo

DB_NAME = "example_62_mixed_rw_pool"


def main():
    print("=" * 80)
    print("Nemo Example 62: High-Concurrency Mixed Reader/Writer Pooling")
    print("=" * 80)

    shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)

    db = nemo.connect(
        DB_NAME,
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    )
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE orders (id INT PRIMARY KEY, worker INT, amount DOUBLE, status TEXT);"
        )

    writer_threads = 4
    rows_per_writer = 2_000
    reader_threads = 3
    stop_readers = threading.Event()
    read_samples = []
    sample_lock = threading.Lock()

    t0 = time.perf_counter()
    with db.create_pool_sync(min_connections=1, max_connections=10) as pool:
        def run_writer(wid: int) -> int:
            with pool.acquire() as conn:
                stmt = conn.prepare("INSERT INTO orders VALUES (?, ?, ?, ?);")
                base = wid * rows_per_writer
                for i in range(rows_per_writer):
                    stmt.execute((base + i, wid, (i % 500) * 1.5, "active"))
            return rows_per_writer

        def run_reader(rid: int) -> int:
            ops = 0
            last_seen = 0
            with pool.acquire() as conn:
                while not stop_readers.is_set() or ops < 5:
                    cnt = conn.execute("SELECT COUNT(*) FROM orders;").fetchone()[0]
                    assert cnt >= last_seen, f"Non-monotonic count on reader {rid}: {cnt} < {last_seen}"
                    last_seen = cnt
                    ops += 1
            with sample_lock:
                read_samples.append((rid, ops, last_seen))
            return ops

        with ThreadPoolExecutor(max_workers=writer_threads + reader_threads) as ex:
            r_futs = [ex.submit(run_reader, r) for r in range(reader_threads)]
            w_futs = [ex.submit(run_writer, w) for w in range(writer_threads)]
            written = sum(f.result() for f in w_futs)
            stop_readers.set()
            total_reads = sum(f.result() for f in r_futs)

    elapsed = time.perf_counter() - t0
    db.flush()
    db.checkpoint()

    with db.connect_sync() as conn:
        final_cnt = conn.execute("SELECT COUNT(*) FROM orders;").fetchone()[0]
    stats = db._db.statistics()

    print(f"\n[1] Mixed workload finished in {elapsed:.3f}s:")
    print(f"   * Written rows     : {written:,} (verified {final_cnt:,})")
    print(f"   * Concurrent reads : {total_reads:,} monotonic COUNT(*) checks")
    print(f"   * Reader snapshots : {read_samples}")
    print(f"   * Buffer hit ratio : {stats['buffer_hits'] / max(1, stats['buffer_hits'] + stats['buffer_misses']):.2%}")
    assert final_cnt == writer_threads * rows_per_writer

    db.close()
    shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
    print("\nExample 62 completed successfully!")


if __name__ == "__main__":
    main()
