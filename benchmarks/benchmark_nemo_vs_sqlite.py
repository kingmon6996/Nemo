#!/usr/bin/env python3
"""Compare representative SQL workloads in Nemo and SQLite."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import datetime
import math
import os
import sqlite3
import statistics
import sys
import tempfile
import time
from pathlib import Path
from typing import Callable, List, Tuple

PROJECT_ROOT = Path(__file__).resolve().parents[1]
PACKAGE_DIR = PROJECT_ROOT / "python" / "src"
if str(PACKAGE_DIR) not in sys.path:
    sys.path.insert(0, str(PACKAGE_DIR))

import nemo


def measure(operation: Callable[[], object], repeats: int) -> Tuple[float, object]:
    durations = []
    result = None
    for _ in range(repeats):
        start = time.perf_counter()
        result = operation()
        durations.append(time.perf_counter() - start)
    return statistics.median(durations), result


def create_rows(count: int) -> List[Tuple[object, ...]]:
    return [
        (
            row_id,
            "region_{0}".format(row_id % 8),
            ((row_id * 17) % 100000) / 100.0,
            row_id % 1000,
            None if row_id % 10 == 0 else "payload_{0}".format(row_id),
        )
        for row_id in range(1, count + 1)
    ]


def rate(count: int, seconds: float) -> float:
    return count / seconds if seconds else 0.0


def rows_equal(left, right) -> bool:
    if len(left) != len(right):
        return False
    for left_row, right_row in zip(left, right):
        if len(left_row) != len(right_row):
            return False
        for left_value, right_value in zip(left_row, right_row):
            if isinstance(left_value, (int, float)) and isinstance(right_value, (int, float)):
                if abs(float(left_value) - float(right_value)) > 1e-8:
                    return False
            elif left_value != right_value:
                return False
    return True


def compare_query(
    nemo_conn,
    sqlite_conn,
    results,
    area,
    label,
    sql,
    count,
    unit,
    repeats,
    sort_rows=False,
    expected_rows=None,
):
    nemo_samples = []
    sqlite_samples = []

    def run_nemo():
        rows = nemo_conn.execute(sql).fetchall()
        nemo_samples.append(rows)
        return rows

    def run_sqlite():
        rows = sqlite_conn.execute(sql).fetchall()
        sqlite_samples.append(rows)
        return rows

    nemo_seconds, nemo_rows = measure(
        run_nemo, repeats
    )
    sqlite_seconds, sqlite_rows = measure(
        run_sqlite, repeats
    )
    if sort_rows:
        nemo_rows = sorted(nemo_rows)
        sqlite_rows = sorted(sqlite_rows)
        nemo_samples = [sorted(sample) for sample in nemo_samples]
        sqlite_samples = [sorted(sample) for sample in sqlite_samples]
    if any(not rows_equal(sample, nemo_samples[0]) for sample in nemo_samples[1:]):
        raise AssertionError("{0} results varied between Nemo repetitions".format(label))
    if any(not rows_equal(sample, sqlite_samples[0]) for sample in sqlite_samples[1:]):
        raise AssertionError("{0} results varied between SQLite repetitions".format(label))
    if not rows_equal(nemo_rows, sqlite_rows):
        raise AssertionError(
            "{0} results differ (Nemo: {1} rows, SQLite: {2} rows; "
            "Nemo sample: {3}; SQLite sample: {4})".format(
                label,
                len(nemo_rows),
                len(sqlite_rows),
                nemo_rows[:10],
                sqlite_rows[:10],
            )
        )
    if expected_rows is not None:
        expected = sorted(expected_rows) if sort_rows else expected_rows
        if not rows_equal(nemo_rows, expected):
            raise AssertionError("{0} did not return its expected rows".format(label))
    results.append(
        ("{0} / {1}".format(area, label), count, nemo_seconds, sqlite_seconds, unit)
    )
    return nemo_rows


def timed_dataset(
    conn,
    rows: List[Tuple[object, ...]],
    batch_size: int,
    table_name: str,
):
    conn.execute(
        "CREATE TABLE {0} (".format(table_name) +
        "id INTEGER PRIMARY KEY, region TEXT NOT NULL, amount DOUBLE, "
        "score INTEGER, payload TEXT)"
    )
    start = time.perf_counter()
    conn.execute("BEGIN;")
    for offset in range(0, len(rows), batch_size):
        conn.executemany(
            "INSERT INTO {0} VALUES (?, ?, ?, ?, ?)".format(table_name),
            rows[offset:offset + batch_size],
        )
    conn.execute("COMMIT;")
    return time.perf_counter() - start


def verify_dataset(conn, table_name: str, expected_rows) -> None:
    actual_rows = conn.execute(
        "SELECT id, region, amount, score, payload "
        "FROM {0} ORDER BY id".format(table_name)
    ).fetchall()
    if not rows_equal(actual_rows, expected_rows):
        raise AssertionError(
            "Bulk insert results for {0} differ from expected rows".format(
                table_name
            )
        )


def timed_single_row_inserts(nemo_conn, sqlite_conn, rows):
    create_sql = (
        "CREATE TABLE one_by_one_data ("
        "id INTEGER PRIMARY KEY, region TEXT NOT NULL, amount DOUBLE, "
        "score INTEGER, payload TEXT)"
    )
    insert_sql = "INSERT INTO one_by_one_data VALUES (?, ?, ?, ?, ?)"
    nemo_conn.execute(create_sql)
    sqlite_conn.execute(create_sql)
    prepared = nemo_conn.prepare(insert_sql)
    cursor = sqlite_conn.cursor()

    start = time.perf_counter()
    nemo_conn.execute("BEGIN")
    for row in rows:
        prepared.execute(row)
    nemo_conn.execute("COMMIT")
    nemo_conn.flush()
    nemo_seconds = time.perf_counter() - start

    start = time.perf_counter()
    sqlite_conn.execute("BEGIN")
    for row in rows:
        cursor.execute(insert_sql, row)
    sqlite_conn.commit()
    sqlite_seconds = time.perf_counter() - start

    select_sql = (
        "SELECT id, region, amount, score, payload "
        "FROM one_by_one_data ORDER BY id"
    )
    nemo_rows = nemo_conn.execute(select_sql).fetchall()
    sqlite_rows = sqlite_conn.execute(select_sql).fetchall()
    if (
        not rows_equal(nemo_rows, sqlite_rows)
        or not rows_equal(nemo_rows, rows)
    ):
        raise AssertionError("One-by-one insert results differ or do not match input rows")
    return nemo_seconds, sqlite_seconds


def timed_concurrent_inserts(nemo_db, sqlite_path, nemo_conn, sqlite_conn, rows):
    create_sql = (
        "CREATE TABLE concurrent_data ("
        "id INTEGER PRIMARY KEY, region TEXT NOT NULL, amount DOUBLE, "
        "score INTEGER, payload TEXT)"
    )
    insert_sql = "INSERT INTO concurrent_data VALUES (?, ?, ?, ?, ?)"
    nemo_conn.execute(create_sql)
    sqlite_conn.execute(create_sql)
    sqlite_conn.commit()

    worker_count = min(4, len(rows))
    chunk_size = (len(rows) + worker_count - 1) // worker_count
    chunks = [
        rows[offset:offset + chunk_size]
        for offset in range(0, len(rows), chunk_size)
    ]

    def nemo_writer(pool, chunk):
        with pool.acquire() as conn:
            statement = conn.prepare(insert_sql)
            conn.execute("BEGIN")
            for row in chunk:
                statement.execute(row)
            conn.execute("COMMIT")
            conn.flush()

    def sqlite_writer(chunk):
        conn = sqlite3.connect(sqlite_path, timeout=30)
        try:
            conn.execute("PRAGMA synchronous=NORMAL")
            conn.execute("BEGIN")
            cursor = conn.cursor()
            for row in chunk:
                cursor.execute(insert_sql, row)
            conn.commit()
        finally:
            conn.close()

    with nemo_db.create_pool_sync(
        max_connections=worker_count, min_connections=1
    ) as pool:
        start = time.perf_counter()
        with ThreadPoolExecutor(max_workers=worker_count) as executor:
            futures = [
                executor.submit(nemo_writer, pool, chunk)
                for chunk in chunks
            ]
            for future in futures:
                future.result()
        nemo_seconds = time.perf_counter() - start

    start = time.perf_counter()
    with ThreadPoolExecutor(max_workers=worker_count) as executor:
        futures = [
            executor.submit(sqlite_writer, chunk)
            for chunk in chunks
        ]
        for future in futures:
            future.result()
    sqlite_seconds = time.perf_counter() - start

    select_sql = (
        "SELECT id, region, amount, score, payload "
        "FROM concurrent_data"
    )
    nemo_rows = sorted(nemo_conn.execute(select_sql).fetchall())
    sqlite_rows = sorted(sqlite_conn.execute(select_sql).fetchall())
    expected_rows = sorted(rows)
    if not rows_equal(nemo_rows, expected_rows):
        mismatch_index = next(
            (
                index
                for index, (actual, expected) in enumerate(
                    zip(nemo_rows, expected_rows)
                )
                if not rows_equal([actual], [expected])
            ),
            None,
        )
        mismatch = (
            (nemo_rows[mismatch_index], expected_rows[mismatch_index])
            if mismatch_index is not None
            else None
        )
        raise AssertionError(
            "Nemo concurrent inserts returned {0} rows; expected {1}. "
            "First differing row (actual, expected): {2}".format(
                len(nemo_rows), len(rows), mismatch
            )
        )
    if not rows_equal(sqlite_rows, expected_rows):
        raise AssertionError(
            "SQLite concurrent inserts returned {0} rows; expected {1}. "
            "Sample: {2}".format(len(sqlite_rows), len(rows), sqlite_rows[:10])
        )
    if not rows_equal(nemo_rows, sqlite_rows):
        raise AssertionError(
            "Nemo and SQLite concurrent insert results differ. "
            "Nemo sample: {0}; SQLite sample: {1}".format(
                nemo_rows[:10], sqlite_rows[:10]
            )
        )
    return nemo_seconds, sqlite_seconds, worker_count


def run_comparison(row_count: int, batch_size: int, lookups: int, repeats: int):
    rows = create_rows(row_count)
    lookup_ids = [((idx * 97) % row_count) + 1 for idx in range(lookups)]
    nemo_db = nemo.connect(
        "benchmark_nemo",
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    )
    nemo_conn = nemo_db.connect_sync()
    sqlite_conn = sqlite3.connect("benchmark_sqlite.db")
    sqlite_conn.execute("PRAGMA journal_mode=WAL;")
    sqlite_conn.execute("PRAGMA synchronous=NORMAL;")
    results = []
    try:
        nemo_insert_samples = []
        sqlite_insert_samples = []
        for trial in range(repeats):
            table_name = (
                "bench_data"
                if trial == 0
                else "bulk_write_trial_{0}".format(trial)
            )
            if trial % 2 == 0:
                nemo_elapsed = timed_dataset(
                    nemo_conn, rows, batch_size, table_name
                )
                sqlite_elapsed = timed_dataset(
                    sqlite_conn, rows, batch_size, table_name
                )
            else:
                sqlite_elapsed = timed_dataset(
                    sqlite_conn, rows, batch_size, table_name
                )
                nemo_elapsed = timed_dataset(
                    nemo_conn, rows, batch_size, table_name
                )
            verify_dataset(nemo_conn, table_name, rows)
            verify_dataset(sqlite_conn, table_name, rows)
            nemo_insert_samples.append(nemo_elapsed)
            sqlite_insert_samples.append(sqlite_elapsed)
        nemo_insert = statistics.median(nemo_insert_samples)
        sqlite_insert = statistics.median(sqlite_insert_samples)
        results.append(
            (
                "Writes / Bulk transactional batch insert (batched executemany)",
                row_count,
                nemo_insert,
                sqlite_insert,
                "rows/s",
            )
        )

        nemo_single_insert, sqlite_single_insert = timed_single_row_inserts(
            nemo_conn, sqlite_conn, rows
        )
        results.append(
            ("Writes / One-by-one prepared inserts (one transaction)", row_count,
             nemo_single_insert, sqlite_single_insert, "rows/s")
        )

        nemo_concurrent, sqlite_concurrent, worker_count = timed_concurrent_inserts(
            nemo_db,
            os.path.abspath("benchmark_sqlite.db"),
            nemo_conn,
            sqlite_conn,
            rows,
        )
        results.append(
            (
                "Concurrency / Parallel prepared inserts ({0} writers)".format(
                    worker_count
                ),
                row_count,
                nemo_concurrent,
                sqlite_concurrent,
                "rows/s",
            )
        )

        compare_query(
            nemo_conn, sqlite_conn, results, "Reads", "Projected-column scan",
            "SELECT id, amount FROM bench_data ORDER BY id", row_count,
            "rows/s", repeats,
            expected_rows=[(row[0], row[2]) for row in rows],
        )

        nemo_scan_t, nemo_scan = measure(
            lambda: nemo_conn.execute(
                "SELECT id, region, amount, score, payload "
                "FROM bench_data ORDER BY id"
            ).fetchall(),
            repeats,
        )
        sqlite_scan_t, sqlite_scan = measure(
            lambda: sqlite_conn.execute(
                "SELECT id, region, amount, score, payload "
                "FROM bench_data ORDER BY id"
            ).fetchall(),
            repeats,
        )
        if nemo_scan != sqlite_scan or len(nemo_scan) != row_count:
            raise AssertionError("Nemo and SQLite full-scan results differ")
        results.append(("Reads / Full-row ordered scan", row_count, nemo_scan_t, sqlite_scan_t, "rows/s"))

        def nemo_columnar():
            return nemo_conn.extract_columnar(
                "bench_data", columns=["id", "amount"]
            )

        def sqlite_columnar():
            selected = sqlite_conn.execute(
                "SELECT id, amount FROM bench_data ORDER BY id"
            ).fetchall()
            return {
                "id": [row[0] for row in selected],
                "amount": [row[1] for row in selected],
            }

        nemo_columnar_t, nemo_columns = measure(nemo_columnar, repeats)
        sqlite_columnar_t, sqlite_columns = measure(sqlite_columnar, repeats)
        expected_columns = {
            "id": [row[0] for row in rows],
            "amount": [row[2] for row in rows],
        }
        if (
            set(nemo_columns) != set(expected_columns)
            or len(nemo_columns["id"]) != row_count
            or len(nemo_columns["amount"]) != row_count
            or len(sqlite_columns["id"]) != row_count
            or len(sqlite_columns["amount"]) != row_count
            or not rows_equal(
                list(zip(nemo_columns["id"], nemo_columns["amount"])),
                list(zip(expected_columns["id"], expected_columns["amount"])),
            )
            or not rows_equal(
                list(zip(sqlite_columns["id"], sqlite_columns["amount"])),
                list(zip(expected_columns["id"], expected_columns["amount"])),
            )
        ):
            raise AssertionError("Columnar extraction results differ from expected rows")
        results.append(
            (
                "Analytics / Columnar extraction vs SQLite row transposition",
                row_count,
                nemo_columnar_t,
                sqlite_columnar_t,
                "rows/s",
            )
        )

        def nemo_points():
            return [
                nemo_conn.execute(
                    "SELECT id, region, amount, score, payload "
                    "FROM bench_data WHERE id = {0}".format(row_id)
                ).fetchone()
                for row_id in lookup_ids
            ]

        def sqlite_points():
            return [
                sqlite_conn.execute(
                    "SELECT id, region, amount, score, payload "
                    "FROM bench_data WHERE id = {0}".format(row_id)
                ).fetchone()
                for row_id in lookup_ids
            ]

        nemo_point_t, nemo_point = measure(nemo_points, repeats)
        sqlite_point_t, sqlite_point = measure(sqlite_points, repeats)
        if nemo_point != sqlite_point:
            raise AssertionError("Nemo and SQLite point-lookup results differ")
        results.append(("Indexes / Primary-key point lookups", lookups, nemo_point_t, sqlite_point_t, "queries/s"))

        range_start = max(1, row_count // 3)
        range_end = min(row_count, range_start + 199)
        range_expected = [
            (row[0], row[3]) for row in rows[range_start - 1:range_end]
        ]
        compare_query(
            nemo_conn, sqlite_conn, results, "Reads", "Primary-key range scan",
            "SELECT id, score FROM bench_data WHERE id BETWEEN {0} AND {1}".format(
                range_start, range_end
            ),
            len(range_expected), "rows/s", repeats, sort_rows=True,
            expected_rows=range_expected,
        )

        expected_filter = [
            (row[0], row[3]) for row in rows if row[1] == "region_3"
        ][:100]
        compare_query(
            nemo_conn, sqlite_conn, results, "Reads", "Selective predicate + limit",
            "SELECT id, score FROM bench_data "
            "WHERE region = 'region_3' ORDER BY id LIMIT 100",
            1, "queries/s", repeats, expected_rows=expected_filter,
        )

        null_rows = [
            (row[0],) for row in rows if row[4] is None
        ]
        compare_query(
            nemo_conn, sqlite_conn, results, "Reads", "NULL predicate",
            "SELECT id FROM bench_data WHERE payload IS NULL",
            1, "queries/s", repeats, sort_rows=True, expected_rows=null_rows,
        )

        page_size = min(50, row_count)
        page_offset = min(100, row_count - page_size)
        page_sql = (
            "SELECT id FROM bench_data ORDER BY id LIMIT {0} OFFSET {1}"
        ).format(page_size, page_offset)
        compare_query(
            nemo_conn, sqlite_conn, results, "Reads", "Ordered pagination",
            page_sql, 1, "queries/s", repeats,
            expected_rows=[
                (idx,) for idx in range(page_offset + 1, page_offset + page_size + 1)
            ],
        )

        for conn in (nemo_conn, sqlite_conn):
            conn.execute(
                "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, tier TEXT)"
            )
            conn.executemany(
                "INSERT INTO users VALUES (?, ?, ?)",
                [
                    (
                        idx,
                        "user_{0}".format(idx),
                        "pro" if idx % 2 == 0 else "free",
                    )
                    for idx in range(1, 21)
                ],
            )
            conn.execute(
                "CREATE TABLE orders (id INTEGER PRIMARY KEY, user_id INTEGER, amount DOUBLE)"
            )
            conn.executemany(
                "INSERT INTO orders VALUES (?, ?, ?)",
                [
                    (idx, ((idx - 1) % 20) + 1, idx * 2.5)
                    for idx in range(1, row_count + 1)
                ],
            )
            conn.execute(
                "CREATE TABLE left_orders (id INTEGER PRIMARY KEY, user_id INTEGER, amount DOUBLE)"
            )
            conn.executemany(
                "INSERT INTO left_orders VALUES (?, ?, ?)",
                [(1, 21, 2.5)]
                + [
                    (idx, ((idx - 2) % 20) + 1, idx * 2.5)
                    for idx in range(2, row_count + 1)
                ],
            )

        nemo_index_t, _ = measure(
            lambda: nemo_conn.execute(
                "CREATE INDEX idx_bench_region ON bench_data(region)"
            ),
            1,
        )
        sqlite_index_t, _ = measure(
            lambda: sqlite_conn.execute(
                "CREATE INDEX idx_bench_region ON bench_data(region)"
            ),
            1,
        )
        results.append(
            ("Indexes / Secondary-index build", 1, nemo_index_t, sqlite_index_t, "operations/s")
        )
        indexed_rows = [
            (row[0], row[3]) for row in rows if row[1] == "region_3"
        ]
        compare_query(
            nemo_conn, sqlite_conn, results, "Indexes", "Secondary-index equality lookup",
            "SELECT id, score FROM bench_data WHERE region = 'region_3'",
            len(indexed_rows), "rows/s", repeats, sort_rows=True,
            expected_rows=indexed_rows,
        )

        join_limit = min(1000, row_count)
        inner_expected = [
            (idx, "user_{0}".format(((idx - 1) % 20) + 1))
            for idx in range(1, join_limit + 1)
        ]
        compare_query(
            nemo_conn, sqlite_conn, results, "Relational", "INNER JOIN",
            "SELECT orders.id, users.name FROM orders "
            "INNER JOIN users ON orders.user_id = users.id "
            "ORDER BY orders.id LIMIT {0}".format(join_limit),
            len(inner_expected), "rows/s", repeats, sort_rows=True,
            expected_rows=inner_expected,
        )
        left_expected = [
            (1, None)
        ] + [
            (idx, "user_{0}".format(((idx - 2) % 20) + 1))
            for idx in range(2, join_limit + 1)
        ]
        compare_query(
            nemo_conn, sqlite_conn, results, "Relational", "LEFT JOIN with unmatched rows",
            "SELECT left_orders.id, users.name FROM left_orders "
            "LEFT JOIN users ON left_orders.user_id = users.id "
            "ORDER BY left_orders.id LIMIT {0}".format(join_limit),
            join_limit, "rows/s", repeats, sort_rows=True,
            expected_rows=left_expected,
        )

        aggregate_sql = (
            "SELECT COUNT(*), SUM(amount), AVG(amount), MIN(score), MAX(score) "
            "FROM bench_data"
        )
        nemo_aggregate_t, nemo_aggregate = measure(
            lambda: nemo_conn.execute(aggregate_sql).fetchone(), repeats
        )
        sqlite_aggregate_t, sqlite_aggregate = measure(
            lambda: sqlite_conn.execute(aggregate_sql).fetchone(), repeats
        )
        if (
            nemo_aggregate[0] != sqlite_aggregate[0]
            or abs(float(nemo_aggregate[1]) - float(sqlite_aggregate[1])) > 1e-6
            or abs(float(nemo_aggregate[2]) - float(sqlite_aggregate[2])) > 1e-6
            or nemo_aggregate[3:] != sqlite_aggregate[3:]
        ):
            raise AssertionError("Nemo and SQLite aggregate results differ")
        results.append(("Analytics / Scalar aggregates", 1, nemo_aggregate_t, sqlite_aggregate_t, "queries/s"))

        group_sql = (
            "SELECT region, COUNT(*), SUM(score) FROM bench_data "
            "GROUP BY region"
        )
        nemo_group_t, nemo_group = measure(
            lambda: nemo_conn.execute(group_sql).fetchall(), repeats
        )
        sqlite_group_t, sqlite_group = measure(
            lambda: sqlite_conn.execute(group_sql).fetchall(), repeats
        )
        if sorted(nemo_group) != sorted(sqlite_group):
            raise AssertionError("Nemo and SQLite GROUP BY results differ")
        results.append(("Analytics / GROUP BY + aggregates", 1, nemo_group_t, sqlite_group_t, "queries/s"))

        group_values = {}
        for row in rows:
            group_values.setdefault(row[1], []).append(row[3])
        expected_groups = [
            (region, len(values), sum(values))
            for region, values in group_values.items()
        ]
        if not rows_equal(sorted(nemo_group), sorted(expected_groups)):
            raise AssertionError("GROUP BY result does not match expected aggregates")

        compare_query(
            nemo_conn, sqlite_conn, results, "Analytics", "DISTINCT regions",
            "SELECT DISTINCT region FROM bench_data", 1, "queries/s", repeats,
            sort_rows=True,
            expected_rows=[("region_{0}".format(idx),) for idx in range(8)],
        )

        cte_threshold = min(500, row_count // 2)
        high_score_rows = [
            (row[0], row[3]) for row in rows if row[3] >= cte_threshold
        ]
        compare_query(
            nemo_conn, sqlite_conn, results, "Analytics", "CTE + filtered scan",
            "WITH high_score AS (SELECT id, score FROM bench_data WHERE score >= {0}) "
            "SELECT id, score FROM high_score".format(cte_threshold),
            len(high_score_rows), "rows/s", repeats, sort_rows=True,
            expected_rows=high_score_rows,
        )

        function_sql = (
            "SELECT id, json_extract('{\"user\":{\"id\":7}}', '$.user.id'), "
            "abs(-123.45), floor(amount), ceil(amount) "
            "FROM bench_data ORDER BY id"
        )
        expected_function_rows = [
            (
                row[0],
                7,
                123.45,
                math.floor(row[2]),
                math.ceil(row[2]),
            )
            for row in rows
        ]
        compare_query(
            nemo_conn,
            sqlite_conn,
            results,
            "Functions",
            "JSON extraction + math functions",
            function_sql,
            row_count,
            "rows/s",
            repeats,
            expected_rows=expected_function_rows,
        )

        for conn in (nemo_conn, sqlite_conn):
            conn.execute(
                "CREATE TABLE update_data ("
                "id INTEGER PRIMARY KEY, region TEXT NOT NULL, amount DOUBLE, "
                "score INTEGER, payload TEXT)"
            )
            conn.executemany(
                "INSERT INTO update_data VALUES (?, ?, ?, ?, ?)", rows
            )
            conn.execute(
                "CREATE TABLE delete_data ("
                "id INTEGER PRIMARY KEY, region TEXT NOT NULL, amount DOUBLE, "
                "score INTEGER, payload TEXT)"
            )
            conn.executemany(
                "INSERT INTO delete_data VALUES (?, ?, ?, ?, ?)", rows
            )

        update_expected = [
            (
                row[0], row[1], row[2],
                row[3] + (1 if row[1] == "region_3" else 0),
                row[4],
            )
            for row in rows
        ]
        update_count = sum(row[1] == "region_3" for row in rows)
        nemo_update_t, _ = measure(
            lambda: (nemo_conn.execute(
                "UPDATE update_data SET score = score + 1 "
                "WHERE region = 'region_3'"
            ), nemo_conn.flush()),
            1,
        )
        sqlite_update_t, _ = measure(
            lambda: (sqlite_conn.execute(
                "UPDATE update_data SET score = score + 1 "
                "WHERE region = 'region_3'"
            ), sqlite_conn.commit()),
            1,
        )
        update_sql = (
            "SELECT id, region, amount, score, payload FROM update_data ORDER BY id"
        )
        nemo_updated = nemo_conn.execute(update_sql).fetchall()
        sqlite_updated = sqlite_conn.execute(update_sql).fetchall()
        if (
            not rows_equal(nemo_updated, sqlite_updated)
            or not rows_equal(nemo_updated, update_expected)
        ):
            raise AssertionError("UPDATE results differ or do not match expected rows")
        results.append(
            ("Writes / UPDATE matching rows", update_count, nemo_update_t, sqlite_update_t, "rows/s")
        )

        delete_expected = [row for row in rows if row[1] != "region_3"]
        nemo_delete_t, _ = measure(
            lambda: (nemo_conn.execute(
                "DELETE FROM delete_data WHERE region = 'region_3'"
            ), nemo_conn.flush()),
            1,
        )
        sqlite_delete_t, _ = measure(
            lambda: (sqlite_conn.execute(
                "DELETE FROM delete_data WHERE region = 'region_3'"
            ), sqlite_conn.commit()),
            1,
        )
        delete_sql = (
            "SELECT id, region, amount, score, payload FROM delete_data ORDER BY id"
        )
        nemo_deleted = nemo_conn.execute(delete_sql).fetchall()
        sqlite_deleted = sqlite_conn.execute(delete_sql).fetchall()
        if (
            not rows_equal(nemo_deleted, sqlite_deleted)
            or not rows_equal(nemo_deleted, delete_expected)
        ):
            raise AssertionError("DELETE results differ or do not match expected rows")
        results.append(
            ("Writes / DELETE matching rows", update_count, nemo_delete_t, sqlite_delete_t, "rows/s")
        )
    finally:
        nemo_conn.close()
        nemo_db.close()
        sqlite_conn.close()
    return results


def write_report(path: Path, row_count: int, batch_size: int, lookups: int, repeats: int, results):
    area_order = {
        "Writes": 0,
        "Concurrency": 1,
        "Reads": 2,
        "Indexes": 3,
        "Relational": 4,
        "Analytics": 5,
        "Functions": 6,
    }
    results = sorted(
        results,
        key=lambda result: area_order.get(result[0].partition(" / ")[0], 5),
    )
    lines = [
        "# Nemo vs SQLite benchmark report",
        "",
        "Generated: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "## Workload size",
        "",
        "- Dataset: {0:,} rows; insert batch size: {1:,}; point lookups: {2:,}; query repeats: {3}".format(
            row_count, batch_size, lookups, repeats
        ),
        "- Join results use up to 1,000 ordered rows; range scans cap at 200 rows; the selective filter returns at most 100 and pagination at most 50. Full scans, aggregates, CTEs, and DML use the full dataset.",
        "- Bulk batch insert and read-query times are medians across the requested repetitions; engine order alternates and each bulk trial uses a fresh table. One-by-one inserts, concurrent inserts, index build, update, and delete are single-run measurements.",
        "- Concurrent inserts use up to four writers, each inserting a disjoint portion of the same dataset in one transaction. Nemo uses its synchronous connection pool; SQLite uses independent connections and transactions.",
        "- Columnar extraction compares Nemo's column-oriented API with SQLite row fetching plus Python column transposition; the report labels this result-shape difference explicitly.",
        "- Every SQL result is checked against SQLite and its expected rows before timings are written.",
        "",
        "## Measured results",
    ]
    current_area = None
    for label, count, nemo_seconds, sqlite_seconds, unit in results:
        area, separator, workload = label.partition(" / ")
        if not separator:
            area, workload = "Other", label
        if area != current_area:
            current_area = area
            lines.extend(
                [
                    "",
                    "### {0}".format(area),
                    "",
                    "| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |",
                    "| --- | ---: | ---: | ---: | ---: | --- |",
                ]
            )
        nemo_rate = rate(count, nemo_seconds)
        sqlite_rate = rate(count, sqlite_seconds)
        if nemo_rate >= sqlite_rate:
            speed = "Nemo {0:.2f}x".format(nemo_rate / sqlite_rate) if sqlite_rate else "N/A"
        else:
            speed = "SQLite {0:.2f}x".format(sqlite_rate / nemo_rate) if nemo_rate else "N/A"
        lines.append(
            "| {0} | {1:.6f} s | {2:,.0f} {6} | {3:.6f} s | {4:,.0f} {6} | {5} |".format(
                workload,
                nemo_seconds,
                nemo_rate,
                sqlite_seconds,
                sqlite_rate,
                speed,
                unit,
            )
        )
    lines.extend(
        [
            "",
            "Throughput uses each workload's unit: rows/s for scans and mutations, queries/s for query invocations, and operations/s for index creation. Query repetitions are not counted as extra work.",
            "These measurements describe this run and are not performance guarantees.",
            "",
        ]
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rows", type=int, default=10000)
    parser.add_argument("--batch-size", type=int, default=1000)
    parser.add_argument("--lookups", type=int, default=1000)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument(
        "--report",
        type=Path,
        default=PROJECT_ROOT / "benchmarks" / "benchmark_report.md",
    )
    args = parser.parse_args()
    if args.rows < 1 or args.batch_size < 1 or args.lookups < 1 or args.repeats < 1:
        parser.error("rows, batch-size, lookups, and repeats must all be positive")

    with tempfile.TemporaryDirectory(prefix="nemo-benchmark-") as workdir:
        previous_cwd = os.getcwd()
        try:
            os.chdir(workdir)
            results = run_comparison(args.rows, args.batch_size, args.lookups, args.repeats)
        finally:
            os.chdir(previous_cwd)
    write_report(args.report.resolve(), args.rows, args.batch_size, args.lookups, args.repeats, results)
    print("Benchmark report written to {0}".format(args.report.resolve()))
    for label, count, nemo_seconds, sqlite_seconds, unit in results:
        print(
            "{0}: Nemo {1:,.0f} {3}, SQLite {2:,.0f} {3}".format(
                label, rate(count, nemo_seconds), rate(count, sqlite_seconds), unit
            )
        )


if __name__ == "__main__":
    main()
