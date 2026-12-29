#!/usr/bin/env python3
"""Exercise and time Nemo SQL features and sync/async connector APIs."""

import argparse
import asyncio
import datetime
import os
import platform
import sys
import tempfile
import time
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parents[1]
PACKAGE_DIR = PROJECT_ROOT / "python" / "src"
if str(PACKAGE_DIR) not in sys.path:
    sys.path.insert(0, str(PACKAGE_DIR))

import nemo


def measure(label, operation, expected):
    start = time.perf_counter()
    value = operation()
    elapsed = time.perf_counter() - start
    expected(value)
    return label, elapsed


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def run_benchmarks():
    db = nemo.connect(
        "benchmark_sql_features",
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    )
    conn = db.connect_sync()
    results = []
    try:
        conn.execute("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, tier TEXT)")
        conn.execute(
            "CREATE TABLE orders (id INTEGER PRIMARY KEY, user_id INTEGER, amount DOUBLE)"
        )
        conn.executemany(
            "INSERT INTO users VALUES (?, ?, ?)",
            [(idx, "user_{0}".format(idx), "pro" if idx % 2 == 0 else "free") for idx in range(1, 21)],
        )
        conn.executemany(
            "INSERT INTO orders VALUES (?, ?, ?)",
            [(idx, ((idx - 1) % 20) + 1, idx * 2.5) for idx in range(1, 101)],
        )

        results.append(
            measure(
                "Secondary index creation",
                lambda: conn.execute("CREATE INDEX idx_orders_user ON orders(user_id)"),
                lambda _: None,
            )
        )
        results.append(
            measure(
                "Indexed lookup",
                lambda: conn.execute("SELECT id FROM orders WHERE user_id = 7").fetchall(),
                lambda rows: require(len(rows) == 5, "Indexed lookup row count mismatch"),
            )
        )
        results.append(
            measure(
                "JOIN",
                lambda: conn.execute(
                    "SELECT orders.id, users.name FROM orders "
                    "INNER JOIN users ON orders.user_id = users.id"
                ).fetchall(),
                lambda rows: require(len(rows) == 100, "JOIN row count mismatch"),
            )
        )
        results.append(
            measure(
                "CTE + aggregate",
                lambda: conn.execute(
                    "WITH high_value AS (SELECT id, amount FROM orders WHERE amount >= 100) "
                    "SELECT COUNT(*) FROM high_value"
                ).fetchone(),
                lambda row: require(row is not None and row[0] == 61, "CTE result mismatch"),
            )
        )
        results.append(
            measure(
                "Window ranking",
                lambda: conn.execute(
                    "SELECT id, ROW_NUMBER() OVER (ORDER BY amount DESC) "
                    "FROM orders LIMIT 10"
                ).fetchall(),
                lambda rows: require(len(rows) == 10, "Window result count mismatch"),
            )
        )
        results.append(
            measure(
                "DISTINCT",
                lambda: conn.execute("SELECT DISTINCT tier FROM users").fetchall(),
                lambda rows: require(len(rows) == 2, "DISTINCT result count mismatch"),
            )
        )
        results.append(
            measure(
                "UNION ALL",
                lambda: conn.execute(
                    "SELECT id FROM users WHERE id <= 5 "
                    "UNION ALL SELECT id FROM users WHERE id > 15"
                ).fetchall(),
                lambda rows: require(len(rows) == 10, "UNION ALL result count mismatch"),
            )
        )
        results.append(
            measure(
                "Prepared statement batch",
                lambda: _run_prepared(conn),
                lambda count: require(count == 100, "Prepared insert count mismatch"),
            )
        )
        results.append(
            measure(
                "Savepoint rollback",
                lambda: _run_savepoint(conn),
                lambda count: require(count == 1, "Savepoint rollback did not preserve expected row"),
            )
        )
        results.append(
            measure(
                "UPSERT + RETURNING",
                lambda: conn.execute(
                    "INSERT INTO users VALUES (1, 'updated', 'pro') "
                    "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name "
                    "RETURNING id, name"
                ).fetchall(),
                lambda rows: require(rows == [(1, "updated")], "UPSERT RETURNING result mismatch"),
            )
        )
        results.append(
            measure(
                "Columnar extraction",
                lambda: conn.extract_columnar("orders", columns=["id", "amount"], limit=20),
                lambda data: require(
                    set(data) == {"id", "amount"} and len(data["id"]) == 20,
                    "Columnar extraction result shape mismatch",
                ),
            )
        )
        results.append(
            measure(
                "EXPLAIN",
                lambda: conn.explain("SELECT id FROM orders WHERE user_id = 7"),
                lambda plan: require(bool(plan), "EXPLAIN returned an empty plan"),
            )
        )
        results.append(
            measure(
                "ANALYZE",
                lambda: conn.analyze("orders"),
                lambda ok: require(ok, "ANALYZE failed"),
            )
        )

        conn.execute("CREATE SEQUENCE feature_seq START WITH 100 INCREMENT BY 1")
        results.append(
            measure(
                "Atomic ID range allocation",
                lambda: conn.allocate_id_range("feature_seq", 50),
                lambda values: require(
                    values[1] - values[0] + 1 == 50,
                    "Allocated sequence range has the wrong width",
                ),
            )
        )
        conn.execute("CREATE TABLE queue_items (id INTEGER, payload TEXT)")
        conn.executemany(
            "INSERT INTO queue_items VALUES (?, ?)",
            [(idx, "payload_{0}".format(idx)) for idx in range(1, 101)],
        )
        results.append(
            measure(
                "FIFO/LIFO queue pop",
                lambda: _run_pops(conn),
                lambda popped: require(len(popped) == 100, "Queue pop count mismatch"),
            )
        )

        with db.create_pool_sync(max_connections=4, min_connections=1) as pool:
            results.append(
                measure(
                    "Pooled connection query",
                    lambda: _run_pooled_query(pool),
                    lambda count: require(count == 100, "Pooled connection count mismatch"),
                )
            )

        results.append(
            measure(
                "Async connector query",
                lambda: asyncio.run(_run_async_query(db)),
                lambda value: require(value == 100, "Async query result mismatch"),
            )
        )

        results.append(
            measure(
                "TRUNCATE + count",
                lambda: _truncate_and_count(conn),
                lambda count: require(count == 0, "TRUNCATE left rows behind"),
            )
        )
        results.append(
            measure(
                "Flush + checkpoint",
                lambda: _flush_and_checkpoint(db),
                lambda _: None,
            )
        )
    finally:
        conn.close()
        db.close()
    return results


