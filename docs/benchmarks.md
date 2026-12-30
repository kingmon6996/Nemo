# Nemo benchmarks

Use the runnable benchmark programs in [`benchmarks/`](../benchmarks/). 
The default suite writes current result tables and pass/fail statuses into this document. It omits host and system configuration details. Timings are observations, not guarantees.

## Suites

| Program | Purpose |
| --- | --- |
| [`benchmark_nemo_vs_sqlite.py`](../benchmarks/benchmark_nemo_vs_sqlite.py) | Bulk transactional batched inserts, one-by-one and concurrent prepared inserts; full, projected, and columnar scans; primary-key point/range access; selective and NULL predicates; pagination; secondary-index build/lookups; inner/left joins; aggregates, grouping, distinct, CTEs; JSON/math functions; and update/delete comparisons against SQLite. |
| [`benchmark_library_coverage.py`](../benchmarks/benchmark_library_coverage.py) | Broad native datatype round-trip plus columnar extraction and analysis API checks. |
| [`benchmark_sql_functions.py`](../benchmarks/benchmark_sql_functions.py) | Runs every SQL function documented in [`sql_functions.md`](sql_functions.md), reporting timing and any failing expression. |
| [`benchmark_sql_features.py`](../benchmarks/benchmark_sql_features.py) | Exercises representative SQL language features and sync/async connector APIs. |
| [`benchmark_speedguard.py`](../benchmarks/benchmark_speedguard.py) | Ingestion, point lookup, FIFO pop, and relative analytical query timings. |
| [`benchmark_suite.py`](../benchmarks/benchmark_suite.py) | Runs all five programs and the 20,000-row comparison scenario, recording results and pass/fail status here. |

Benchmarks use `buffer_pool_mb=512`, `min_connections=1`,
`max_connections=12`, and `durability="normal"`. SQLite comparisons use WAL
and `synchronous=NORMAL`. These settings are benchmark-specific and do not
change SDK defaults or examples.

The Nemo-vs-SQLite comparison validates each workload against SQLite and
expected results before reporting timings. Bulk batch inserts and repeated
read queries report medians; bulk engine order alternates and each trial uses
a fresh table. One-by-one insert, index-build, update, delete, and
concurrent-write tests are single-run measurements. The concurrent
test uses up to four writers inserting disjoint portions of one dataset in
separate transactions. Columnar extraction compares Nemo's column-oriented
API with SQLite row fetching plus Python transposition and is labeled
accordingly. Results are grouped by writes, concurrency, reads, indexes,
relational operations, analytics, and functions. Each workload's measured
winner is reported honestly; the suite does not guarantee an overall winner.
Nemo-only APIs without a comparable SQLite operation are benchmarked in the
library-coverage and SQL-feature suites.
The comparison report documents the bounded result sizes used for range,
filter, pagination, and join workloads alongside the full dataset size.

### Interpreting write performance

Concurrent-writer support is a capability, not a promise that every write
workload will be faster. MVCC visibility, WAL, and transaction coordination
can add overhead relative to SQLite's highly optimized single-writer path,
especially for short transactions or small batches. These are potential
tradeoffs, not a proven cause for an individual timing; the benchmark does
not profile engine internals. Compare the bulk, one-by-one, and concurrent
results separately. A 1,024 MiB Nemo buffer-pool trial did not show a reliable
write improvement, so the benchmark remains at 512 MiB.

The default suite also runs a 20,000-row comparison using 500-row insert
batches; its results appear below. This larger ingestion workload does not
guarantee a Nemo win.

## Run the full suite

From the repository root:

```powershell
python benchmarks\benchmark_suite.py
```

The default workload uses 10,000 rows for the comparison, 1,000 rows for
datatype/API coverage, batches of 1,000, 1,000 point lookups, and five query
repetitions. Use a smaller smoke run before larger workloads:

```powershell
python benchmarks\benchmark_suite.py --rows 100 --batch-size 50 --lookups 20 --repeats 1 --coverage-rows 10
```

