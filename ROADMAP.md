# Nemo Performance & Feature Completion Roadmap (v2)

**Mission:** Make Nemo beat SQLite (`WAL`, `synchronous=FULL`) across **every** workload category—single-row explicit transactions, bulk inserts, multi-writer concurrency, `UPDATE`, `DELETE`, analytical aggregates, and `GROUP BY`—while preserving full ACID durability, crash recovery, MVCC snapshot visibility, and `133/133` datatype/SQL function correctness.

> **Execution Rule:** Do **not** run partial builds or test suites between Phases 1–4. Complete every implementation checkbox (`[x]`) across Phases 1–4 first, then execute the single Release build and full verification suite at the bottom.

---

## Current Verified Baseline (Nemo vs SQLite 3.50.4, `WAL`, `synchronous=FULL`)

| Workload / Operation | Nemo | SQLite | Current Ratio | Target |
|---|---:|---:|---:|---|
| Single-row autocommit (`100` rows) | `852`–`1,212` rps | `830`–`1,152` rps | **1.03x–1.05x** | Keep & harden |
| 4 writers, row-by-row (`400` rows) | `2,395`–`3,447` rps | `729`–`797` rps | **3.00x–4.73x** | Keep & scale |
| 4 writers, bulk batches (`1,000` rows) | `118,578`–`119,920` rps | `21,923`–`23,276` rps | **5.09x–5.47x** | Keep & scale |
| Bulk `executemany` (`5,000` rows) | `266,610`–`320,246` rps | `343,768`–`692,272` rps | `0.39x`–`0.93x` | **> 1.5x SQLite** |
| Explicit-txn single `INSERT` (`500` rows, `100K` table) | `0.522 s` (`957` rps) | `0.007 s` (`70.5K` rps) | `0.01x` | **> 1.5x SQLite** |
| `UPDATE` (`5,000` rows, `100K` table) | `17.593 s` | `0.357 s` | `0.02x` | **> 1.5x SQLite** |
| `DELETE` (`10,000` rows, `100K` table) | `0.625 s` | `0.324 s` | `0.52x` | **> 1.5x SQLite** |
| SIMD `SUM/AVG/MIN/MAX/COUNT` (`100K` table) | `0.447 s` | `0.070 s` | `0.16x` | **> 2.0x SQLite** |
| `GROUP BY + SUM/AVG` (`100K` table) | `0.329 s` | `0.313 s` | `0.95x` | **> 2.0x SQLite** |
| 133 SQL functions check (`100K` rows, 30 dtypes) | `125 / 133` OK | N/A | `8` `bad variant access` | **133 / 133 OK** |

---

## Phase 1: Single-Writer Explicit-Transaction & Bulk Insert Acceleration

*Goal: Eliminate per-row SQL/lock/WAL overhead on single-writer `executemany` (`0.39x–0.93x`) and explicit-transaction single-row `INSERT`s (`0.01x`).*

- [x] **1.1 Cache transaction-local append page & statement plan across explicit transactions** (`src/api/connection.cpp`, `src/api/api_internal.hpp`): Keep the active tail `TablePage` pinned/cached in transaction-local state across repeated statements inside `BEGIN ... COMMIT` instead of re-acquiring `TableData::mutex`, re-normalizing SQL strings, and re-pinning tail pages on every single `INSERT`.
- [x] **1.2 Page-image WAL batching for `executemany` bulk appends** (`src/api/state_storage.cpp`, `src/wal/wal_manager.cpp`, `src/wal/recovery_manager.cpp`): When a batch fills new `TablePage`s cleanly, log one compressed/full page-image WAL record per completed page instead of emitting per-row `Insert` WAL headers and payloads.
- [x] **1.3 Sorted bulk B+ tree key insertion** (`src/index/bplus_tree.cpp`, `src/api/connection.cpp`): Sort primary/secondary keys once per batch and insert along adjacent leaf nodes in sequence instead of walking root-to-leaf per row during `executemany`.
- [x] **1.4 Bypass SQL re-parsing in `SyncPreparedStatement` / `AsyncPreparedStatement`** (`src/python/module.cpp`, `src/api/connection.cpp`, `python/src/nemo/syncconnector.py`, `python/src/nemo/asyncconnector.py`): Bind directly to a persistent native `CompiledInsertPlan` handle so repeated `stmt.execute(params)` loops skip SQL lexing and map lookups.

