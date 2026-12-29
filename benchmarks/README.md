# Nemo benchmark suite

These scripts benchmark the Python SDK and SQL engine. They use isolated
temporary database directories, report workload sizes and timings, and check
result counts or output shapes before recording timings. The default suite
consolidates generated results in [`docs/benchmarks.md`](../docs/benchmarks.md).
Pass `--report-dir <path>` to keep separate generated reports. Host and system
configuration details are omitted; measurements are run-specific, not
guarantees.

## Benchmark programs

| Program | Coverage | Results |
| --- | --- | --- |
| [`benchmark_nemo_vs_sqlite.py`](benchmark_nemo_vs_sqlite.py) | Compares bulk transactional batched inserts, one-by-one and concurrent prepared inserts; projected/full and columnar scans; primary-key point/range access; predicates and pagination; secondary indexes; joins; aggregates, grouping, distinct, CTEs; JSON/math functions; updates; and deletes against SQLite | [Recorded results](../docs/benchmarks.md#recorded-benchmark-results) |
| [`benchmark_library_coverage.py`](benchmark_library_coverage.py) | Round-trip insertion and scan of numeric, text, binary, temporal, UUID, collection, JSON, network, bit-string, range, boolean, and NULL values; columnar extraction and `ANALYZE` | [Recorded results](../docs/benchmarks.md#recorded-benchmark-results) |
| [`benchmark_sql_functions.py`](benchmark_sql_functions.py) | Each function documented in [`docs/sql_functions.md`](../docs/sql_functions.md), including JSON, arrays, dictionaries, strings, math, ranges, temporal, binary, UUID, bitwise, network, sequence, and conditional/type utilities | [Recorded results](../docs/benchmarks.md#recorded-benchmark-results) |
| [`benchmark_sql_features.py`](benchmark_sql_features.py) | SQL joins, CTE, windows, `DISTINCT`, set operations, prepared inserts, savepoints, UPSERT/RETURNING, indexes, sequences, columnar extraction, query plans, FIFO/LIFO, pools, and async connector operations | [Recorded results](../docs/benchmarks.md#recorded-benchmark-results) |
| [`benchmark_speedguard.py`](benchmark_speedguard.py) | Batch ingestion, point lookups, FIFO pop, scan baseline, grouping, joins, and union latency | [Recorded results](../docs/benchmarks.md#recorded-benchmark-results) |
| [`benchmark_suite.py`](benchmark_suite.py) | Runs all five programs and the 20,000-row comparison scenario; records pass/fail for each | [Recorded results](../docs/benchmarks.md#recorded-benchmark-results) |

Historical high-scale scripts remain available:
[`benchmark_nemo_vs_sqlite_20m.py`](../tests/benchmark_nemo_vs_sqlite_20m.py)
and
[`benchmark_datatypes_and_functions_20m.py`](../tests/benchmark_datatypes_and_functions_20m.py).
They default to 20 million rows and can require substantial disk space and
runtime. Their timings are separate from the reproducible default suite.

The Nemo-vs-SQLite results group workloads by writes, concurrency, reads,
indexes, relational operations, analytics, and functions. It checks query
results against both SQLite and expected rows before publishing timings.
Bulk batch inserts and repeated reads report medians; engine order alternates
for bulk trials and each trial uses a fresh table. One-by-one inserts,
index-build, update, delete, and concurrent-write workloads are single-run
measurements. The concurrent
workload uses up to four independent writers against the same table, each
inserting its own rows in one transaction. Columnar extraction is explicitly
compared with SQLite row fetching plus Python column transposition. Query
repetition count is not multiplied into reported throughput. Results report
the winner per workload without guaranteeing an overall winner; Nemo-only
APIs without a comparable SQLite operation are covered separately by the
library-coverage and SQL-feature benchmarks.
The results state the row limits used for range, filtered, pagination, and
join workloads; full scans and data mutations use the configured dataset.

## Interpreting write results

Nemo's concurrent-writer capability is about allowing multiple transactions
to make progress; it does not guarantee higher single-writer or per-row
throughput. MVCC visibility, WAL, and transaction coordination can add work
that a simple single-writer workload does not need, while SQLite is highly
optimized for that path. These are possible tradeoffs, not a proven
explanation for any individual result: the benchmark measures outcomes but
does not profile internal costs. Read the one-writer, batched, and concurrent
rows separately, and use the reported numbers rather than assuming Nemo wins.
A 1,024 MiB Nemo pool trial did not show a reliable write improvement, so the
comparison remains at 512 MiB. Increasing the pool is not a substitute for
profiling.

The 20,000-row scenario is included with the other generated results in
[`docs/benchmarks.md`](../docs/benchmarks.md#20-000-row-comparison-scenario).
It uses five alternating bulk-insert trials and reports their medians; it is
a larger batch-ingest scenario, not a guarantee of a Nemo win.

## Run from the repository root

```powershell
python benchmarks\benchmark_suite.py
```

This runs the default comparison with 10,000 rows, 1,000-row batches, 1,000
point lookups, and five timed repetitions; the datatype suite uses 1,000 rows.
The suite also runs the 20,000-row comparison and consolidates all results and
statuses in [`docs/benchmarks.md`](../docs/benchmarks.md). If a documented
function fails, the remaining benchmarks still run, the consolidated results
record that failure, and the suite exits nonzero.

For a quick smoke run:

```powershell
python benchmarks\benchmark_suite.py --rows 100 --batch-size 50 --lookups 20 --repeats 1 --coverage-rows 10
```

Each individual script accepts `--help`. `benchmark_suite.py --report-dir
<path>` writes separate reports and an index to that directory instead of
consolidating them into the docs. Individual programs accept `--report <path>`
for their own output. A function benchmark with any unsupported or invalid
query prints and records the failure, then exits nonzero rather than treating
it as a pass.
