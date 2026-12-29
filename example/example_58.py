# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 58: Durability Modes & High-Speed Prepared Statements
=============================================================================
Demonstrates:
  1. Selecting WAL durability mode: 'full' (strict per-commit fsync),
     'normal' (adaptive micro-batch flush), and 'off' (manual flush).
  2. Reusing conn.prepare() with direct CompiledInsertPlan binding.
  3. Comparing single-writer autocommit throughput across durability modes.
  4. Validating full persistence after db.flush() + db.checkpoint() + reopen.
"""

import os
import shutil
import sys
import time

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo

SQL_CREATE = "CREATE TABLE metrics (id INTEGER PRIMARY KEY, label TEXT, value DOUBLE);"
SQL_INSERT = "INSERT INTO metrics (id, label, value) VALUES (?, ?, ?);"


def run_mode(mode: str, count: int) -> None:
    db_name = f"example_58_durability_{mode}"
    shutil.rmtree(f".nemo/{db_name}", ignore_errors=True)

    db = nemo.connect(db_name, buffer_pool_mb=512, durability=mode, min_connections=1, max_connections=12)
    with db.connect_sync() as conn:
        conn.execute(SQL_CREATE)

    started = time.perf_counter()
    with db.connect_sync() as conn:
        stmt = conn.prepare(SQL_INSERT)
        for i in range(1, count + 1):
            stmt.execute((i, f"metric_{i}", i * 0.25))
    elapsed = time.perf_counter() - started

    db.flush()
    db.checkpoint()
    db.close()

    # Reopen and confirm durability
    db_check = nemo.connect(db_name, buffer_pool_mb=512, durability=mode, min_connections=1, max_connections=12)
    with db_check.connect_sync() as conn:
        verified = conn.execute("SELECT COUNT(*) FROM metrics;").fetchone()[0]
    db_check.close()
    assert verified == count

    print(
        f"   * durability={mode:<6} | {count:,} rows in {elapsed:.4f}s "
        f"| {count / max(elapsed, 1e-9):>10,.0f} rows/s | verified={verified:,}"
    )
    shutil.rmtree(f".nemo/{db_name}", ignore_errors=True)


def main():
    print("=" * 80)
    print("Nemo Example 58: Durability Modes & Fast Prepared Statements")
    print("=" * 80)

    print("\n[1] Single-writer prepared autocommit inserts across modes:")
    run_mode("full", 100)
    run_mode("normal", 1000)
    run_mode("off", 1000)

    print("\n[2] Verifying invalid durability rejection:")
    try:
        nemo.connect("example_58_invalid", durability="invalid_mode", buffer_pool_mb=512, min_connections=1, max_connections=12)
        raise AssertionError("Expected ValueError for invalid durability mode")
    except ValueError as exc:
        print(f"   -> Correctly rejected invalid mode: {exc}")

    print("\nExample 58 completed successfully!")


if __name__ == "__main__":
    main()