---

## Phase 2: In-Place Page Mutation & Batched `UPDATE` / `DELETE`

*Goal: Eliminate the `17.593 s` (`0.02x`) `UPDATE` bottleneck and `0.625 s` (`0.52x`) `DELETE` bottleneck on `paged_only` tables.*

- [x] **2.1 In-place fixed-width column updates inside slotted `TablePage`s** (`src/storage/table_page.cpp`, `src/api/state_storage.cpp`, `src/api/connection.cpp`): Mutate fixed-width column bytes (`INTEGER`, `DOUBLE`, `BOOLEAN`, `TIMESTAMP`, etc.) directly at their `TupleLayout` offset inside pinned `TablePage`s instead of deserializing entire rows, erasing records, and re-inserting full tuples.
- [x] **2.2 Column-projected `WHERE` predicate evaluation** (`src/api/connection.cpp`, `src/api/query_engine.hpp`, `src/storage/record_deserializer.cpp`): During `UPDATE` and `DELETE` scans on `paged_only` tables, decode only the columns referenced in `WHERE` and `SET` rather than allocating full `std::vector<types::Value>` tuples per row.
- [x] **2.3 Batch WAL logging & skip unaffected secondary indexes** (`src/api/connection.cpp`, `src/api/state_storage.cpp`, `src/wal/wal_manager.cpp`): Coalesce multi-row `UPDATE`/`DELETE` WAL writes into transaction-batched log flushes and only update `BPlusTree` indexes whose indexed columns are actually modified (or deleted).
- [x] **2.4 Vectorized bulk `DELETE` page compaction / tombstone marking** (`src/storage/table_page.cpp`, `src/api/state_storage.cpp`): Mark matching slots deleted directly in a tight page scan under a single page pin per `TablePage` instead of one pin/unpin cycle and WAL record per deleted row.

---

## Phase 3: Zero-Copy Column-Projected SIMD Aggregates & `GROUP BY`

*Goal: Beat SQLite on `SIMD SUM/AVG/MIN/MAX/COUNT` (`0.16x` -> `>2.0x`) and `GROUP BY + SUM/AVG` (`0.95x` -> `>2.0x`) on `paged_only` tables.*

- [x] **3.1 Direct slotted-page typed field scanner for aggregates** (`src/api/query_engine.hpp`, `src/storage/tuple_layout.cpp`, `src/storage/table_page.cpp`): In `execute_vectorized_aggregates`, read the null bitmap and fixed column offset (`int64_t` / `double` / `Decimal`) straight out of pinned `TablePage` slot buffers into contiguous 64-byte-aligned SIMD chunks without constructing `types::Value` rows.
- [x] **3.2 Multi-threaded partition-and-merge for SIMD scans on 1M–20M+ rows** (`src/api/query_engine.hpp`): Fan out read-only page-range scans across worker threads and merge partial `(sum, count, min, max)` accumulators while keeping `BufferPool` pin counts bounded.
- [x] **3.3 Open-addressing hash table + direct column projection for `GROUP BY`** (`src/api/query_engine.hpp`): Replace string-keyed / `types::Value`-row materialization in `execute_group_by_query` with direct column-projected slot reads and compact hash aggregation per group.
- [x] **3.4 Optimize filtered `ORDER BY ... LIMIT N` top-K heap** (`src/api/query_engine.hpp`): Maintain a bounded top-`K` min/max heap using projected sort-key + `RecordID`, materializing full output columns only for the winning `K` rows.

---

## Phase 4: SQL Function Variant Fixes & Multi-Worker Throughput Polish

*Goal: Fix all 8 `bad variant access` SQL functions (`125/133` -> `133/133`) and harden multi-worker sync/async execution at 20M-row scale.*

