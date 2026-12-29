# Nemo benchmarks

Use the runnable benchmark programs in [`benchmarks/`](../benchmarks/) rather
than the historical `test.py` and `test2.py` names. The default suite writes
current result tables and pass/fail statuses into this document. It omits host
and system configuration details. Timings are observations, not guarantees.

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

Recorded: 2026-12-29T06:21:23.487303+00:00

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
| Bulk transactional batch insert (batched executemany) | 0.038485 s | 259,844 rows/s | 0.064774 s | 154,383 rows/s | Nemo 1.68x |
| One-by-one prepared inserts (one transaction) | 0.462475 s | 21,623 rows/s | 0.128843 s | 77,614 rows/s | SQLite 3.59x |
| UPDATE matching rows | 0.142699 s | 8,760 rows/s | 0.082390 s | 15,172 rows/s | SQLite 1.73x |
| DELETE matching rows | 0.119869 s | 10,428 rows/s | 0.003872 s | 322,839 rows/s | SQLite 30.96x |

##### Concurrency

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Parallel prepared inserts (4 writers) | 0.247467 s | 40,409 rows/s | 0.202439 s | 49,398 rows/s | SQLite 1.22x |

##### Reads

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Projected-column scan | 0.016298 s | 613,568 rows/s | 0.030842 s | 324,229 rows/s | Nemo 1.89x |
| Full-row ordered scan | 0.035004 s | 285,684 rows/s | 0.059082 s | 169,257 rows/s | Nemo 1.69x |
| Primary-key range scan | 0.000081 s | 2,481,392 rows/s | 0.000176 s | 1,137,657 rows/s | Nemo 2.18x |
| Selective predicate + limit | 0.000142 s | 7,062 queries/s | 0.000167 s | 5,981 queries/s | Nemo 1.18x |
| NULL predicate | 0.004493 s | 223 queries/s | 0.002104 s | 475 queries/s | SQLite 2.14x |
| Ordered pagination | 0.000030 s | 33,445 queries/s | 0.000070 s | 14,368 queries/s | Nemo 2.33x |

##### Indexes

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Primary-key point lookups | 0.197357 s | 5,067 queries/s | 0.094031 s | 10,635 queries/s | SQLite 2.10x |
| Secondary-index build | 0.229888 s | 4 operations/s | 0.006331 s | 158 operations/s | SQLite 36.31x |
| Secondary-index equality lookup | 0.003264 s | 382,954 rows/s | 0.003168 s | 394,633 rows/s | SQLite 1.03x |

##### Relational

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| INNER JOIN | 0.002779 s | 359,855 rows/s | 0.002667 s | 374,953 rows/s | SQLite 1.04x |
| LEFT JOIN with unmatched rows | 0.001565 s | 638,978 rows/s | 0.001548 s | 646,120 rows/s | SQLite 1.01x |

##### Analytics

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Columnar extraction vs SQLite row transposition | 0.006728 s | 1,486,414 rows/s | 0.023186 s | 431,302 rows/s | Nemo 3.45x |
| Scalar aggregates | 0.001185 s | 844 queries/s | 0.004616 s | 217 queries/s | Nemo 3.89x |
| GROUP BY + aggregates | 0.006597 s | 152 queries/s | 0.008211 s | 122 queries/s | Nemo 1.24x |
| DISTINCT regions | 0.004676 s | 214 queries/s | 0.001089 s | 919 queries/s | SQLite 4.29x |
| CTE + filtered scan | 0.020449 s | 244,513 rows/s | 0.012847 s | 389,199 rows/s | SQLite 1.59x |

##### Functions

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| JSON extraction + math functions | 0.712398 s | 14,037 rows/s | 0.043919 s | 227,690 rows/s | SQLite 16.22x |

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
| Bulk transactional batch insert (batched executemany) | 0.071716 s | 278,879 rows/s | 0.094140 s | 212,449 rows/s | Nemo 1.31x |
| One-by-one prepared inserts (one transaction) | 0.610363 s | 32,767 rows/s | 0.169356 s | 118,094 rows/s | SQLite 3.60x |
| UPDATE matching rows | 0.146324 s | 17,085 rows/s | 0.040411 s | 61,864 rows/s | SQLite 3.62x |
| DELETE matching rows | 0.128385 s | 19,473 rows/s | 0.007913 s | 315,944 rows/s | SQLite 16.22x |

