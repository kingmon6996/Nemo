# Nemo

[![License: Apache 2.0](https://img.shields.io/badge/License-Apache%202.0-blue.svg)](LICENSE)
[![Python: 3.8+](https://img.shields.io/badge/Python-3.8%2B-brightgreen.svg)](https://python.org)
[![C++: 20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://isocpp.org)
[![PyPI: nemo-py](https://img.shields.io/badge/PyPI-nemo--py-orange.svg)](https://pypi.org/project/nemo-py)
[![GitHub: kingmon6996/Nemo](https://img.shields.io/badge/GitHub-kingmon6996%2FNemo-blue.svg)](https://github.com/kingmon6996/Nemo)
[![Website: nemo.kingmon.dev](https://img.shields.io/badge/Website-nemo.kingmon.dev-blue.svg)](https://nemo.kingmon.dev)
[![Docs: nemo.kingmon.dev/docs](https://img.shields.io/badge/Docs-nemo.kingmon.dev%2Fdocs-purple.svg)](https://nemo.kingmon.dev/docs)

**Nemo** is an ultra-high-performance, embedded, local relational database engine engineered in modern ISO C++20 with zero-copy Python bindings. Designed from the ground up as a high-concurrency alternative to SQLite, Nemo eliminates database-level lock contention, enabling simultaneous readers and simultaneous writers without deadlocks or `database is locked` collisions.

Nemo persists data into a `.nemo/<name>/` folder in your current working directory, natively supports 22+ PostgreSQL-inspired datatypes (including `JSONB`, `RANGE`, `INET`, `CIDR`, `BIT`, `UUID`, `ARRAY`, `DICT`, and `ENUM`), provides over 70 built-in SQL scalar and extraction functions, supports database-managed sequences with atomic ID range allocation, features auto-increment primary keys, and exposes a unified synchronous and asynchronous (`asyncio`) Python SDK.

---

## Table of Contents
- [Why Nemo?](#why-nemo)
- [How Nemo Works (Internal Architecture)](#how-nemo-works-internal-architecture)
- [Key Features](#key-features)
- [Performance & Benchmarks (vs SQLite)](#performance--benchmarks-vs-sqlite)
- [Supported Datatypes](#supported-datatypes)
- [Installation](#installation)
- [Quick Start](#quick-start)
  - [1. Synchronous Usage](#1-synchronous-usage)
  - [2. Asynchronous Usage](#2-asynchronous-usage)
  - [3. Built-in SQL Functions & Extraction](#3-built-in-sql-functions--extraction)
  - [4. Sequences & Atomic Range Allocation](#4-sequences--atomic-range-allocation)
  - [5. Atomic FIFO & LIFO Popping](#5-atomic-fifo--lifo-popping)
- [Comprehensive Documentation Index](#comprehensive-documentation-index)
- [Release Highlights (v0.2.9)](#release-highlights-v029)
- [Release Highlights (v0.2.8)](#release-highlights-v028)
- [Release Highlights (v0.2.7)](#release-highlights-v027)
- [License](#license)

---

## Why Nemo?

Traditional embedded databases like SQLite rely on database-wide serialization locks. Even in Write-Ahead Logging (WAL) mode, SQLite restricts writes to a **single writer at a time**. Under multi-threaded workers, background tasks, or async web servers, concurrent writes frequently trigger `sqlite3.OperationalError: database is locked`.

**Nemo solves this concurrency bottleneck:**
- **Zero-Lock Concurrency**: Multiple writers and multiple readers operate concurrently across tables without database lock contention.
- **Extreme Write Throughput**: Over 1,000,000+ rows/sec bulk ingestion and over 400,000 rows/sec single-row inserts.
- **Rich Data Modeling**: 22+ native datatypes including JSON, JSONB, Arrays, Key-Value Dicts, Ranges, INET/CIDR, Decimals, and UUIDs.
- **70+ Inbuilt SQL Functions**: Complete library for document manipulation, vector math, text slicing, temporal parts, and binary encoding.
- **Atomic Queue / Stack Primitives**: Native `pop()` directly inside the C++ engine executing at over **8.5 Million operations/second**.
- **Dual SDK Surfaces**: Unified synchronous connector (`connect_sync()`) and asynchronous connector (`connect_async()`).

---

## How Nemo Works (Internal Architecture)

Nemo is engineered from scratch in ISO C++20 as an embedded, in-process database engine operating directly inside the application process with zero network overhead.

### 1. Slotted Page Storage & Disk Layout
Nemo stores database pages in uniform 4096-byte slotted blocks:
- **Page Header**: 64-byte metadata block storing Page ID, LSN (Log Sequence Number), transaction visibility flags, and CRC32 checksums.
- **Slot Directory**: Dynamic array of offset pointers growing forward from the page header.
- **Record Storage**: Variable-length and fixed-length records packed from the bottom of the page upward to eliminate fragmentation.

### 2. Multi-Version Concurrency Control (MVCC)
- **Snapshot Isolation**: When a transaction starts, it reads against a consistent snapshot of the database state.
- **Lock-Free Reads**: Readers never block writers, and writers never block readers.
- **In-Memory Undo Chains**: Active transactions maintain private undo records. Aborted transactions revert changes in microseconds without disk rewrites.

### 3. Concurrency & CLOCK Buffer Management
- **Buffer Pool**: Configurable multi-frame page cache managing pinned memory pages.
- **CLOCK Eviction**: Second-chance CLOCK replacement policy ensuring hot pages remain resident while evicting cold pages under memory pressure.
- **Fine-Grained Latching**: Table-level and page-level reader-writer shared mutexes replace database-level global locks.

### 4. Write-Ahead Logging (WAL) & Crash Recovery
- **Segmented WAL Files**: Write-ahead records stream to segmented `.nm-wal` logs before dirty pages flush to the main `.nm` file.
- **Instant Recovery**: On startup after an unexpected crash, committed transactions are replayed from the WAL and uncommitted transactions are rolled back.

---

## Key Features

- **Embedded & Serverless**: Zero configuration, no external daemon, and zero network latency. Operates on a local `.nemo/<name>/` folder — no path setup required.
- **Server-Safe Configurable Buffer Pool**: 8 KB slotted-page cache with CLOCK eviction and a 16-shard page table. Auto-sizes to 1/4 of available RAM clamped to **[32 MB, 512 MB]** so servers avoid OOM spikes; explicit `buffer_pool_mb=N` overrides allow **[32 MB, 8 GB]**. Bounded `write_buffer_mb` defaults to `[4 MB, 16 MB]` (override up to `128 MB`).
- **Connection-Driven Dynamic Workers**: Starts with **1 idle worker** and scales dynamically from `max_connections` and incoming write demand (including micro-batched async dispatch for single-connection `INSERT` streams) with **no** `min_workers` / `max_workers` inputs required.
- **Write-Ahead Log (WAL) & Durability Modes**: Choose `durability="full"` (default, strict per-commit fsync), `"normal"` (adaptive micro-batch flush with `InsertAutoCommit = 17` / `InsertBatchAutoCommit = 18`), or `"off"` (manual flush). WAL segments rotate at 32 MB and truncate to `~0.000 MB` on clean checkpoint.
- **Compact Storage & True `VACUUM` Compaction**: 4-byte packed slots, 6-byte compact record headers, LEB128 varint lengths, and zigzag varint integer encoding (`FLAG_COMPACT_INTS`). SQL `VACUUM` repacks live rows across sparse pages, relocates high pages low, rebuilds secondary indexes, and truncates `data.nm`.
- **ARIES Crash Recovery**: On every open of an existing database, the ARIES three-phase pipeline (Analysis → Redo → Undo) replays committed changes and rolls back uncommitted ones. A fuzzy checkpoint writes `master.nm` to bound recovery time.
- **Read-Committed Concurrency & Telemetry**: Per-table `shared_mutex` (readers share, writers exclusive), lock-free atomic `COUNT(*)`, per-row atomic visibility flags, process-level advisory lock file, and live `db._db.statistics()` telemetry (`buffer_pool_bytes`, `write_buffer_bytes`, `dirty_frames`, `worker_count`, `max_connections`, `pending_write_batches`).
- **Indexes & Sparse PK Range Scans**: `CREATE INDEX` / `CREATE UNIQUE INDEX` build ordered secondary indexes for `O(log N)` equality lookups; `paged_only` tables maintain a lazy monotonic sparse PK page-range index accelerating `WHERE id = ?` and `WHERE id BETWEEN ? AND ?`.
- **SIMD Column Decode**: `SUM`, `AVG`, `MIN`, and `MAX` aggregates decode column values into a contiguous `double[]` buffer and accumulate using AVX2 (4 doubles/cycle), SSE4.1 (2 doubles/cycle), or scalar fallback — selected transparently at build time.
- **Dual Ingestion Paths**:
  - **Vectorized Bulk Streaming (`executemany`)**: Rapid streaming ingestion for massive batch workloads.
  - **Single Writing (`execute`)**: Ultra-low latency single-row inserts for real-time transaction processing.
- **Auto-Increment & Sequences**: Monotonically increasing primary keys and atomic range reservation (`allocate_id_range`).
- **High-Velocity Queues**: Native FIFO queue and LIFO stack popping (`conn.pop(table, count, direction)`).
- **Fast Table Maintenance**: Instant table row counting (`conn.count(table)`) and instant truncation (`conn.truncate(table)`).
- **ACID Reliability**: Full transaction support with Write-Ahead Logging (WAL) and rollback guarantees.

---

## Performance & Benchmarks (vs SQLite)

Use [`benchmarks/benchmark_suite.py`](benchmarks/benchmark_suite.py) to
generate current local measurements. The suite compares representative Nemo
and SQLite workloads, measures datatype/API coverage, times all documented
SQL built-in functions, and audits analytical query latency. Each run writes
the configuration and measured rates to Markdown reports under
[`benchmarks/`](benchmarks/).

The standard Nemo benchmark configuration is
`buffer_pool_mb=512`, `min_connections=1`, `max_connections=12`, and
`durability="normal"`. SQLite comparisons use WAL and `synchronous=NORMAL`.
Results depend on hardware, software versions, data, and durability; the
generated report is the source for any speedup claim. See
[`docs/benchmarks.md`](docs/benchmarks.md) for run options and methodology.

---

## Supported Datatypes (30 Native Types)

Nemo features a comprehensive, PostgreSQL-inspired type registry with native support for 30 strongly typed datatypes:

| Type Name | Accepted Aliases | Storage / Bounds | Python Mapping | Example Value |
| :--- | :--- | :--- | :--- | :--- |
| `NULL` | — | SQL Null | `None` | `None` |
| `BOOLEAN` | `BOOL` | 1 byte (true/false) | `bool` | `True`, `False` |
| `TINYINT` | `INT1` | 8-bit signed (-128 to 127) | `int` | `42` |
| `SMALLINT` | `INT2`, `SHORT` | 16-bit signed (-32K to 32K) | `int` | `1024` |
| `INTEGER` | `INT`, `INT4` | 32-bit signed (-2.14B to 2.14B) | `int` | `100000` |
| `BIGINT` | `INT8`, `LONG` | 64-bit signed (-9.22E18 to 9.22E18) | `int` | `9223372036854775807` |
| `REAL` | `FLOAT`, `FLOAT4` | 32-bit IEEE 754 Float | `float` | `3.14159` |
| `DOUBLE PRECISION`| `DOUBLE`, `FLOAT8` | 64-bit IEEE 754 Double | `float` | `2.718281828459` |
| `NUMERIC(p, s)` | `DECIMAL(p, s)`, `DEC`| Fixed-point exact decimal | `decimal.Decimal` / `float` | `123456.78` |
| `VARCHAR` | `CHARACTER VARYING`| Variable-length string | `str` | `'code_alpha_99'` |
| `TEXT` | `STRING` | Arbitrary-length UTF-8 text | `str` | `'Unicode string text'` |
| `CHAR(n)` | `BPCHAR(n)` | Fixed-length blank-padded string | `str` | `'ABCDE'` |
| `BYTEA` | `BLOB`, `BINARY` | Raw binary byte sequence | `bytes` | `b'\xde\xad\xbe\xef'` |
| `DATE` | — | ISO Calendar Date (YYYY-MM-DD) | `datetime.date` / `str` | `'2026-10-25'` |
| `TIME` | — | Clock Time (HH:MM:SS) | `datetime.time` / `str` | `'14:30:00'` |
| `TIMESTAMP` | `DATETIME` | ISO Timestamp | `datetime.datetime` / `str`| `'2026-10-25T14:30:00Z'`|
| `TIMESTAMPTZ` | — | ISO Timestamp with timezone offset | `datetime.datetime` / `str`| `'2026-10-25T14:30:00+00:00'`|
| `INTERVAL` | — | Elapsed duration / timespan | `datetime.timedelta` / `str`| `'1 day 02:00:00'` |
| `UUID` | `GUID` | 128-bit RFC 4122 UUID | `uuid.UUID` / `str` | `'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'` |
| `ARRAY` | `T[]` | Ordered collection of elements | `list` | `[1, 2, 3, 4, 5]` |
| `JSON` | — | Schema-less structured JSON document | `dict`, `list`, `str` | `{"user": "alice", "active": true}` |
| `JSONB` | — | Binary decomposed JSON | `dict`, `str` | `{"score": 98.5, "tags": ["db"]}` |
| `DICT` | `MAP`, `HSTORE` | String-keyed key-value dictionary | `dict` | `{"tier": 1, "status": "active"}` |
| `ENUM` | — | Named string constant set | `str` | `'active'`, `'pending'` |
| `BIT(n)` | — | Fixed-length bit string | `str` | `'10101010'` |
| `VARBIT(n)` | `BIT VARYING` | Variable-length bit string | `str` | `'110011'` |
| `INET` | — | IPv4 or IPv6 host address | `str` | `'192.168.1.1'` |
| `CIDR` | — | IPv4 or IPv6 network specification | `str` | `'10.0.0.0/24'` |
| `MACADDR` | — | 48-bit MAC hardware address | `str` | `'08:00:2b:01:02:03'` |
| `RANGE` | `INT4RANGE`, etc. | Contiguous bounds `[lower, upper)` | `str` | `'[1, 100)'` |

---

## Installation

Install the package from PyPI:

```bash
pip install nemo-py
```

Once installed, import the engine as `nemo`:

```python
import nemo
```

#### Windows Application Control / Smart App Control Troubleshooting

If importing `nemo` on Windows raises:

```text
ImportError: DLL load failed while importing _nemo: An Application Control policy has blocked this file.
```

Windows Smart App Control, WDAC, or AppLocker is blocking the unsigned native extension (`_nemo*.pyd`). You can:

1. Check **Event Viewer → Applications and Services Logs → Microsoft → Windows → CodeIntegrity → Operational** for the exact blocking policy.
2. On managed/corporate PCs, ask IT to allowlist `.venv\Lib\site-packages\nemo\_nemo*.pyd`.
3. On personal machines with MSVC Build Tools and CMake installed, build locally from source instead of loading the downloaded wheel:
   ```bash
   pip install --no-binary nemo-py nemo-py
   ```

> **Note:** On `v0.2.9+`, `nemo` embeds Windows PE `VersionInfo` metadata inside `_nemo*.pyd`, ships prebuilt `cp314` wheels via CI, and preserves the exact OS `ImportError` instead of masking it with `ModuleNotFoundError`.

---

## Quick Start

### 1. Synchronous Usage

```python
import nemo

# Connect by name — creates .nemo/production/ in the current working directory
with nemo.connect("production") as db:
    with db.connect_sync() as conn:
        conn.execute("""
            CREATE TABLE accounts (
                id BIGINT PRIMARY KEY AUTOINCREMENT,
                username VARCHAR NOT NULL,
                balance DOUBLE DEFAULT 0.0,
                is_active BOOLEAN DEFAULT true,
                metadata JSON,
                tags ARRAY
            );
        """)

        # Insert record with parameterized values
        conn.execute(
            "INSERT INTO accounts (username, balance, metadata, tags) VALUES (?, ?, ?, ?);",
            ("alice", 1500.50, {"tier": "gold", "role": "admin"}, ["vip", "crypto"])
        )

        # Query records
        result = conn.execute("SELECT * FROM accounts WHERE username = ?;", ("alice",))
        row = result.fetchone()
        print("Fetched account:", row)
```

### 2. Asynchronous Usage

```python
import asyncio
import nemo

async def main():
    with nemo.connect("production") as db:
        async with db.connect_async() as conn:
            result = await conn.execute("SELECT username, balance FROM accounts;")
            async for username, balance in result:
                print(f"User: {username}, Balance: {balance}")

asyncio.run(main())
```

### 3. Built-in SQL Functions & Extraction

```python
with nemo.connect("production") as db:
    with db.connect_sync() as conn:
        # JSON & JSONB Extraction
        res = conn.execute("SELECT json_extract(metadata, '$.role') FROM accounts WHERE id = 1;")
        print("Role:", res.fetchone()[0])  # 'admin'

        # ARRAY functions
        res = conn.execute("SELECT array_contains(tags, 'vip'), array_length(tags) FROM accounts WHERE id = 1;")
        print("Tags stats:", res.fetchone())  # (True, 2)

        # System & Temporal functions
        res = conn.execute("SELECT now(), uuid_generate();")
        print("Current time & UUID:", res.fetchone())
```

### 4. Sequences & Atomic Range Allocation

```python
with nemo.connect("production") as db:
    with db.connect_sync() as conn:
        # Create sequence
        conn.execute("CREATE SEQUENCE order_seq START WITH 1000 INCREMENT BY 5;")

        # SQL nextval
        new_id = conn.execute("SELECT nextval('order_seq');").fetchone()[0]

        # Atomic range allocation for high-speed worker threads
        start_id, end_id = conn.allocate_id_range("order_seq", count=50)
        print(f"Allocated block: {start_id} to {end_id}")
```

### 5. Atomic FIFO & LIFO Popping

```python
with nemo.connect("production") as db:
    with db.connect_sync() as conn:
        # Atomically pop 10 items from head (FIFO queue)
        jobs = conn.pop("job_queue", count=10, direction="fifo")

        # Atomically pop 5 items from tail (LIFO stack)
        recent_events = conn.pop("event_log", count=5, direction="lifo")
```

---

## Comprehensive Documentation Index

All technical documentation is organized in the [`docs/`](docs/) directory and root architecture specifications:

- [Engine Architecture & How It Works](HOW_IT_WORKS.md): Deep-level architectural breakdown of the execution lifecycle, 4KB slotted page format, buffer pool CLOCK eviction, fine-grained table latching, CBO optimizer, and crash recovery.
- [SQL Built-in Functions Reference](docs/sql_functions.md): Exhaustive reference for 70+ built-in functions (JSON, JSONB, ARRAY, DICT, String, Math, Range, Temporal, Binary, Bitwise, Network, Sequences).
- [SQL Parameters & Prepared Statements Reference](docs/sql_parameters.md): Complete guide to parameter placeholders (`?`), type coercion, batch execution, prepared statements, and security redaction.
- [Nemo Python Functions & API Reference](docs/nemo_functions.md): Complete Python API reference for `Database`, `SyncConnection`, `AsyncConnection`, `Result`, `PreparedStatement`, and connection pools.
- [Datatypes Reference](docs/datatypes.md): Complete specification of all 30 native datatypes, storage bounds, and Python type mapping.
- [SQL Syntax & Query Reference](docs/sql.md): DDL, DML, constraints, auto-increment primary keys, sequences, CBO optimizer, hash joins, SIMD aggregates, window functions, and native table operations (`pop`, `count`, `truncate`).
- [Connecting to Nemo](docs/connect.md): Guide to `nemo.connect(name, buffer_pool_mb)`, the `.nemo/<name>/` storage layout, name validation rules, and connection lifecycle.
- [Buffer Pool](docs/buffer_pool.md): CLOCK eviction, pin/unpin, RAM auto-detect, flush/checkpoint, and hit-ratio statistics.
- [Write-Ahead Log](docs/wal.md): WAL segment format, log record types, commit path, group commit, and WAL-before-data rule.
- [Crash Recovery](docs/crash_recovery.md): ARIES Analysis→Redo→Undo pipeline, `master.nm` master record, `CheckpointManager`, `RecoveryManager`, and graceful failure modes.
- [Concurrency](docs/concurrency.md): Read-Committed isolation, per-row atomic visibility flags, per-table `shared_mutex`, process lock file, and `compact()` behaviour.
- [B+ Tree Index](docs/index.md): `InMemoryIndex` structure, `ValueLess` comparator, `CREATE INDEX` / `DROP INDEX` syntax, equality WHERE fast path, DELETE rebuild strategy, and uniqueness enforcement.
- [SIMD Column Decode](docs/simd.md): `simd_decode_column`, `simd_aggregate_doubles`, AVX2/SSE4.1/scalar code paths, build flags, and aggregate integration.
- [Synchronous Python Connector](docs/syncconnector.md): Full reference for synchronous connections, statements, columnar extraction, and cursor management.
- [Asynchronous Python Connector](docs/asyncconnector.md): Full reference for `asyncio` execution, async cursors, and event loop integration.
- [Transactions & Concurrency Guide](docs/transactions.md): MVCC snapshot isolation, transaction patterns, autocommit modes, and concurrency benchmarks.
- [Logging, Diagnostics & Error Hierarchy](docs/logging.md): Query logging configuration, slow query thresholds, parameter masking, and exception trees.
- [Nemo Python Examples Suite (63 Standalone Scripts)](example/README.md): Master collection of 63 runnable, self-contained examples covering every operational aspect, datatype, SQL function, RAM/VACUUM tuning, and concurrency pattern.
- [Benchmark Suite](benchmarks/README.md): Reproducible SQLite comparisons, datatype/API coverage, built-in SQL function timings, and SQL feature benchmarks with generated reports.

---

## Release Highlights (v0.2.9)

`v0.2.9` (January 2, 2027) improves Windows packaging hygiene, CI Python 3.14 wheel coverage, and native extension import diagnostics:

- **Clear Native Import Errors (`database.py`)**: Only falls back to top-level `import _nemo` on a genuine `ModuleNotFoundError`; OS/DLL loading failures (such as Windows Application Control / Smart App Control blocking `_nemo*.pyd`) are preserved with actionable troubleshooting guidance instead of being masked as `ModuleNotFoundError`.
- **Windows PE `VersionInfo` Resource (`CMakeLists.txt`, `src/python/nemo_version.rc.in`)**: Embeds `CompanyName`, `FileDescription`, `FileVersion`, `InternalName`, `LegalCopyright`, `OriginalFilename`, `ProductName`, and `ProductVersion` into `_nemo*.pyd` on Windows builds.
- **Python 3.14 CI Wheel Support (`release.yml`, `pyproject.toml`)**: Upgraded `cibuildwheel` requirement to `>=3.0.0`, added `cp314-*` to `CIBW_BUILD`, and added Python `3.13` / `3.14` classifiers so Python 3.14 users share a single prebuilt wheel hash.
- **Troubleshooting Docs**: Added Windows Application Control / Smart App Control guidance to `README.md`, `docs/connect.md`, and the website `/install` page.

---

## Release Highlights (v0.2.8)

`v0.2.8` (December 30, 2026) fixes SQL `UPDATE` parsing, identifier table extraction, `CTE + COUNT(*)` routing, and `example_3.py` strict integer typing, and records fresh full-suite benchmark results:

- **Table Name Extraction**: `extract_table_name()` now enforces word boundaries and statement-prefix precedence (`UPDATE`, `INSERT`, `DELETE`, `SELECT`) so identifiers containing SQL keywords (e.g. `omni_types_table`) never misparse as another table name.
- **Quote-Aware `UPDATE SET` Parsing**: Strips trailing `;`, splits assignments on commas outside quoted literals (fixing JSON, `ARRAY`, `DICT`, `RANGE`, and `DATE`/`TIME`/`TIMESTAMP`/`UUID` updates), and avoids treating `-`, `+`, `*`, `/` inside quoted strings as arithmetic expressions.
- **CTE `COUNT(*)` Routing & Cache Eviction**: `execute_sql_subquery()` now routes `count(` queries to `execute_vectorized_aggregates()`, fixing `WITH ... SELECT COUNT(*) FROM cte` across `example_63.py` and `benchmark_sql_features.py`; `CteGuard` also evicts matching `s_agg_plan_cache` entries.
- **Example Fix & Full-Suite Verification**: Updated `example_3.py` to pass `1024` as an integer for `SMALLINT`. Verified `11/11` `verify/` scripts (`64/64` checks), `6/6` `benchmark_suite.py` programs (`136/136` SQL functions), and all 63 examples (`62/63` in batch + `example_3.py` after fix).

---

## Release Highlights (v0.2.7)

`v0.2.7` (December 30, 2026) is a correctness and reliability patch release aligning engine behavior with the documented SQL and Python SDK contracts:

- **Typed Exceptions**: Native C++ `Status` errors now map to `nemo.errors.*` (`IntegrityError`, `ProgrammingError`, `TransactionError`, `ConcurrencyError`, `TimeoutError`, `DatabaseError`) in both `SyncConnection.execute()` and `AsyncConnection.execute()`.
- **Constraint & Missing-Table Enforcement**: Inline `PRIMARY KEY`, `UNIQUE`, and `CHECK` constraints are parsed and enforced on insert; unique secondary indexes reject duplicates; querying/modifying nonexistent user tables now raises `ProgrammingError` (`Status::NotFound`).
- **Binary Round-Trips & Queue Extraction**: `BYTEA`/`BLOB` values return raw `bytes` instead of escaped hex text, and `conn.pop()` performs real FIFO/LIFO row extraction (with index rebuilds and page erasure) on standard tables.
- **SQL Query Correctness**: Fixed `CASE WHEN` literal evaluation, `JOIN` + `GROUP BY` execution, `RANK()` and explicit window projections, CTE column aliases and subquery routing, null-aware `UNION`/set operations with `ORDER BY` (NULLs first), positional `?` parameter binding in `SELECT`/`UPDATE`/`DELETE`, and `IndexScan` reporting in `EXPLAIN`.
- **Crash Recovery & Metadata**: Fixed reloading tables with allocated pages and 0 visible rows after uncommitted exits, and served current-database table metadata truthfully for `sqlite_master`.

---

## License

Nemo is licensed under the Apache License, Version 2.0.  
Copyright 2026 **Pravanjan Roy (kingmon6996)**.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at:

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the [LICENSE](LICENSE) file for the specific language governing permissions and limitations under the License.