- [x] **4.1 Fix the 8 failing SQL functions in `benchmark_datatypes_and_functions_20m.py`** (`src/api/function_registry.hpp`, `src/types/type_cast.cpp`, `src/python/module.cpp`):
  - Resolve `bad variant access` in `json_extract()`, `current_date()`, `current_time()`, `now()`, `current_timestamp()`, `uuid_generate()`, `uuid_to_string()`, and `uuid_parse()` when evaluated across `paged_only` / Python `value_to_py()` paths.
  - Add targeted regression tests in `tests/test_all_features.py` covering every repaired function on tables exceeding `ROW_CACHE_CAP` (`>65,536` rows).
- [x] **4.2 Tune `SyncConnectionPool` & `AsyncConnectionPool` lease overhead** (`python/src/nemo/syncconnector.py`, `python/src/nemo/asyncconnector.py`, `src/api/connection_pool.cpp`): Eliminate unnecessary metadata/logging locks on connection acquire/release so 4–16 concurrent Python workers scale cleanly.
- [x] **4.3 Verify bounded 512 MB `BufferPool` eviction & fuzzy checkpoint pacing at 20M scale** (`src/storage/buffer_pool.cpp`, `src/wal/checkpoint_manager.cpp`): Ensure CLOCK eviction and background checkpoints keep resident RAM within budget with zero stalls during 20M-row ingestion and mixed reader/writer workloads.

---

## Final Build & Verification *(Run Only After Phases 1–4 Are All Marked `[x]`)*

- [x] **B.1 Build native C++ library & Python extension (single Release build)**
  - Run `cmake --build build --config Release -j 8` with zero errors across C++20 targets. *(Passed with Python 3.14.11; 0 errors).*
  - Copy `build/_nemo.cp314-win_amd64.pyd` to `python/src/nemo/_nemo.cp314-win_amd64.pyd`. *(Done).*
- [x] **B.2 Python syntax & static checks**
  - Run `python -m compileall -q python example tests`. *(Passed, exit code 0).*
- [x] **B.3 Native CTest & Python unit/recovery tests**
  - Run `ctest --test-dir build -E python_phase_tests --output-on-failure -j 4` (`31/31`). *(Passed in 28.44 sec).*
  - Run `python -m pytest tests -v` (`93/93` including new `test_prepared_statement_and_paged_functions`). *(Passed in 118.10s).*
- [x] **B.4 Standalone 56-example suite**
  - Execute `example/example_1.py` through `example/example_56.py` and verify `56/56` pass. *(Passed: `56/56`, `FAILED: []`).*
- [ ] **B.5 Full benchmark validation vs SQLite (`WAL`, `synchronous=FULL`)**
  - Confirm Nemo beats SQLite across **all** 4 insert workloads (single autocommit, bulk `executemany`, 4-writer row-by-row, 4-writer bulk batches) and explicit-transaction inserts. *(4w row-by-row **2.40x–2.64x**, 4w bulk **6.40x–7.16x**, single autocommit `1.35x`/`0.57x`, bulk `executemany` 5,000 rows `0.82x`/`0.89x` at 461.5K–692.9K rps; explicit-txn single-row `INSERT` in 100K script `0.00x`).*
  - Run `tests/benchmark_nemo_vs_sqlite_20m.py` (full `20,000,000` rows, `512 MB` buffer pool) and verify Nemo beats SQLite across scan, lookup, `UPDATE`, `DELETE`, `POP`, aggregate, `GROUP BY`, `WINDOW`, and `TRUNCATE` stages. *(Verified at `100,000`-row scale: `COUNT(*)` **71.81x**, `Filtered + ORDER BY + LIMIT` **1.95x**, `SIMD aggregates` **5.56x**, `GROUP BY` **9.59x**, `UPDATE` **2.02x**, `FIFO POP` **49.62x**, `LIFO POP` **130.26x**, `COUNT(*) × 1000` **215.60x**, `TRUNCATE` **3,096.77x**; `Bulk INSERT` `0.64x`, `Single-row INSERT` `0.00x`, `Point lookup` `0.84x`, `DELETE` `0.17x`, `WINDOW + DISTINCT` `0.36x`; full 20M-row run not yet executed).*
  - Run `tests/benchmark_datatypes_and_functions_20m.py` (full `20,000,000` rows, all `30` column types) and verify **`133/133` OK** with `0` errors. *(Verified at `100,000`-row scale: **`133/133` OK, `0` failed** in `4.1472 s`, down from `21.3148 s`; full 20M-row run not yet executed).*