##### Concurrency

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Parallel prepared inserts (4 writers) | 0.469554 s | 42,594 rows/s | 0.249601 s | 80,128 rows/s | SQLite 1.88x |

##### Reads

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Projected-column scan | 0.028866 s | 692,852 rows/s | 0.050496 s | 396,072 rows/s | Nemo 1.75x |
| Full-row ordered scan | 0.060493 s | 330,616 rows/s | 0.072669 s | 275,222 rows/s | Nemo 1.20x |
| Primary-key range scan | 0.000066 s | 3,025,722 rows/s | 0.000513 s | 390,244 rows/s | Nemo 7.75x |
| Selective predicate + limit | 0.000094 s | 10,661 queries/s | 0.000227 s | 4,411 queries/s | Nemo 2.42x |
| NULL predicate | 0.006854 s | 146 queries/s | 0.008661 s | 115 queries/s | Nemo 1.26x |
| Ordered pagination | 0.000067 s | 14,881 queries/s | 0.000065 s | 15,432 queries/s | SQLite 1.04x |

##### Indexes

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Primary-key point lookups | 0.014515 s | 6,889 queries/s | 0.002514 s | 39,776 queries/s | SQLite 5.77x |
| Secondary-index build | 0.474182 s | 2 operations/s | 0.010579 s | 95 operations/s | SQLite 44.82x |
| Secondary-index equality lookup | 0.005882 s | 425,040 rows/s | 0.004885 s | 511,802 rows/s | SQLite 1.20x |

##### Relational

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| INNER JOIN | 0.001508 s | 663,218 rows/s | 0.001457 s | 686,483 rows/s | SQLite 1.04x |
| LEFT JOIN with unmatched rows | 0.001415 s | 706,514 rows/s | 0.001456 s | 686,625 rows/s | Nemo 1.03x |

##### Analytics

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| Columnar extraction vs SQLite row transposition | 0.008960 s | 2,232,193 rows/s | 0.039469 s | 506,723 rows/s | Nemo 4.41x |
| Scalar aggregates | 0.002076 s | 482 queries/s | 0.006146 s | 163 queries/s | Nemo 2.96x |
| GROUP BY + aggregates | 0.009005 s | 111 queries/s | 0.011502 s | 87 queries/s | Nemo 1.28x |
| DISTINCT regions | 0.004917 s | 203 queries/s | 0.002395 s | 418 queries/s | SQLite 2.05x |
| CTE + filtered scan | 0.021856 s | 457,551 rows/s | 0.012920 s | 773,982 rows/s | SQLite 1.69x |

##### Functions

| Workload | Nemo time | Nemo throughput | SQLite time | SQLite throughput | Faster |
| --- | ---: | ---: | ---: | ---: | --- |
| JSON extraction + math functions | 0.520610 s | 38,417 rows/s | 0.028218 s | 708,767 rows/s | SQLite 18.45x |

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
| All-type insert | 0.0857 s | 11,669 rows/s |
| All-type round-trip scan | 0.0051 s | 197,550 rows/s |
| Columnar extraction (2 columns) | 0.0002 s | 5,005,008 rows/s |
| ANALYZE | 0.0440 s | 23 operations/s |

This is a Nemo-only coverage/performance run; it does not imply that SQLite supports Nemo-specific types or APIs.

### SQL built-in functions



- Each function was executed 5 times; a valid single-scalar result is required per call.
- Function catalog follows [`docs/sql_functions.md`](./sql_functions.md).

#### Results