By default, the suite consolidates the latest results and pass/fail statuses
into the recorded-results section below. To retain separate generated reports
and an index in a chosen directory, pass `--report-dir <path>`.

The separate 20-million-row scripts in [`tests/`](../tests/) are stress runs,
not part of the default suite. They can take significant time and disk space.

## Recorded benchmark results

Recorded: 2026-12-30T16:58:17.765956+00:00

This section contains the latest generated benchmark results. Host, OS, software-version, and connection-setting metadata are intentionally omitted; timing values remain run-specific, not guarantees.

- Default-suite comparison rows: 10,000; coverage rows: 1,000; batch size: 1,000; query repetitions: 5.

### Nemo vs SQLite



#### Workload size

- Dataset: 10,000 rows; insert batch size: 1,000; point lookups: 1,000; query repeats: 5
- Join results use up to 1,000 ordered rows; range scans cap at 200 rows; the selective filter returns at most 100 and pagination at most 50. Full scans, aggregates, CTEs, and DML use the full dataset.
- Bulk batch insert and read-query times are medians across the requested repetitions; engine order alternates and each bulk trial uses a fresh table. One-by-one inserts, concurrent inserts, index build, update, and delete are single-run measurements.
- Concurrent inserts use up to four writers, each inserting a disjoint portion of the same dataset in one transaction. Nemo uses its synchronous connection pool; SQLite uses independent connections and transactions.
- Columnar extraction compares Nemo's column-oriented API with SQLite row fetching plus Python column transposition; the report labels this result-shape difference explicitly.
- Every SQL result is checked against SQLite and its expected rows before timings are written.

#### Measured results

##### Writes

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Bulk transactional batch insert (batched executemany) | 0.008128 s | 1,230,300 rows/s | 0.008174 s | 1,223,346 rows/s | Nemo 1.01x |
| One-by-one prepared inserts (one transaction) | 0.076435 s | 130,831 rows/s | 0.013717 s | 729,033 rows/s | SQLite 5.57x |
| UPDATE matching rows | 0.041952 s | 29,796 rows/s | 0.016094 s | 77,669 rows/s | SQLite 2.61x |
| DELETE matching rows | 0.027047 s | 46,217 rows/s | 0.001913 s | 653,424 rows/s | SQLite 14.14x |

##### Concurrency

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Parallel prepared inserts (4 writers) | 0.111564 s | 89,634 rows/s | 0.050805 s | 196,829 rows/s | SQLite 2.20x |

##### Reads

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Projected-column scan | 0.001907 s | 5,245,214 rows/s | 0.004126 s | 2,423,596 rows/s | Nemo 2.16x |
| Full-row ordered scan | 0.005640 s | 1,773,050 rows/s | 0.008174 s | 1,223,316 rows/s | Nemo 1.45x |
| Primary-key range scan | 0.000037 s | 5,376,344 rows/s | 0.000071 s | 2,812,939 rows/s | Nemo 1.91x |
| Selective predicate + limit | 0.000042 s | 23,753 queries/s | 0.000062 s | 16,051 queries/s | Nemo 1.48x |
| NULL predicate | 0.000288 s | 3,471 queries/s | 0.000503 s | 1,987 queries/s | Nemo 1.75x |
| Ordered pagination | 0.000013 s | 74,627 queries/s | 0.000016 s | 64,103 queries/s | Nemo 1.16x |

##### Indexes

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Primary-key point lookups | 0.028044 s | 35,658 queries/s | 0.009309 s | 107,423 queries/s | SQLite 3.01x |
| Secondary-index build | 0.112702 s | 9 operations/s | 0.004114 s | 243 operations/s | SQLite 27.40x |
| Secondary-index equality lookup | 0.000464 s | 2,693,965 rows/s | 0.000665 s | 1,878,569 rows/s | Nemo 1.43x |

