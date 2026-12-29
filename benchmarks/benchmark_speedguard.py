#!/usr/bin/env python3
"""Measure Nemo ingestion, lookups, queue pop, and analytical query latency."""

import argparse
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


def _measure_queries(conn, sql, iterations):
    start = time.perf_counter()
    result = None
    for _ in range(iterations):
        result = conn.execute(sql).fetchall()
    return (time.perf_counter() - start) / iterations, result


def run_speedguard_audit(scale, batch_size, lookup_count, iterations):
    db = nemo.connect(
        "speedguard_audit",
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    )
    conn = db.connect_sync()
    measurements = []
    try:
        conn.execute(
            "CREATE TABLE bench_data "
            "(id INTEGER PRIMARY KEY, category TEXT, val DOUBLE)"
        )
        start = time.perf_counter()
        for offset in range(1, scale + 1, batch_size):
            end = min(offset + batch_size, scale + 1)
            batch = [
                (row_id, "cat_{0}".format(row_id % 20), float(row_id * 1.5))
                for row_id in range(offset, end)
            ]
            conn.executemany(
                "INSERT INTO bench_data VALUES (?, ?, ?)",
                batch,
            )
        insert_seconds = time.perf_counter() - start
        count = conn.execute("SELECT COUNT(*) FROM bench_data").fetchone()[0]
        if count != scale:
            raise AssertionError("Bulk insert row count did not match requested scale")
        measurements.append(("Bulk ingestion", scale, insert_seconds, "rows/s"))

        ids = [((idx * 97) % scale) + 1 for idx in range(lookup_count)]
        start = time.perf_counter()
        for row_id in ids:
            result = conn.execute(
                "SELECT id FROM bench_data WHERE id = {0}".format(row_id)
            ).fetchone()
            if result is None or result[0] != row_id:
                raise AssertionError("Primary-key lookup returned an unexpected row")
        lookup_seconds = time.perf_counter() - start
        measurements.append(("Primary-key lookups", lookup_count, lookup_seconds, "queries/s"))

        queue_rows = min(20000, max(1, scale // 4))
        conn.execute("CREATE TABLE queue_table (id INTEGER, payload TEXT)")
        conn.executemany(
            "INSERT INTO queue_table VALUES (?, ?)",
            [(idx, "payload_{0}".format(idx)) for idx in range(1, queue_rows + 1)],
        )
        start = time.perf_counter()
        popped = conn.pop("queue_table", count=queue_rows, direction="fifo")
        pop_seconds = time.perf_counter() - start
        if len(popped) != queue_rows:
            raise AssertionError("FIFO pop returned an unexpected row count")
        measurements.append(("Atomic FIFO pop", len(popped), pop_seconds, "rows/s"))

        conn.execute("CREATE TABLE cat_metadata (category TEXT, multiplier DOUBLE)")
        conn.executemany(
            "INSERT INTO cat_metadata VALUES (?, ?)",
            [("cat_{0}".format(idx), 1.0 + idx * 0.1) for idx in range(20)],
        )
        limit = min(1000, scale)
        union_limit = min(500, scale)
        queries = [
            ("Plain scan", "SELECT id, category, val FROM bench_data LIMIT {0}".format(limit)),
            (
                "GROUP BY + aggregates",
                "SELECT category, COUNT(*), SUM(val) FROM bench_data GROUP BY category",
            ),
            (
                "LEFT JOIN",
                "SELECT bench_data.id, cat_metadata.multiplier FROM bench_data "
                "LEFT JOIN cat_metadata ON bench_data.category = cat_metadata.category "
                "LIMIT {0}".format(limit),
            ),
            (
                "UNION",
                "SELECT category FROM bench_data WHERE id <= {0} "
                "UNION SELECT category FROM cat_metadata".format(union_limit),
            ),
        ]
        query_times = {}
        for label, sql in queries:
            elapsed, result = _measure_queries(conn, sql, iterations)
            if not result:
                raise AssertionError("{0} unexpectedly returned no rows".format(label))
            query_times[label] = elapsed

        baseline = query_times["Plain scan"]
        for label in ("Plain scan", "GROUP BY + aggregates", "LEFT JOIN", "UNION"):
            ratio = query_times[label] / baseline if baseline else 0.0
            measurements.append(
                ("{0} latency ({1:.2f}x scan)".format(label, ratio), 1, query_times[label], "queries/s")
            )
    finally:
        conn.close()
        db.close()
    return measurements


def write_report(path, scale, batch_size, lookup_count, iterations, measurements):
    lines = [
        "# Nemo speed-guard report",
        "",
        "Generated: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "## Run configuration",
        "",
        "- Python: `{0}`".format(platform.python_version()),
        "- Platform: `{0}`".format(platform.platform()),
        "- Nemo: `{0}`".format(getattr(nemo, "__version__", "unknown")),
        "- Connection: `buffer_pool_mb=512`, `min_connections=1`, `max_connections=12`, `durability=normal`.",
        "- Rows: {0:,}; batch size: {1:,}; point lookups: {2:,}; query iterations: {3}.".format(
            scale, batch_size, lookup_count, iterations
        ),
        "",
        "## Measured results",
        "",
        "| Workload | Elapsed / operation | Throughput |",
        "| --- | ---: | ---: |",
    ]
    for label, count, elapsed, unit in measurements:
        throughput = count / elapsed if elapsed else 0.0
        lines.append("| {0} | {1:.4f} s | {2:,.0f} {3} |".format(label, elapsed, throughput, unit))
    lines.extend(["", "Timings are observations from this run, not guaranteed thresholds.", ""])
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rows", type=int, default=100000)
    parser.add_argument("--batch-size", type=int, default=10000)
    parser.add_argument("--lookups", type=int, default=5000)
    parser.add_argument("--iterations", type=int, default=10)
    parser.add_argument(
        "--report",
        type=Path,
        default=PROJECT_ROOT / "benchmarks" / "speedguard_report.md",
    )
    args = parser.parse_args()
    if min(args.rows, args.batch_size, args.lookups, args.iterations) < 1:
        parser.error("rows, batch-size, lookups, and iterations must all be positive")
    if args.lookups > args.rows:
        parser.error("lookups cannot exceed rows")

    with tempfile.TemporaryDirectory(prefix="nemo-speedguard-") as workdir:
        previous_cwd = os.getcwd()
        try:
            os.chdir(workdir)
            measurements = run_speedguard_audit(
                args.rows, args.batch_size, args.lookups, args.iterations
            )
        finally:
            os.chdir(previous_cwd)
    write_report(
        args.report.resolve(),
        args.rows,
        args.batch_size,
        args.lookups,
        args.iterations,
        measurements,
    )
    print("Speed-guard report written to {0}".format(args.report.resolve()))
    for label, count, elapsed, unit in measurements:
        print("{0}: {1:,.0f} {2}".format(label, count / elapsed if elapsed else 0, unit))


if __name__ == "__main__":
    main()
