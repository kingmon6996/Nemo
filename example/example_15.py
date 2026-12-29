# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Example 15: Numeric Datatypes Deep-Dive
Demonstrates storage and precision boundaries of TINYINT, SMALLINT,
INTEGER, BIGINT, REAL (float32), and DOUBLE (float64).
"""

import nemo

DB_NAME = "example15_numeric_demo"

def main():
    print("=" * 70)
    print("   NEMO DATABASE ENGINE — EXAMPLE 15: NUMERIC DATATYPES")
    print("=" * 70)

    import shutil; shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
    try:
        with nemo.connect(DB_NAME, buffer_pool_mb=512, min_connections=1, max_connections=12, durability="normal") as db:
            with db.connect_sync() as conn:
                print("\n[1] Creating numeric benchmark schema...")
                conn.execute("""
                    CREATE TABLE numeric_data (
                        id BIGINT PRIMARY KEY AUTOINCREMENT,
                        c_tinyint TINYINT,
                        c_smallint SMALLINT,
                        c_integer INTEGER,
                        c_bigint BIGINT,
                        c_real REAL,
                        c_double DOUBLE
                    );
                """)

                print("\n[2] Inserting boundary and extreme numeric values...")
                conn.execute(
                    "INSERT INTO numeric_data "
                    "(c_tinyint) VALUES (?);",
                    [127],
                )
                conn.execute(
                    "INSERT INTO numeric_data "
                    "(c_smallint) VALUES (?);",
                    ["32767"],
                )
                conn.execute(
                    "INSERT INTO numeric_data "
                    "(c_integer) VALUES (?);",
                    [2147483647],
                )
                conn.execute(
                    "INSERT INTO numeric_data "
                    "(c_bigint) VALUES (?);",
                    [9223372036854775807],
                )
                conn.execute(
                    "INSERT INTO numeric_data "
                    "(c_real) VALUES (?);",
                    [3.141592],
                )
                conn.execute(
                    "INSERT INTO numeric_data "
                    "(c_double) VALUES (?);",
                    [2.718281828459045],
                )

                print("\n[3] Reading and verifying numeric integrity:")
                rows = conn.execute(
                    "SELECT c_tinyint, c_smallint, c_integer, "
                    "c_bigint, c_real, c_double FROM numeric_data;"
                ).fetchall()
                print(f"    - TINYINT  (8-bit signed)   : {rows[0][0]}")
                print(f"    - SMALLINT (16-bit signed)  : {rows[1][1]}")
                print(f"    - INTEGER  (32-bit signed)  : {rows[2][2]}")
                print(f"    - BIGINT   (64-bit signed)  : {rows[3][3]}")
                print(f"    - REAL     (32-bit float)   : {rows[4][4]}")
                print(f"    - DOUBLE   (64-bit float)   : {rows[5][5]}")

        print("\n[PASS] Example 15 completed successfully!\n")
    finally:
        import shutil; shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
if __name__ == "__main__":
    main()