##### Relational

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| INNER JOIN | 0.000335 s | 2,983,294 rows/s | 0.000371 s | 2,696,872 rows/s | Nemo 1.11x |
| LEFT JOIN with unmatched rows | 0.000331 s | 3,024,803 rows/s | 0.000378 s | 2,644,104 rows/s | Nemo 1.14x |

##### Analytics

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Columnar extraction vs SQLite row transposition | 0.000540 s | 18,535,681 rows/s | 0.004858 s | 2,058,376 rows/s | Nemo 9.01x |
| Scalar aggregates | 0.000323 s | 3,095 queries/s | 0.001014 s | 986 queries/s | Nemo 3.14x |
| GROUP BY + aggregates | 0.001213 s | 825 queries/s | 0.001657 s | 603 queries/s | Nemo 1.37x |
| DISTINCT regions | 0.000589 s | 1,698 queries/s | 0.000289 s | 3,463 queries/s | SQLite 2.04x |
| CTE + filtered scan | 0.001997 s | 2,504,132 rows/s | 0.002222 s | 2,249,820 rows/s | Nemo 1.11x |

##### Functions

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| JSON extraction + math functions | 0.127189 s | 78,623 rows/s | 0.007629 s | 1,310,753 rows/s | SQLite 16.67x |

Throughput uses each workload's unit: rows/s for scans and mutations, queries/s for query invocations, and operations/s for index creation. Query repetitions are not counted as extra work.
These measurements describe this run and are not performance guarantees.

### 20,000-row comparison scenario



#### Workload size

- Dataset: 20,000 rows; insert batch size: 500; point lookups: 100; query repeats: 5
- Join results use up to 1,000 ordered rows; range scans cap at 200 rows; the selective filter returns at most 100 and pagination at most 50. Full scans, aggregates, CTEs, and DML use the full dataset.
- Bulk batch insert and read-query times are medians across the requested repetitions; engine order alternates and each bulk trial uses a fresh table. One-by-one inserts, concurrent inserts, index build, update, and delete are single-run measurements.
- Concurrent inserts use up to four writers, each inserting a disjoint portion of the same dataset in one transaction. Nemo uses its synchronous connection pool; SQLite uses independent connections and transactions.
- Columnar extraction compares Nemo's column-oriented API with SQLite row fetching plus Python column transposition; the report labels this result-shape difference explicitly.
- Every SQL result is checked against SQLite and its expected rows before timings are written.

#### Measured results

##### Writes

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Bulk transactional batch insert (batched executemany) | 0.019938 s | 1,003,095 rows/s | 0.015800 s | 1,265,815 rows/s | SQLite 1.26x |
| One-by-one prepared inserts (one transaction) | 0.122429 s | 163,360 rows/s | 0.020640 s | 968,978 rows/s | SQLite 5.93x |
| UPDATE matching rows | 0.078717 s | 31,760 rows/s | 0.014417 s | 173,411 rows/s | SQLite 5.46x |
| DELETE matching rows | 0.066892 s | 37,374 rows/s | 0.002857 s | 875,105 rows/s | SQLite 23.41x |

##### Concurrency

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Parallel prepared inserts (4 writers) | 0.111550 s | 179,292 rows/s | 0.115510 s | 173,145 rows/s | Nemo 1.04x |

##### Reads

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Projected-column scan | 0.004731 s | 4,226,989 rows/s | 0.008141 s | 2,456,852 rows/s | Nemo 1.72x |
| Full-row ordered scan | 0.010427 s | 1,918,005 rows/s | 0.015574 s | 1,284,167 rows/s | Nemo 1.49x |
| Primary-key range scan | 0.000044 s | 4,535,147 rows/s | 0.000074 s | 2,691,790 rows/s | Nemo 1.68x |
| Selective predicate + limit | 0.000041 s | 24,450 queries/s | 0.000061 s | 16,287 queries/s | Nemo 1.50x |
| NULL predicate | 0.001097 s | 912 queries/s | 0.001036 s | 966 queries/s | SQLite 1.06x |
| Ordered pagination | 0.000013 s | 76,923 queries/s | 0.000015 s | 64,516 queries/s | Nemo 1.19x |

