#!/usr/bin/env python3
"""Measure Nemo datatype round-trips and representative SQL/Python APIs."""

import argparse
import datetime
import json
import os
import platform
import sys
import tempfile
import time
from pathlib import Path
from typing import List, Tuple

PROJECT_ROOT = Path(__file__).resolve().parents[1]
PACKAGE_DIR = PROJECT_ROOT / "python" / "src"
if str(PACKAGE_DIR) not in sys.path:
    sys.path.insert(0, str(PACKAGE_DIR))

import nemo

CREATE_TABLE = """
CREATE TABLE all_types (
    id BIGINT PRIMARY KEY,
    ti TINYINT,
    si SMALLINT,
    ii INTEGER,
    bi BIGINT,
    rl REAL,
    db DOUBLE,
    nm NUMERIC(12, 4),
    vc VARCHAR NOT NULL,
    tx TEXT,
    ch CHAR(5),
    by_ BYTEA,
    dt DATE,
    tm TIME,
    ts TIMESTAMP,
    tstz TIMESTAMPTZ,
    iv INTERVAL,
    uu UUID,
    ar ARRAY,
    js JSON,
    jb JSONB,
    dc DICT,
    en ENUM,
    bt BIT(4),
    vb VARBIT(8),
    in4 INET,
    cidr CIDR,
    mac MACADDR,
    rng RANGE,
    bl BOOLEAN,
    null_value TEXT
)
"""

def make_rows(row_count: int) -> List[Tuple[object, ...]]:
    rows = []
    for row_id in range(1, row_count + 1):
        values = (
            row_id,
            row_id % 128,
            row_id % 30000,
            row_id * 3,
            row_id * 100000,
            row_id + 0.25,
            row_id + 0.5,
            row_id + 0.125,
            "user_{0}".format(row_id),
            "payload text {0}".format(row_id),
            "ABCDE",
            b"nemo",
            "2026-01-01",
            "12:34:56",
            "2026-01-01T12:34:56Z",
            "2026-01-01T12:34:56+00:00",
            "1 day 02:30:00",
            "a0eebc99-9c0b-4ef8-bb6d-{0:012d}".format(row_id),
            json.dumps([row_id, 2, 3]),
            json.dumps({"tag": "nemo", "id": row_id}),
            json.dumps({"id": row_id, "enabled": True}),
            json.dumps({"tier": "gold", "id": row_id}),
            "active",
            "1010",
            "110011",
            "192.168.1.1",
            "10.0.0.0/24",
            "08:00:2b:01:02:03",
            "[1, 100)",
            row_id % 2 == 0,
            None,
        )
        rows.append(values)
    return rows


def sql_literal(value: object) -> str:
    if value is None:
        return "NULL"
    if isinstance(value, bool):
        return "TRUE" if value else "FALSE"
    if isinstance(value, bytes):
        return "'\\\\x{0}'".format(value.hex())
    if isinstance(value, str):
        return "'{0}'".format(value.replace("'", "''"))
    return str(value)


def run_benchmarks(row_count: int, batch_size: int):
    rows = make_rows(row_count)
    row_values = [
        "({0})".format(", ".join(sql_literal(value) for value in row))
        for row in rows
    ]
    db = nemo.connect(
        "benchmark_library_coverage",
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    )
    conn = db.connect_sync()
    measurements = []
    try:
        conn.execute(CREATE_TABLE)
        start = time.perf_counter()
        for offset in range(0, row_count, batch_size):
            values_sql = ", ".join(row_values[offset:offset + batch_size])
            conn.execute("INSERT INTO all_types VALUES {0}".format(values_sql))
        insert_seconds = time.perf_counter() - start
        measurements.append(("All-type insert", row_count, insert_seconds, "rows/s"))

        start = time.perf_counter()
        selected = conn.execute("SELECT * FROM all_types ORDER BY id").fetchall()
        scan_seconds = time.perf_counter() - start
        if len(selected) != row_count or len(selected[0]) != 31:
            raise AssertionError("Datatype scan returned an unexpected number of rows or columns")
        if selected[0][-1] is not None:
            raise AssertionError("NULL value did not round-trip as None")
        measurements.append(("All-type round-trip scan", row_count, scan_seconds, "rows/s"))

        start = time.perf_counter()
        columnar = conn.extract_columnar("all_types", columns=["id", "vc"])
        elapsed = time.perf_counter() - start
        if set(columnar) != {"id", "vc"} or len(columnar["id"]) != row_count:
            raise AssertionError("extract_columnar returned an unexpected shape")
        measurements.append(("Columnar extraction (2 columns)", row_count, elapsed, "rows/s"))

        start = time.perf_counter()
        analyzed = conn.analyze("all_types")
        elapsed = time.perf_counter() - start
        if not analyzed:
            raise AssertionError("ANALYZE did not report success")
        measurements.append(("ANALYZE", 1, elapsed, "operations/s"))
    finally:
        conn.close()
        db.close()
    return measurements


def write_report(path: Path, row_count: int, batch_size: int, measurements):
    lines = [
        "# Nemo datatype and API benchmark report",
        "",
        "Generated: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "## Run configuration",
        "",
        "- Python: `{0}`".format(platform.python_version()),
        "- Platform: `{0}`".format(platform.platform()),
        "- Nemo: `{0}`".format(getattr(nemo, "__version__", "unknown")),
        "- Connection: `buffer_pool_mb=512`, `min_connections=1`, `max_connections=12`, `durability=normal`.",
        "- Dataset: {0:,} rows across the documented numeric, text, binary, temporal, UUID, collection, JSON, network, bit-string, range, boolean, and NULL representations.".format(row_count),
        "- Insert batch size: {0:,}".format(batch_size),
        "- Every timed result is checked for expected row counts and API shape before it is reported.",
        "",
        "## Measured results",
        "",
        "| Workload | Elapsed | Throughput |",
        "| --- | ---: | ---: |",
    ]
    for label, count, elapsed, unit in measurements:
        throughput = count / elapsed if elapsed else 0.0
        lines.append("| {0} | {1:.4f} s | {2:,.0f} {3} |".format(label, elapsed, throughput, unit))
    lines.extend(
        [
            "",
            "This is a Nemo-only coverage/performance run; it does not imply that SQLite supports Nemo-specific types or APIs.",
            "",
        ]
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rows", type=int, default=1000)
    parser.add_argument("--batch-size", type=int, default=250)
    parser.add_argument(
        "--report",
        type=Path,
        default=PROJECT_ROOT / "benchmarks" / "library_coverage_report.md",
    )
    args = parser.parse_args()
    if args.rows < 1 or args.batch_size < 1:
        parser.error("rows and batch-size must be positive")

    with tempfile.TemporaryDirectory(prefix="nemo-coverage-") as workdir:
        previous_cwd = os.getcwd()
        try:
            os.chdir(workdir)
            measurements = run_benchmarks(args.rows, args.batch_size)
        finally:
            os.chdir(previous_cwd)
    write_report(args.report.resolve(), args.rows, args.batch_size, measurements)
    print("Coverage report written to {0}".format(args.report.resolve()))
    for label, count, elapsed, unit in measurements:
        throughput = count / elapsed if elapsed else 0.0
        print("{0}: {1:,.0f} {2}".format(label, throughput, unit))


if __name__ == "__main__":
    main()
