# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Nemo Example 63: Analytical Pipeline — DISTINCT, Aliased JOIN, CTE & Columnar
=============================================================================
Demonstrates:
  1. Deduplicated SELECT DISTINCT queries (cold and plan-cached paths).
  2. Table-aliased INNER JOIN, LEFT JOIN, AS aliases, and reversed ON clauses.
  3. Common Table Expressions (WITH cte AS (...)) with COUNT(*) and filters.
  4. Built-in ARRAY_SUM() scalar evaluation.
  5. Direct sparse PK lookup and BETWEEN range scans plus extract_columnar().
"""

import os
import shutil
import sys

PACKAGE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "python", "src"))
if PACKAGE_DIR not in sys.path:
    sys.path.insert(0, PACKAGE_DIR)

import nemo

DB_NAME = "example_63_analytical_pipeline"


def main():
    print("=" * 80)
    print("Nemo Example 63: Analytical Pipeline (DISTINCT, JOIN, CTE, Columnar)")
    print("=" * 80)

    shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)

    db = nemo.connect(DB_NAME, buffer_pool_mb=512, durability="normal", min_connections=1, max_connections=12)
    with db.connect_sync() as conn:
        conn.execute("CREATE TABLE users (id INT PRIMARY KEY, name TEXT, tier TEXT);")
        conn.execute("CREATE TABLE orders (id INT PRIMARY KEY, user_id INT, amount DOUBLE, region INT);")

        conn.executemany(
            "INSERT INTO users VALUES (?, ?, ?);",
            [(i, f"user_{i}", "pro" if i % 2 == 0 else "free") for i in range(1, 51)],
        )
        conn.executemany(
            "INSERT INTO orders VALUES (?, ?, ?, ?);",
            [(i, (i % 50) + 1, (i % 100) * 2.5, i % 5) for i in range(1, 501)],
        )

        # 1. SELECT DISTINCT
        regions = conn.execute("SELECT DISTINCT region FROM orders;").fetchall()
        print(f"\n[1] Distinct regions: {len(regions)} -> {sorted(r[0] for r in regions)}")
        assert len(regions) == 5

        # 2. Aliased INNER JOIN & LEFT JOIN (including reversed ON clause)
        inner_rows = conn.execute(
            "SELECT o.id, u.name, o.amount FROM orders o INNER JOIN users u ON o.user_id = u.id;"
        ).fetchall()
        left_rows = conn.execute(
            "SELECT o.id AS oid, u.tier AS tier FROM orders AS o LEFT JOIN users AS u ON u.id = o.user_id;"
        ).fetchall()
        print(f"[2] Aliased INNER JOIN rows: {len(inner_rows):,} | LEFT JOIN rows: {len(left_rows):,}")
        assert len(inner_rows) == 500 and len(left_rows) == 500

        # 3. CTE aggregation & filtered CTE
        cte_all = conn.execute(
            "WITH big_orders AS (SELECT id, region FROM orders WHERE amount >= 50.0) "
            "SELECT COUNT(*) FROM big_orders;"
        ).fetchone()[0]
        cte_r0 = conn.execute(
            "WITH r0_orders AS (SELECT id, region FROM orders WHERE region = 0) "
            "SELECT COUNT(*) FROM r0_orders WHERE id <= 250;"
        ).fetchone()[0]
        print(f"[3] CTE count (amount >= 50): {cte_all} | CTE filtered (region=0, id<=250): {cte_r0}")
        assert cte_all > 0 and cte_r0 == 50

        # 4. Built-in ARRAY_SUM()
        arr_total = conn.execute("SELECT ARRAY_SUM('[10, 20, 30, 40]');").fetchone()[0]
        print(f"[4] ARRAY_SUM('[10, 20, 30, 40]') = {arr_total}")
        assert abs(arr_total - 100.0) < 1e-9

        # 5. Primary key lookup + BETWEEN range + columnar extraction
        pk_row = conn.execute("SELECT * FROM orders WHERE id = 250;").fetchone()
        btw_rows = conn.execute("SELECT * FROM orders WHERE id BETWEEN 100 AND 119;").fetchall()
        col_data = conn.extract_columnar("orders", columns=["id", "amount"], limit=5)
        print(f"[5] PK lookup id=250: {pk_row}")
        print(f"    BETWEEN 100..119 count: {len(btw_rows)}")
        print(f"    Columnar slice (5): {col_data}")
        assert pk_row is not None and pk_row[0] == 250
        assert len(btw_rows) == 20
        assert len(col_data["id"]) == 5

    db.close()
    shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
    print("\nExample 63 completed successfully!")


if __name__ == "__main__":
    main()