##### Indexes

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Primary-key point lookups | 0.002663 s | 37,549 queries/s | 0.000461 s | 216,826 queries/s | SQLite 5.77x |
| Secondary-index build | 0.175553 s | 6 operations/s | 0.004714 s | 212 operations/s | SQLite 37.24x |
| Secondary-index equality lookup | 0.001297 s | 1,927,525 rows/s | 0.001393 s | 1,794,301 rows/s | Nemo 1.07x |

##### Relational

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| INNER JOIN | 0.000645 s | 1,549,187 rows/s | 0.000577 s | 1,731,602 rows/s | SQLite 1.12x |
| LEFT JOIN with unmatched rows | 0.000354 s | 2,827,255 rows/s | 0.000446 s | 2,241,650 rows/s | Nemo 1.26x |

##### Analytics

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Columnar extraction vs SQLite row transposition | 0.001540 s | 12,991,231 rows/s | 0.009043 s | 2,211,680 rows/s | Nemo 5.87x |
| Scalar aggregates | 0.000772 s | 1,295 queries/s | 0.001874 s | 534 queries/s | Nemo 2.43x |
| GROUP BY + aggregates | 0.002010 s | 497 queries/s | 0.003349 s | 299 queries/s | Nemo 1.67x |
| DISTINCT regions | 0.000785 s | 1,275 queries/s | 0.000547 s | 1,828 queries/s | SQLite 1.43x |
| CTE + filtered scan | 0.004797 s | 2,084,810 rows/s | 0.004105 s | 2,436,113 rows/s | SQLite 1.17x |

##### Functions

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| JSON extraction + math functions | 0.257766 s | 77,590 rows/s | 0.015027 s | 1,330,955 rows/s | SQLite 17.15x |

Throughput uses each workload's unit: rows/s for scans and mutations, queries/s for query invocations, and operations/s for index creation. Query repetitions are not counted as extra work.
These measurements describe this run and are not performance guarantees.

### Datatype and API coverage



#### Run configuration

- Dataset: 1,000 rows across the documented numeric, text, binary, temporal, UUID, collection, JSON, network, bit-string, range, boolean, and NULL representations.
- Insert batch size: 1,000
- Every timed result is checked for expected row counts and API shape before it is reported.

#### Measured results

| Workload | Elapsed | Throughput |
| --- | ---: | ---: |
| All-type insert | 0.0731 s | 13,677 rows/s |
| All-type round-trip scan | 0.0030 s | 329,283 rows/s |
| Columnar extraction (2 columns) | 0.0002 s | 4,686,036 rows/s |
| ANALYZE | 0.0277 s | 36 operations/s |

This is a Nemo-only coverage/performance run; it does not imply that SQLite supports Nemo-specific types or APIs.

### SQL built-in functions



- Each function was executed 5 times; a valid single-scalar result is required per call.
- Function catalog follows [`docs/sql_functions.md`](./sql_functions.md).

#### Results

