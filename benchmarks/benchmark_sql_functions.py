#!/usr/bin/env python3
"""Benchmark every SQL built-in documented in docs/sql_functions.md."""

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

FUNCTIONS = [
    ("JSON", "json_extract('{\"user\":{\"id\":7}}', '$.user.id')"),
    ("JSON", "json_value('{\"status\":\"active\"}', '$.status')"),
    ("JSON", "json_get_text('{\"code\":\"A7\"}', '$.code')"),
    ("JSON", "json_get_int('{\"age\":31}', '$.age')"),
    ("JSON", "json_get_float('{\"score\":8.25}', '$.score')"),
    ("JSON", "json_get_bool('{\"verified\":true}', '$.verified')"),
    ("JSON", "json_get_json('{\"config\":{\"enabled\":true}}', '$.config')"),
    ("JSON", "json_exists('{\"token\":\"x\"}', '$.token')"),
    ("JSON", "json_keys('{\"a\":1,\"b\":2}')"),
    ("JSON", "json_values('{\"a\":1,\"b\":2}')"),
    ("JSON", "json_length('[1,2,3]')"),
    ("JSON", "json_typeof('{\"x\":1}')"),
    ("JSON", "json_valid('{\"valid\":true}')"),
    ("JSON", "json_contains('{\"role\":\"admin\"}', 'admin')"),
    ("JSON", "json_set('{\"a\":1}', '$.b', 2)"),
    ("JSON", "json_insert('{\"a\":1}', '$.b', 2)"),
    ("JSON", "json_remove('{\"a\":1,\"b\":2}', '$.b')"),
    ("JSON", "json_merge('{\"a\":1}', '{\"b\":2}')"),
    ("JSON", "json_pretty('{\"a\":1}')"),
    ("JSON", "json_quote('hello')"),
    ("JSON", "json_unquote('\"hello\"')"),
    ("JSONB", "jsonb_extract('{\"id\":7}', '$.id')"),
    ("JSONB", "jsonb_value('{\"id\":7}', '$.id')"),
    ("JSONB", "jsonb_contains('{\"role\":\"vip\"}', 'vip')"),
    ("JSONB", "jsonb_set('{\"level\":1}', '$.level', 2)"),
    ("JSONB", "jsonb_merge('{\"a\":1}', '{\"b\":2}')"),
    ("ARRAY", "array_length('[1,2,3]')"),
    ("ARRAY", "array_cardinality('[1,2,3]')"),
    ("ARRAY", "array_dims('[1,2,3]')"),
    ("ARRAY", "array_ndims('[1,2,3]')"),
    ("ARRAY", "array_lower('[1,2,3]')"),
    ("ARRAY", "array_upper('[1,2,3]')"),
    ("ARRAY", "array_is_empty('[]')"),
    ("ARRAY", "array_get('[4,5,6]', 2)"),
    ("ARRAY", "array_first('[4,5,6]')"),
    ("ARRAY", "array_last('[4,5,6]')"),
    ("ARRAY", "array_slice('[1,2,3,4]', 2, 3)"),
    ("ARRAY", "array_append('[1,2]', 3)"),
    ("ARRAY", "array_prepend(0, '[1,2]')"),
    ("ARRAY", "array_concat('[1,2]', '[3,4]')"),
    ("ARRAY", "array_remove('[1,2,2]', 2)"),
    ("ARRAY", "array_replace('[1,2,2]', 2, 3)"),
    ("ARRAY", "array_position('[4,5,6]', 5)"),
    ("ARRAY", "array_contains('[4,5,6]', 5)"),
    ("ARRAY", "array_distinct('[1,2,2]')"),
    ("ARRAY", "array_sort('[3,1,2]')"),
    ("ARRAY", "array_reverse('[1,2,3]')"),
    ("ARRAY", "array_sum('[1,2,3]')"),
    ("ARRAY", "array_avg('[1,2,3]')"),
    ("ARRAY", "array_min('[1,2,3]')"),
    ("ARRAY", "array_max('[1,2,3]')"),
    ("ARRAY", "array_to_string('[1,2,3]', ',')"),
    ("ARRAY", "string_to_array('a,b,c', ',')"),
    ("ARRAY", "array_to_json('[1,2,3]')"),
    ("ARRAY", "json_to_array('[1,2,3]')"),
    ("DICT", "dict_get('{\"role\":\"admin\"}', 'role')"),
    ("DICT", "dict_get_or('{\"a\":1}', 'missing', 'n/a')"),
    ("DICT", "dict_has_key('{\"status\":\"ok\"}', 'status')"),
    ("DICT", "dict_keys('{\"a\":1,\"b\":2}')"),
    ("DICT", "dict_values('{\"a\":1,\"b\":2}')"),
    ("DICT", "dict_size('{\"a\":1,\"b\":2}')"),
    ("DICT", "dict_is_empty('{}')"),
    ("DICT", "dict_set('{\"a\":1}', 'b', 2)"),
    ("DICT", "dict_remove('{\"a\":1,\"b\":2}', 'b')"),
    ("DICT", "dict_merge('{\"a\":1}', '{\"b\":2}')"),
    ("DICT", "dict_to_json('{\"a\":1}')"),
    ("DICT", "json_to_dict('{\"a\":1}')"),
    ("STRING", "upper('nemo')"),
    ("STRING", "lower('NEMO')"),
    ("STRING", "length('nemo')"),
    ("STRING", "octet_length('nemo')"),
    ("STRING", "concat('ne', 'mo')"),
    ("STRING", "concat_ws('-', 'a', 'b')"),
    ("STRING", "substring('nemo-db', 1, 4)"),
    ("STRING", "substr('nemo-db', 1, 4)"),
    ("STRING", "trim('  nemo  ')"),
    ("STRING", "ltrim('  nemo')"),
    ("STRING", "rtrim('nemo  ')"),
    ("STRING", "replace('nemo-db', 'db', 'sql')"),
    ("STRING", "position('db', 'nemo-db')"),
    ("STRING", "split_part('a/b/c', '/', 2)"),
    ("STRING", "starts_with('nemo-db', 'nemo')"),
    ("STRING", "ends_with('nemo-db', 'db')"),
    ("STRING", "contains('nemo database', 'data')"),
    ("STRING", "repeat('na', 2)"),
    ("STRING", "reverse('nemo')"),
    ("STRING", "lpad('42', 5, '0')"),
    ("STRING", "rpad('db', 5, '.')"),
    ("MATH", "abs(-123.45)"),
    ("MATH", "round(3.14159, 2)"),
    ("MATH", "floor(14.8)"),
    ("MATH", "ceil(14.2)"),
    ("MATH", "trunc(14.89, 1)"),
    ("MATH", "mod(10, 3)"),
    ("MATH", "power(2, 10)"),
    ("MATH", "sqrt(16)"),
    ("MATH", "sign(-42)"),
    ("MATH", "greatest(10, 99, 45)"),
    ("MATH", "least(10, 99, 45)"),
    ("RANGE", "range(10, 20)"),
    ("RANGE", "range_lower('[10, 50)')"),
    ("RANGE", "range_upper('[10, 50)')"),
    ("RANGE", "range_contains('[1, 100)', 50)"),
    ("TEMPORAL", "current_date()"),
    ("TEMPORAL", "current_time()"),
    ("TEMPORAL", "current_timestamp()"),
    ("TEMPORAL", "now()"),
    ("TEMPORAL", "extract('year', '2026-01-01T00:00:00Z')"),
    ("TEMPORAL", "date_part('month', '2026-01-01T00:00:00Z')"),
    ("BINARY/UUID", "hex_encode('nemo')"),
    ("BINARY/UUID", "hex_decode('6e656d6f')"),
    ("BINARY/UUID", "base64_encode('hello')"),
    ("BINARY/UUID", "base64_decode('aGVsbG8=')"),
    ("BINARY/UUID", "uuid_generate()"),
    ("BINARY/UUID", "uuid_to_string('a0eebc99-9c0b-4ef8-bb6d-000000000001')"),
    ("BINARY/UUID", "uuid_parse('a0eebc99-9c0b-4ef8-bb6d-000000000001')"),
    ("BITWISE", "bit_length('110100')"),
    ("BITWISE", "bit_count('110100')"),
    ("BITWISE", "bit_and('1100', '1010')"),
    ("BITWISE", "bit_or('1100', '1010')"),
    ("BITWISE", "bit_xor('1100', '1010')"),
    ("BITWISE", "bit_not('1100')"),
    ("NETWORK", "host('192.168.1.10/24')"),
    ("NETWORK", "netmask('10.0.0.0/24')"),
    ("NETWORK", "is_ipv4('192.168.1.1')"),
    ("NETWORK", "is_ipv6('2001:db8::1')"),
    ("SEQUENCE", "nextval('benchmark_sequence')"),
    ("SEQUENCE", "currval('benchmark_sequence')"),
    ("SEQUENCE", "nextval_range('benchmark_sequence', 10)"),
    ("CONDITIONAL/TYPE", "coalesce(NULL, 7)"),
    ("CONDITIONAL/TYPE", "ifnull(NULL, 7)"),
    ("CONDITIONAL/TYPE", "nullif(7, 7)"),
    ("CONDITIONAL/TYPE", "isnull(NULL)"),
    ("CONDITIONAL/TYPE", "typeof(7)"),
    ("CONDITIONAL/TYPE", "cast('123' AS INTEGER)"),
    ("CONDITIONAL/TYPE", "try_cast('invalid' AS INTEGER)"),
]


