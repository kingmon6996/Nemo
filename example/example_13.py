# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

"""
Example 13: Schema Reflection & Column Metadata
Demonstrates inspecting result column names, data types, nullability,
and originating table metadata directly from the Result object.
"""

import nemo

DB_NAME = "example13_columns_demo"

def main():
    print("=" * 70)
    print("   NEMO DATABASE ENGINE — EXAMPLE 13: COLUMN METADATA")
    print("=" * 70)

    import shutil; shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
    try:
        with nemo.connect(DB_NAME, buffer_pool_mb=512, min_connections=1, max_connections=12, durability="normal") as db:
            with db.connect_sync() as conn:
                print("\n[1] Creating table with mixed column constraints...")
                conn.execute("""
                    CREATE TABLE products (
                        sku VARCHAR NOT NULL,
                        title VARCHAR NOT NULL,
                        price DOUBLE,
                        in_stock BOOLEAN DEFAULT true
                    );
                """)
                conn.execute("INSERT INTO products (sku, title, price, in_stock) VALUES ('SKU-100', 'Laptop Pro', 1299.99, true);")
                print("    -> Schema created and sample record inserted.")

                print("\n[2] Inspecting Result column metadata:")
                result = conn.execute("SELECT sku, title, price, in_stock FROM products;")
                cols = result.columns

                print(f"    Total Columns Returned: {len(cols)}")
                for i, col in enumerate(cols):
                    print(f"    - Column #{i}: name='{col.name:<10}' | table='{col.table}' | nullable={col.nullable} | type_id={col.type}")

        print("\n[PASS] Example 13 completed successfully!\n")
    finally:
        import shutil; shutil.rmtree(f".nemo/{DB_NAME}", ignore_errors=True)
if __name__ == "__main__":
    main()