| Category | Expression | Total elapsed | Calls/s | Status |
| --- | --- | ---: | ---: | --- |
| JSON | `json_extract('{"user":{"id":7}}', '$.user.id')` | 0.000178 s | 28,121 | PASS |
| JSON | `json_value('{"status":"active"}', '$.status')` | 0.000166 s | 30,048 | PASS |
| JSON | `json_get_text('{"code":"A7"}', '$.code')` | 0.000087 s | 57,405 | PASS |
| JSON | `json_get_int('{"age":31}', '$.age')` | 0.000078 s | 64,516 | PASS |
| JSON | `json_get_float('{"score":8.25}', '$.score')` | 0.000100 s | 49,801 | PASS |
| JSON | `json_get_bool('{"verified":true}', '$.verified')` | 0.000099 s | 50,556 | PASS |
| JSON | `json_get_json('{"config":{"enabled":true}}', '$.config')` | 0.000111 s | 45,167 | PASS |
| JSON | `json_exists('{"token":"x"}', '$.token')` | 0.000085 s | 59,102 | PASS |
| JSON | `json_keys('{"a":1,"b":2}')` | 0.000070 s | 71,531 | PASS |
| JSON | `json_values('{"a":1,"b":2}')` | 0.000066 s | 75,301 | PASS |
| JSON | `json_length('[1,2,3]')` | 0.000058 s | 86,655 | PASS |
| JSON | `json_typeof('{"x":1}')` | 0.000055 s | 91,075 | PASS |
| JSON | `json_valid('{"valid":true}')` | 0.000081 s | 61,652 | PASS |
| JSON | `json_contains('{"role":"admin"}', 'admin')` | 0.000087 s | 57,537 | PASS |
| JSON | `json_set('{"a":1}', '$.b', 2)` | 0.000075 s | 66,756 | PASS |
| JSON | `json_insert('{"a":1}', '$.b', 2)` | 0.000076 s | 65,876 | PASS |
| JSON | `json_remove('{"a":1,"b":2}', '$.b')` | 0.000080 s | 62,500 | PASS |
| JSON | `json_merge('{"a":1}', '{"b":2}')` | 0.000077 s | 64,767 | PASS |
| JSON | `json_pretty('{"a":1}')` | 0.000065 s | 76,805 | PASS |
| JSON | `json_quote('hello')` | 0.000051 s | 98,619 | PASS |
| JSON | `json_unquote('"hello"')` | 0.000058 s | 86,806 | PASS |
| JSONB | `jsonb_extract('{"id":7}', '$.id')` | 0.000074 s | 67,295 | PASS |
| JSONB | `jsonb_value('{"id":7}', '$.id')` | 0.000068 s | 73,206 | PASS |
| JSONB | `jsonb_contains('{"role":"vip"}', 'vip')` | 0.000083 s | 60,168 | PASS |
| JSONB | `jsonb_set('{"level":1}', '$.level', 2)` | 0.000084 s | 59,524 | PASS |
| JSONB | `jsonb_merge('{"a":1}', '{"b":2}')` | 0.000077 s | 64,767 | PASS |
| ARRAY | `array_length('[1,2,3]')` | 0.000059 s | 84,317 | PASS |
| ARRAY | `array_cardinality('[1,2,3]')` | 0.000066 s | 75,529 | PASS |
| ARRAY | `array_dims('[1,2,3]')` | 0.000057 s | 87,873 | PASS |
| ARRAY | `array_ndims('[1,2,3]')` | 0.000055 s | 91,743 | PASS |
| ARRAY | `array_lower('[1,2,3]')` | 0.000054 s | 92,251 | PASS |
| ARRAY | `array_upper('[1,2,3]')` | 0.000057 s | 87,566 | PASS |
| ARRAY | `array_is_empty('[]')` | 0.000052 s | 95,785 | PASS |
| ARRAY | `array_get('[4,5,6]', 2)` | 0.000059 s | 84,175 | PASS |
| ARRAY | `array_first('[4,5,6]')` | 0.000058 s | 85,911 | PASS |
| ARRAY | `array_last('[4,5,6]')` | 0.000056 s | 89,767 | PASS |
| ARRAY | `array_slice('[1,2,3,4]', 2, 3)` | 0.000072 s | 69,832 | PASS |
| ARRAY | `array_append('[1,2]', 3)` | 0.000061 s | 81,833 | PASS |
| ARRAY | `array_prepend(0, '[1,2]')` | 0.000064 s | 77,882 | PASS |
| ARRAY | `array_concat('[1,2]', '[3,4]')` | 0.000071 s | 69,930 | PASS |
| ARRAY | `array_remove('[1,2,2]', 2)` | 0.000064 s | 78,740 | PASS |
| ARRAY | `array_replace('[1,2,2]', 2, 3)` | 0.000070 s | 71,327 | PASS |
| ARRAY | `array_position('[4,5,6]', 5)` | 0.000067 s | 74,738 | PASS |
| ARRAY | `array_contains('[4,5,6]', 5)` | 0.000067 s | 75,075 | PASS |
| ARRAY | `array_distinct('[1,2,2]')` | 0.000062 s | 80,386 | PASS |
| ARRAY | `array_sort('[3,1,2]')` | 0.000057 s | 87,108 | PASS |
| ARRAY | `array_reverse('[1,2,3]')` | 0.000061 s | 82,102 | PASS |
| ARRAY | `array_sum('[1,2,3]')` | 0.000057 s | 87,719 | PASS |
| ARRAY | `array_avg('[1,2,3]')` | 0.000054 s | 93,110 | PASS |
| ARRAY | `array_min('[1,2,3]')` | 0.000060 s | 83,893 | PASS |
| ARRAY | `array_max('[1,2,3]')` | 0.000054 s | 92,081 | PASS |
| ARRAY | `array_to_string('[1,2,3]', ',')` | 0.000070 s | 71,736 | PASS |
| ARRAY | `string_to_array('a,b,c', ',')` | 0.000066 s | 75,415 | PASS |
| ARRAY | `array_to_json('[1,2,3]')` | 0.000057 s | 87,566 | PASS |
| ARRAY | `json_to_array('[1,2,3]')` | 0.000057 s | 88,183 | PASS |
| DICT | `dict_get('{"role":"admin"}', 'role')` | 0.000098 s | 51,125 | PASS |
| DICT | `dict_get_or('{"a":1}', 'missing', 'n/a')` | 0.000086 s | 57,803 | PASS |
| DICT | `dict_has_key('{"status":"ok"}', 'status')` | 0.000086 s | 58,072 | PASS |
| DICT | `dict_keys('{"a":1,"b":2}')` | 0.000065 s | 76,453 | PASS |
| DICT | `dict_values('{"a":1,"b":2}')` | 0.000067 s | 74,516 | PASS |
| DICT | `dict_size('{"a":1,"b":2}')` | 0.000063 s | 79,618 | PASS |
| DICT | `dict_is_empty('{}')` | 0.000051 s | 98,425 | PASS |
| DICT | `dict_set('{"a":1}', 'b', 2)` | 0.000067 s | 74,627 | PASS |
| DICT | `dict_remove('{"a":1,"b":2}', 'b')` | 0.000076 s | 65,617 | PASS |
| DICT | `dict_merge('{"a":1}', '{"b":2}')` | 0.000077 s | 65,359 | PASS |
| DICT | `dict_to_json('{"a":1}')` | 0.000057 s | 88,183 | PASS |
| DICT | `json_to_dict('{"a":1}')` | 0.000056 s | 90,090 | PASS |
| STRING | `upper('nemo')` | 0.000042 s | 119,904 | PASS |
| STRING | `lower('NEMO')` | 0.000041 s | 123,153 | PASS |
| STRING | `length('nemo')` | 0.000042 s | 118,483 | PASS |
| STRING | `octet_length('nemo')` | 0.000052 s | 95,602 | PASS |
| STRING | `concat('ne', 'mo')` | 0.000050 s | 99,206 | PASS |
| STRING | `concat_ws('-', 'a', 'b')` | 0.000059 s | 84,890 | PASS |
| STRING | `substring('nemo-db', 1, 4)` | 0.000063 s | 78,989 | PASS |
| STRING | `substr('nemo-db', 1, 4)` | 0.000058 s | 86,059 | PASS |
| STRING | `trim('  nemo  ')` | 0.000048 s | 103,093 | PASS |
| STRING | `ltrim('  nemo')` | 0.000045 s | 111,857 | PASS |
| STRING | `rtrim('nemo  ')` | 0.000046 s | 108,225 | PASS |
| STRING | `replace('nemo-db', 'db', 'sql')` | 0.000069 s | 72,254 | PASS |
| STRING | `position('db', 'nemo-db')` | 0.000060 s | 83,612 | PASS |
| STRING | `split_part('a/b/c', '/', 2)` | 0.000064 s | 78,003 | PASS |
| STRING | `starts_with('nemo-db', 'nemo')` | 0.000072 s | 69,832 | PASS |
| STRING | `ends_with('nemo-db', 'db')` | 0.000063 s | 78,864 | PASS |
| STRING | `contains('nemo database', 'data')` | 0.000074 s | 67,204 | PASS |
| STRING | `repeat('na', 2)` | 0.000046 s | 107,759 | PASS |
| STRING | `reverse('nemo')` | 0.000044 s | 112,867 | PASS |
| STRING | `lpad('42', 5, '0')` | 0.000051 s | 97,276 | PASS |
| STRING | `rpad('db', 5, '.')` | 0.000051 s | 98,619 | PASS |
| MATH | `abs(-123.45)` | 0.000052 s | 95,969 | PASS |
| MATH | `round(3.14159, 2)` | 0.000057 s | 88,496 | PASS |
| MATH | `floor(14.8)` | 0.000043 s | 115,473 | PASS |
| MATH | `ceil(14.2)` | 0.000041 s | 121,655 | PASS |
| MATH | `trunc(14.89, 1)` | 0.000050 s | 99,800 | PASS |
| MATH | `mod(10, 3)` | 0.000039 s | 127,226 | PASS |
| MATH | `power(2, 10)` | 0.000044 s | 114,679 | PASS |
| MATH | `sqrt(16)` | 0.000035 s | 143,678 | PASS |
| MATH | `sign(-42)` | 0.000037 s | 133,690 | PASS |
| MATH | `greatest(10, 99, 45)` | 0.000057 s | 88,183 | PASS |
| MATH | `least(10, 99, 45)` | 0.000052 s | 96,899 | PASS |
| RANGE | `range(10, 20)` | 0.000045 s | 111,111 | PASS |
| RANGE | `range_lower('[10, 50)')` | 0.000059 s | 85,034 | PASS |
| RANGE | `range_upper('[10, 50)')` | 0.000058 s | 86,505 | PASS |
| RANGE | `range_contains('[1, 100)', 50)` | 0.000071 s | 70,126 | PASS |
| TEMPORAL | `current_date()` | 0.000136 s | 36,873 | PASS |
| TEMPORAL | `current_time()` | 0.000061 s | 82,372 | PASS |
| TEMPORAL | `current_timestamp()` | 0.000078 s | 63,939 | PASS |
| TEMPORAL | `now()` | 0.000051 s | 98,814 | PASS |
| TEMPORAL | `extract('year', '2026-01-01T00:00:00Z')` | 0.000092 s | 54,289 | PASS |
| TEMPORAL | `date_part('month', '2026-01-01T00:00:00Z')` | 0.000088 s | 56,561 | PASS |
| BINARY/UUID | `hex_encode('nemo')` | 0.000062 s | 80,515 | PASS |
| BINARY/UUID | `hex_decode('6e656d6f')` | 0.000069 s | 72,886 | PASS |
| BINARY/UUID | `base64_encode('hello')` | 0.000062 s | 81,037 | PASS |
| BINARY/UUID | `base64_decode('aGVsbG8=')` | 0.000073 s | 68,306 | PASS |
| BINARY/UUID | `uuid_generate()` | 0.000074 s | 67,295 | PASS |
| BINARY/UUID | `uuid_to_string('a0eebc99-9c0b-4ef8-bb6d-000000000001')` | 0.000121 s | 41,288 | PASS |
| BINARY/UUID | `uuid_parse('a0eebc99-9c0b-4ef8-bb6d-000000000001')` | 0.000114 s | 43,975 | PASS |
| BITWISE | `bit_length('110100')` | 0.000054 s | 92,081 | PASS |
| BITWISE | `bit_count('110100')` | 0.000052 s | 95,420 | PASS |
| BITWISE | `bit_and('1100', '1010')` | 0.000059 s | 84,175 | PASS |
| BITWISE | `bit_or('1100', '1010')` | 0.000058 s | 85,616 | PASS |
| BITWISE | `bit_xor('1100', '1010')` | 0.000059 s | 84,602 | PASS |
| BITWISE | `bit_not('1100')` | 0.000047 s | 106,838 | PASS |
| NETWORK | `host('192.168.1.10/24')` | 0.000064 s | 78,493 | PASS |
| NETWORK | `netmask('10.0.0.0/24')` | 0.000059 s | 85,034 | PASS |
| NETWORK | `is_ipv4('192.168.1.1')` | 0.000058 s | 86,505 | PASS |
| NETWORK | `is_ipv6('2001:db8::1')` | 0.000058 s | 86,207 | PASS |
| SEQUENCE | `nextval('benchmark_sequence')` | 0.000070 s | 71,023 | PASS |
| SEQUENCE | `currval('benchmark_sequence')` | 0.000065 s | 76,805 | PASS |
| SEQUENCE | `nextval_range('benchmark_sequence', 10)` | 0.000084 s | 59,312 | PASS |
| CONDITIONAL/TYPE | `coalesce(NULL, 7)` | 0.000050 s | 99,800 | PASS |
| CONDITIONAL/TYPE | `ifnull(NULL, 7)` | 0.000045 s | 110,132 | PASS |
| CONDITIONAL/TYPE | `nullif(7, 7)` | 0.000041 s | 121,359 | PASS |
| CONDITIONAL/TYPE | `isnull(NULL)` | 0.000040 s | 126,582 | PASS |
| CONDITIONAL/TYPE | `typeof(7)` | 0.000036 s | 138,504 | PASS |
| CONDITIONAL/TYPE | `cast('123' AS INTEGER)` | 0.000047 s | 105,485 | PASS |
| CONDITIONAL/TYPE | `try_cast('invalid' AS INTEGER)` | 0.000061 s | 82,508 | PASS |