| Category | Expression | Total elapsed | Calls/s | Status |
| --- | --- | ---: | ---: | --- |
| JSON | `json_extract('{"user":{"id":7}}', '$.user.id')` | 0.000169 s | 29,586 | PASS |
| JSON | `json_value('{"status":"active"}', '$.status')` | 0.000472 s | 10,595 | PASS |
| JSON | `json_get_text('{"code":"A7"}', '$.code')` | 0.000070 s | 71,531 | PASS |
| JSON | `json_get_int('{"age":31}', '$.age')` | 0.000062 s | 80,906 | PASS |
| JSON | `json_get_float('{"score":8.25}', '$.score')` | 0.000080 s | 62,657 | PASS |
| JSON | `json_get_bool('{"verified":true}', '$.verified')` | 0.000082 s | 60,680 | PASS |
| JSON | `json_get_json('{"config":{"enabled":true}}', '$.config')` | 0.000093 s | 53,591 | PASS |
| JSON | `json_exists('{"token":"x"}', '$.token')` | 0.000068 s | 73,964 | PASS |
| JSON | `json_keys('{"a":1,"b":2}')` | 0.000063 s | 79,491 | PASS |
| JSON | `json_values('{"a":1,"b":2}')` | 0.000057 s | 88,183 | PASS |
| JSON | `json_length('[1,2,3]')` | 0.000047 s | 105,485 | PASS |
| JSON | `json_typeof('{"x":1}')` | 0.000046 s | 109,649 | PASS |
| JSON | `json_valid('{"valid":true}')` | 0.000070 s | 71,429 | PASS |
| JSON | `json_contains('{"role":"admin"}', 'admin')` | 0.000073 s | 68,870 | PASS |
| JSON | `json_set('{"a":1}', '$.b', 2)` | 0.000064 s | 77,882 | PASS |
| JSON | `json_insert('{"a":1}', '$.b', 2)` | 0.000067 s | 75,075 | PASS |
| JSON | `json_remove('{"a":1,"b":2}', '$.b')` | 0.000077 s | 65,274 | PASS |
| JSON | `json_merge('{"a":1}', '{"b":2}')` | 0.000066 s | 76,219 | PASS |
| JSON | `json_pretty('{"a":1}')` | 0.000047 s | 105,708 | PASS |
| JSON | `json_quote('hello')` | 0.000043 s | 115,473 | PASS |
| JSON | `json_unquote('"hello"')` | 0.000051 s | 99,010 | PASS |
| JSONB | `jsonb_extract('{"id":7}', '$.id')` | 0.000062 s | 80,386 | PASS |
| JSONB | `jsonb_value('{"id":7}', '$.id')` | 0.000057 s | 87,108 | PASS |
| JSONB | `jsonb_contains('{"role":"vip"}', 'vip')` | 0.000069 s | 72,886 | PASS |
| JSONB | `jsonb_set('{"level":1}', '$.level', 2)` | 0.000071 s | 70,126 | PASS |
| JSONB | `jsonb_merge('{"a":1}', '{"b":2}')` | 0.000065 s | 77,280 | PASS |
| ARRAY | `array_length('[1,2,3]')` | 0.000063 s | 79,114 | PASS |
| ARRAY | `array_cardinality('[1,2,3]')` | 0.000061 s | 82,508 | PASS |
| ARRAY | `array_dims('[1,2,3]')` | 0.000055 s | 91,575 | PASS |
| ARRAY | `array_ndims('[1,2,3]')` | 0.000056 s | 90,090 | PASS |
| ARRAY | `array_lower('[1,2,3]')` | 0.000064 s | 78,003 | PASS |
| ARRAY | `array_upper('[1,2,3]')` | 0.000075 s | 66,667 | PASS |
| ARRAY | `array_is_empty('[]')` | 0.000065 s | 76,687 | PASS |
| ARRAY | `array_get('[4,5,6]', 2)` | 0.000066 s | 76,219 | PASS |
| ARRAY | `array_first('[4,5,6]')` | 0.000058 s | 86,655 | PASS |
| ARRAY | `array_last('[4,5,6]')` | 0.000055 s | 91,075 | PASS |
| ARRAY | `array_slice('[1,2,3,4]', 2, 3)` | 0.000070 s | 71,023 | PASS |
| ARRAY | `array_append('[1,2]', 3)` | 0.000057 s | 87,260 | PASS |
| ARRAY | `array_prepend(0, '[1,2]')` | 0.000057 s | 87,260 | PASS |
| ARRAY | `array_concat('[1,2]', '[3,4]')` | 0.000069 s | 71,943 | PASS |
| ARRAY | `array_remove('[1,2,2]', 2)` | 0.000058 s | 85,616 | PASS |
| ARRAY | `array_replace('[1,2,2]', 2, 3)` | 0.000063 s | 79,239 | PASS |
| ARRAY | `array_position('[4,5,6]', 5)` | 0.000060 s | 83,056 | PASS |
| ARRAY | `array_contains('[4,5,6]', 5)` | 0.000058 s | 86,956 | PASS |
| ARRAY | `array_distinct('[1,2,2]')` | 0.000056 s | 90,090 | PASS |
| ARRAY | `array_sort('[3,1,2]')` | 0.000051 s | 97,466 | PASS |
| ARRAY | `array_reverse('[1,2,3]')` | 0.000050 s | 99,206 | PASS |
| ARRAY | `array_sum('[1,2,3]')` | 0.000049 s | 103,093 | PASS |
| ARRAY | `array_avg('[1,2,3]')` | 0.000045 s | 109,890 | PASS |
| ARRAY | `array_min('[1,2,3]')` | 0.000047 s | 107,527 | PASS |
| ARRAY | `array_max('[1,2,3]')` | 0.000046 s | 109,171 | PASS |
| ARRAY | `array_to_string('[1,2,3]', ',')` | 0.000059 s | 84,459 | PASS |
| ARRAY | `string_to_array('a,b,c', ',')` | 0.000056 s | 88,968 | PASS |
| ARRAY | `array_to_json('[1,2,3]')` | 0.000049 s | 101,420 | PASS |
| ARRAY | `json_to_array('[1,2,3]')` | 0.000050 s | 101,010 | PASS |
| DICT | `dict_get('{"role":"admin"}', 'role')` | 0.000092 s | 54,289 | PASS |
| DICT | `dict_get_or('{"a":1}', 'missing', 'n/a')` | 0.000069 s | 72,359 | PASS |
| DICT | `dict_has_key('{"status":"ok"}', 'status')` | 0.000070 s | 71,633 | PASS |
| DICT | `dict_keys('{"a":1,"b":2}')` | 0.000057 s | 88,183 | PASS |
| DICT | `dict_values('{"a":1,"b":2}')` | 0.000065 s | 76,687 | PASS |
| DICT | `dict_size('{"a":1,"b":2}')` | 0.000053 s | 94,697 | PASS |
| DICT | `dict_is_empty('{}')` | 0.000044 s | 114,417 | PASS |
| DICT | `dict_set('{"a":1}', 'b', 2)` | 0.000057 s | 87,108 | PASS |
| DICT | `dict_remove('{"a":1,"b":2}', 'b')` | 0.000062 s | 81,037 | PASS |
| DICT | `dict_merge('{"a":1}', '{"b":2}')` | 0.000062 s | 80,515 | PASS |
| DICT | `dict_to_json('{"a":1}')` | 0.000048 s | 104,822 | PASS |
| DICT | `json_to_dict('{"a":1}')` | 0.000046 s | 108,460 | PASS |
| STRING | `upper('nemo')` | 0.000037 s | 135,870 | PASS |
| STRING | `lower('NEMO')` | 0.000035 s | 143,267 | PASS |
| STRING | `length('nemo')` | 0.000036 s | 138,121 | PASS |
| STRING | `octet_length('nemo')` | 0.000044 s | 114,156 | PASS |
| STRING | `concat('ne', 'mo')` | 0.000042 s | 118,484 | PASS |
| STRING | `concat_ws('-', 'a', 'b')` | 0.000049 s | 102,041 | PASS |
| STRING | `substring('nemo-db', 1, 4)` | 0.000053 s | 94,697 | PASS |
| STRING | `substr('nemo-db', 1, 4)` | 0.000049 s | 102,459 | PASS |
| STRING | `trim('  nemo  ')` | 0.000041 s | 122,250 | PASS |
| STRING | `ltrim('  nemo')` | 0.000039 s | 129,533 | PASS |
| STRING | `rtrim('nemo  ')` | 0.000045 s | 112,108 | PASS |
| STRING | `replace('nemo-db', 'db', 'sql')` | 0.000058 s | 86,806 | PASS |
| STRING | `position('db', 'nemo-db')` | 0.000050 s | 100,604 | PASS |
| STRING | `split_part('a/b/c', '/', 2)` | 0.000053 s | 94,340 | PASS |
| STRING | `starts_with('nemo-db', 'nemo')` | 0.000055 s | 90,580 | PASS |
| STRING | `ends_with('nemo-db', 'db')` | 0.000052 s | 95,603 | PASS |
| STRING | `contains('nemo database', 'data')` | 0.000061 s | 82,508 | PASS |
| STRING | `repeat('na', 2)` | 0.000040 s | 124,688 | PASS |
| STRING | `reverse('nemo')` | 0.000038 s | 131,579 | PASS |
| STRING | `lpad('42', 5, '0')` | 0.000044 s | 113,122 | PASS |
| STRING | `rpad('db', 5, '.')` | 0.000042 s | 117,647 | PASS |
| MATH | `abs(-123.45)` | 0.000048 s | 105,042 | PASS |
| MATH | `round(3.14159, 2)` | 0.000050 s | 99,404 | PASS |
| MATH | `floor(14.8)` | 0.000038 s | 131,234 | PASS |
| MATH | `ceil(14.2)` | 0.000037 s | 135,869 | PASS |
| MATH | `trunc(14.89, 1)` | 0.000044 s | 114,679 | PASS |
| MATH | `mod(10, 3)` | 0.000034 s | 147,929 | PASS |
| MATH | `power(2, 10)` | 0.000037 s | 134,048 | PASS |
| MATH | `sqrt(16)` | 0.000031 s | 162,867 | PASS |
| MATH | `sign(-42)` | 0.000032 s | 153,847 | PASS |
| MATH | `greatest(10, 99, 45)` | 0.000049 s | 102,249 | PASS |
| MATH | `least(10, 99, 45)` | 0.000045 s | 111,359 | PASS |
| RANGE | `range(10, 20)` | 0.000043 s | 115,473 | PASS |
| RANGE | `range_lower('[10, 50)')` | 0.000059 s | 84,746 | PASS |
| RANGE | `range_upper('[10, 50)')` | 0.000050 s | 100,604 | PASS |
| RANGE | `range_contains('[1, 100)', 50)` | 0.000067 s | 74,516 | PASS |
| TEMPORAL | `current_date()` | 0.000402 s | 12,432 | PASS |
| TEMPORAL | `current_time()` | 0.000054 s | 92,081 | PASS |
| TEMPORAL | `current_timestamp()` | 0.000066 s | 75,529 | PASS |
| TEMPORAL | `now()` | 0.000047 s | 106,838 | PASS |
| TEMPORAL | `extract('year', '2026-01-01T00:00:00Z')` | 0.000074 s | 67,476 | PASS |
| TEMPORAL | `date_part('month', '2026-01-01T00:00:00Z')` | 0.000072 s | 69,638 | PASS |
| BINARY/UUID | `hex_encode('nemo')` | 0.000054 s | 92,593 | PASS |
| BINARY/UUID | `hex_decode('6e656d6f')` | 0.000048 s | 104,603 | PASS |
| BINARY/UUID | `base64_encode('hello')` | 0.000048 s | 105,263 | PASS |
| BINARY/UUID | `base64_decode('aGVsbG8=')` | 0.000052 s | 96,525 | PASS |
| BINARY/UUID | `uuid_generate()` | 0.000069 s | 72,464 | PASS |
| BINARY/UUID | `uuid_to_string('a0eebc99-9c0b-4ef8-bb6d-000000000001')` | 0.000099 s | 50,710 | PASS |
| BINARY/UUID | `uuid_parse('a0eebc99-9c0b-4ef8-bb6d-000000000001')` | 0.000092 s | 54,230 | PASS |
| BITWISE | `bit_length('110100')` | 0.000044 s | 112,867 | PASS |
| BITWISE | `bit_count('110100')` | 0.000043 s | 116,822 | PASS |
| BITWISE | `bit_and('1100', '1010')` | 0.000048 s | 104,167 | PASS |
| BITWISE | `bit_or('1100', '1010')` | 0.000047 s | 106,837 | PASS |
| BITWISE | `bit_xor('1100', '1010')` | 0.000047 s | 105,708 | PASS |
| BITWISE | `bit_not('1100')` | 0.000044 s | 113,122 | PASS |
| NETWORK | `host('192.168.1.10/24')` | 0.000052 s | 97,087 | PASS |
| NETWORK | `netmask('10.0.0.0/24')` | 0.000049 s | 101,420 | PASS |
| NETWORK | `is_ipv4('192.168.1.1')` | 0.000047 s | 107,527 | PASS |
| NETWORK | `is_ipv6('2001:db8::1')` | 0.000046 s | 109,170 | PASS |
| SEQUENCE | `nextval('benchmark_sequence')` | 0.000057 s | 87,566 | PASS |
| SEQUENCE | `currval('benchmark_sequence')` | 0.000053 s | 93,633 | PASS |
| SEQUENCE | `nextval_range('benchmark_sequence', 10)` | 0.000068 s | 73,099 | PASS |
| CONDITIONAL/TYPE | `coalesce(NULL, 7)` | 0.000052 s | 95,785 | PASS |
| CONDITIONAL/TYPE | `ifnull(NULL, 7)` | 0.000038 s | 129,870 | PASS |
| CONDITIONAL/TYPE | `nullif(7, 7)` | 0.000035 s | 142,450 | PASS |
| CONDITIONAL/TYPE | `isnull(NULL)` | 0.000034 s | 147,930 | PASS |
| CONDITIONAL/TYPE | `typeof(7)` | 0.000039 s | 126,903 | PASS |
| CONDITIONAL/TYPE | `cast('123' AS INTEGER)` | 0.000040 s | 125,628 | PASS |
| CONDITIONAL/TYPE | `try_cast('invalid' AS INTEGER)` | 0.000049 s | 101,215 | PASS |