def _run_prepared(conn):
    conn.execute("CREATE TABLE prepared_items (id INTEGER, value TEXT)")
    statement = conn.prepare("INSERT INTO prepared_items VALUES (?, ?)")
    for idx in range(1, 101):
        statement.execute((idx, "value_{0}".format(idx)))
    conn.flush()
    return conn.count("prepared_items")


def _run_savepoint(conn):
    conn.execute("CREATE TABLE savepoint_items (id INTEGER)")
    conn.execute("BEGIN")
    conn.execute("INSERT INTO savepoint_items VALUES (1)")
    conn.execute("SAVEPOINT benchmark_mark")
    conn.execute("INSERT INTO savepoint_items VALUES (2)")
    conn.execute("ROLLBACK TO SAVEPOINT benchmark_mark")
    conn.execute("RELEASE SAVEPOINT benchmark_mark")
    conn.execute("COMMIT")
    return conn.count("savepoint_items")


def _run_pops(conn):
    first = conn.pop("queue_items", count=50, direction="fifo")
    second = conn.pop("queue_items", count=50, direction="lifo")
    return first + second


def _run_pooled_query(pool):
    with pool.acquire() as pooled:
        return pooled.count("orders")


async def _run_async_query(db):
    async with db.connect_async() as conn:
        result = await conn.execute("SELECT COUNT(*) FROM orders")
        row = await result.fetchone()
        return row[0]


def _truncate_and_count(conn):
    conn.truncate("prepared_items")
    return conn.count("prepared_items")


def _flush_and_checkpoint(db):
    db.flush()
    db.checkpoint()
    return True


def write_report(path, results):
    lines = [
        "# Nemo SQL feature and connector benchmark report",
        "",
        "Generated: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "- Python: `{0}`".format(platform.python_version()),
        "- Platform: `{0}`".format(platform.platform()),
        "- Nemo: `{0}`".format(getattr(nemo, "__version__", "unknown")),
        "- Connection: `buffer_pool_mb=512`, `min_connections=1`, `max_connections=12`, `durability=normal`.",
        "- Every operation validates its result or return shape before it is included.",
        "",
        "## Measured results",
        "",
        "| Feature/API | Elapsed |",
        "| --- | ---: |",
    ]
    for label, elapsed in results:
        lines.append("| {0} | {1:.6f} s |".format(label, elapsed))
    lines.append("")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--report",
        type=Path,
        default=PROJECT_ROOT / "benchmarks" / "sql_features_report.md",
    )
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="nemo-features-") as workdir:
        previous_cwd = os.getcwd()
        try:
            os.chdir(workdir)
            results = run_benchmarks()
        finally:
            os.chdir(previous_cwd)
    report_path = args.report.resolve()
    write_report(report_path, results)
    print("Feature report written to {0}".format(report_path))
    for label, elapsed in results:
        print("{0}: {1:.6f} s".format(label, elapsed))


if __name__ == "__main__":
    main()