#### Summary

- Functions tested: 136
- Passed: 136
- Failed: 0

### SQL features and connectors



- Every operation validates its result or return shape before it is included.

#### Measured results

| Feature/API | Elapsed |
| --- | ---: |
| Secondary index creation | 0.001331 s |
| Indexed lookup | 0.000084 s |
| JOIN | 0.000092 s |
| CTE + aggregate | 0.000057 s |
| Window ranking | 0.000041 s |
| DISTINCT | 0.000016 s |
| UNION ALL | 0.000038 s |
| Prepared statement batch | 0.005408 s |
| Savepoint rollback | 0.001475 s |
| UPSERT + RETURNING | 0.000057 s |
| Columnar extraction | 0.000012 s |
| EXPLAIN | 0.000024 s |
| ANALYZE | 0.000429 s |
| Atomic ID range allocation | 0.000009 s |
| FIFO/LIFO queue pop | 0.000039 s |
| Pooled connection query | 0.000019 s |
| Async connector query | 0.008147 s |
| TRUNCATE + count | 0.000017 s |
| Flush + checkpoint | 0.041493 s |

### Speed guard



#### Run configuration

- Rows: 10,000; batch size: 1,000; point lookups: 1,000; query iterations: 10.

#### Measured results

| Workload | Elapsed / operation | Throughput |
| --- | ---: | ---: |
| Bulk ingestion | 0.0076 s | 1,319,035 rows/s |
| Primary-key lookups | 0.0149 s | 67,114 queries/s |
| Atomic FIFO pop | 0.0005 s | 5,530,973 rows/s |
| Plain scan latency (1.00x scan) | 0.0023 s | 436 queries/s |
| GROUP BY + aggregates latency (0.35x scan) | 0.0008 s | 1,257 queries/s |
| LEFT JOIN latency (0.96x scan) | 0.0022 s | 457 queries/s |
| UNION latency (0.03x scan) | 0.0001 s | 13,504 queries/s |

Timings are observations from this run, not guaranteed thresholds.

### Suite status

- Nemo vs SQLite: PASS
- 20,000-row comparison scenario: PASS
- Datatype and API coverage: PASS
- SQL built-in functions: PASS
- SQL features and connectors: PASS
- Speed guard: PASS