def run_benchmarks(repeats):
    db = nemo.connect(
        "benchmark_sql_functions",
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    )
    conn = db.connect_sync()
    results = []
    failures = []
    try:
        conn.execute("CREATE SEQUENCE benchmark_sequence START WITH 1 INCREMENT BY 1")
        for category, expression in FUNCTIONS:
            sql = "SELECT {0}".format(expression)
            try:
                start = time.perf_counter()
                for _ in range(repeats):
                    rows = conn.execute(sql).fetchall()
                    if len(rows) != 1 or len(rows[0]) != 1:
                        raise AssertionError(
                            "expected one scalar row, received {0}".format(rows)
                        )
                elapsed = time.perf_counter() - start
                results.append((category, expression, elapsed, repeats, "PASS"))
            except Exception as exc:
                failures.append((category, expression, str(exc)))
                results.append((category, expression, 0.0, repeats, "FAIL: {0}".format(exc)))
    finally:
        conn.close()
        db.close()
    return results, failures


def write_report(path, repeats, results, failures):
    lines = [
        "# Nemo SQL built-in function benchmark report",
        "",
        "Generated: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "- Python: `{0}`".format(platform.python_version()),
        "- Platform: `{0}`".format(platform.platform()),
        "- Nemo: `{0}`".format(getattr(nemo, "__version__", "unknown")),
        "- Connection: `buffer_pool_mb=512`, `min_connections=1`, `max_connections=12`, `durability=normal`.",
        "- Each function was executed {0} times; a valid single-scalar result is required per call.".format(repeats),
        "- Function catalog follows [`docs/sql_functions.md`](../docs/sql_functions.md).",
        "",
        "## Results",
        "",
        "| Category | Expression | Total elapsed | Calls/s | Status |",
        "| --- | --- | ---: | ---: | --- |",
    ]
    for category, expression, elapsed, count, status in results:
        throughput = count / elapsed if elapsed else 0.0
        lines.append(
            "| {0} | `{1}` | {2:.6f} s | {3:,.0f} | {4} |".format(
                category, expression.replace("|", "\\|"), elapsed, throughput, status
            )
        )
    lines.extend(["", "## Summary", ""])
    lines.append("- Functions tested: {0}".format(len(results)))
    lines.append("- Passed: {0}".format(len(results) - len(failures)))
    lines.append("- Failed: {0}".format(len(failures)))
    lines.append("")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repeats", type=int, default=25)
    parser.add_argument(
        "--report",
        type=Path,
        default=PROJECT_ROOT / "benchmarks" / "sql_functions_report.md",
    )
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("repeats must be positive")

    with tempfile.TemporaryDirectory(prefix="nemo-functions-") as workdir:
        previous_cwd = os.getcwd()
        try:
            os.chdir(workdir)
            results, failures = run_benchmarks(args.repeats)
        finally:
            os.chdir(previous_cwd)
    report_path = args.report.resolve()
    write_report(report_path, args.repeats, results, failures)
    print("Function report written to {0}".format(report_path))
    print("{0} functions passed; {1} failed.".format(len(results) - len(failures), len(failures)))
    for category, expression, error in failures:
        print("FAIL [{0}] {1}: {2}".format(category, expression, error))
    if failures:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
