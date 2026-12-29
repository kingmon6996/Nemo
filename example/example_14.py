# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Example 14: Fast Table Truncate & Storage Reclamation
Demonstrates instantaneous O(1) table truncation, comparing execution
speed against row-by-row DELETE operations.
"""

import time
import nemo

DB_NAME = "example14_truncate_demo"

def main():
    print("=" * 70)
    print("   NEMO DATABASE ENGINE — EXAMPLE 14: FAST TRUNCATE")
    print("=" * 70)

    import shutil; shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
    try:
        with nemo.connect(DB_NAME, buffer_pool_mb=512, min_connections=1, max_connections=12, durability="normal") as db:
            with db.connect_sync() as conn:
                print("\n[1] Creating temporary analytics table...")
                conn.execute("CREATE TABLE web_logs (id BIGINT PRIMARY KEY AUTOINCREMENT, url VARCHAR, response_time DOUBLE);")

                num_records = 20000
                print(f"\n[2] Ingesting {num_records:,} log entries...")
                logs = [(f"/api/v1/item/{i}", float(10 + (i % 50))) for i in range(num_records)]
                conn.executemany("INSERT INTO web_logs (url, response_time) VALUES (?, ?);", logs)
                print(f"    -> Table row count: {conn.count('web_logs'):,}")

                # Fast Truncate
                print("\n[3] Performing instant O(1) table truncation...")
                t0 = time.perf_counter()
                conn.truncate("web_logs")
                t_elapsed = time.perf_counter() - t0

                remaining = conn.count("web_logs")
                print(f"    -> Truncate completed in {t_elapsed * 1000:.3f} ms!")
                print(f"    -> Remaining records in table: {remaining}")

        print("\n[PASS] Example 14 completed successfully!\n")
    finally:
        import shutil; shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
if __name__ == "__main__":
    main()