#### Summary

- Functions tested: 136
- Passed: 136
- Failed: 0

### SQL features and connectors



- Every operation validates its result or return shape before it is included.

#### Measured results

| Feature/API | Elapsed |
| --- | ---: |
| Secondary index creation | 0.001629 s |
| Indexed lookup | 0.000090 s |
| JOIN | 0.000173 s |
| CTE + aggregate | 0.000057 s |
| Window ranking | 0.000030 s |
| DISTINCT | 0.000017 s |
| UNION ALL | 0.000030 s |
| Prepared statement batch | 0.006008 s |
| Savepoint rollback | 0.001366 s |
| UPSERT + RETURNING | 0.000054 s |
| Columnar extraction | 0.000017 s |
| EXPLAIN | 0.000012 s |
| ANALYZE | 0.000391 s |
| Atomic ID range allocation | 0.000008 s |
| FIFO/LIFO queue pop | 0.000012 s |
| Pooled connection query | 0.000019 s |
| Async connector query | 0.011006 s |
| TRUNCATE + count | 0.000031 s |
| Flush + checkpoint | 0.043191 s |

### Speed guard



#### Run configuration

- Rows: 10,000; batch size: 1,000; point lookups: 1,000; query iterations: 10.

#### Measured results

| Workload | Elapsed / operation | Throughput |
| --- | ---: | ---: |
| Bulk ingestion | 0.0114 s | 876,440 rows/s |
| Primary-key lookups | 0.0333 s | 29,997 queries/s |
| Atomic FIFO pop | 0.0002 s | 15,566,619 rows/s |
| Plain scan latency (1.00x scan) | 0.0060 s | 166 queries/s |
| GROUP BY + aggregates latency (0.38x scan) | 0.0023 s | 433 queries/s |
| LEFT JOIN latency (0.56x scan) | 0.0034 s | 296 queries/s |
| UNION latency (0.02x scan) | 0.0001 s | 10,517 queries/s |

Timings are observations from this run, not guaranteed thresholds.

### Suite status

- Nemo vs SQLite: PASS
- 20,000-row comparison scenario: PASS
- Datatype and API coverage: PASS
- SQL built-in functions: PASS
- SQL features and connectors: PASS
- Speed guard: PASS
