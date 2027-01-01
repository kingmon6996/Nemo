# Connecting to Nemo

This guide explains how to connect to and configure Nemo databases using the Python SDK.

---

## `nemo.connect()`

The only entry point for opening a Nemo database.

```python
import nemo

db = nemo.connect(
    "mydb",
    buffer_pool_mb=512,
    min_connections=1,
    max_connections=12,
    durability="normal",
)
```

The code above configures a 512 MB buffer pool. Choose a lower value for
memory-constrained environments. Use
`durability="full"` when strict per-commit fsync latency is preferable to the
group-commit behavior of `"normal"`. Do not use `"off"` when committed data
must survive a process or machine failure.

### Parameters

| Parameter | Type | Default | Description |
|:---|:---|:---|:---|
| `name` | `str` | Required | Plain database name. No extension, no path, no dots. |
| `buffer_pool_mb` | `int \| None` | `None` (auto) | RAM limit for the buffer pool in MB. Auto-detect uses `clamp(available_ram / 4, 32 MB, 512 MB)` for server safety; explicit overrides allow `[32 MB, 8 GB]`. |
| `write_buffer_mb` | `int \| None` | `None` (auto) | WAL write buffer size in MB. Auto-sizes to `[4 MB, 16 MB]`; explicit overrides allowed up to `128 MB`. |
| `min_connections` | `int` | `1` | Minimum lazy connection pool size (`>= 1`). |
| `max_connections` | `int` | `16` | Maximum connection pool size (`>= min_connections`). Dynamic worker elasticity scales automatically from `max_connections` and load. |
| `durability` | `str` | `"full"` | WAL durability policy: `"full"` (default, per-commit fsync), `"normal"` (adaptive micro-batch flush), or `"off"` (manual flush). |

> [!NOTE]
> Manual `min_workers` / `max_workers` arguments were removed in `0.2.5+`. Workers start at `1` idle thread and scale dynamically from connection demand and request bursts.

### Storage Location

Nemo **always** stores databases in `.nemo/<name>/` relative to the current working directory. You cannot and must not pass a custom path.

```
<cwd>/
└── .nemo/
    └── <name>/
        ├── data.nm      ← main data file (8 KB pages, 128-byte DB header)
        ├── wal/         ← WAL segment files (Phase 3+)
        └── lock         ← process-level lock file (Phase 5+)
```

Nemo creates these directories and files automatically on first connect. If they already exist, Nemo opens the existing database.

### Name Rules

| Rule | Example (valid) | Example (invalid) |
|:---|:---|:---|
| Plain alphanumeric + underscore | `mydb`, `users_v2` | — |
| No dots or file extensions | — | `mydb.nm`, `db.v2` |
| No path separators | — | `data/mydb`, `data\mydb` |
| No `..` traversal | — | `../etc` |
| No `:memory:` | — | `:memory:` |
| Non-empty string | — | `""` |

Violations raise `ValueError` with a descriptive message.

---

## Examples

### Explicit application configuration

```python
import nemo

DB_NAME = "mydb"
db = nemo.connect(
    DB_NAME,
    buffer_pool_mb=512,
    min_connections=1,
    max_connections=12,
    durability="normal",
)
try:
    with db.connect_sync() as conn:
        conn.execute("CREATE TABLE IF NOT EXISTS t (id INT, v TEXT);")
finally:
    db.close()
```

### Context manager

```python
import nemo

with nemo.connect(
    "production",
    buffer_pool_mb=512,
    min_connections=1,
    max_connections=12,
    durability="normal",
) as db:
    with db.connect_sync() as conn:
        result = conn.execute("SELECT * FROM accounts;")
        for row in result:
            print(row)
```

### Async usage

```python
import asyncio, nemo

async def main():
    with nemo.connect(
        "production",
        buffer_pool_mb=512,
        min_connections=1,
        max_connections=12,
        durability="normal",
    ) as db:
        async with db.connect_async() as conn:
            result = await conn.execute("SELECT count(*) FROM events;")
            print(await result.fetchone())

asyncio.run(main())
```

---

## `nemo.Database` Object

| Attribute | Type | Description |
|:---|:---|:---|
| `db.name` | `str` | Plain database name passed to `connect()`. |
| `db.path` | `str` | Absolute path to the `.nemo/<name>/` root folder. |
| `db.is_memory` | `bool` | Always `False` — Nemo is disk-primary only. |

### Connector Methods

| Method | Returns | Description |
|:---|:---|:---|
| `db.connect()` | `SyncConnection` | Synchronous connection (alias for `connect_sync`). |
| `db.connect_sync()` | `SyncConnection` | Synchronous connection. |
| `db.connect_async()` | `AsyncConnection` | Asyncio connection. |
| `db.create_pool_sync(max_connections=16)` | `SyncConnectionPool` | Thread-safe synchronous pool. |
| `db.create_pool_async(max_connections=16)` | `AsyncConnectionPool` | Asyncio-compatible pool. |
| `db.flush()` | `None` | Flush dirty buffer-pool pages to disk. |
| `db.checkpoint()` | `None` | Checkpoint WAL to main data file. |
| `db.close()` | `None` | Close database handle and release resources. |

---

## Connection Pooling

```python
import nemo

with nemo.connect(
    "production",
    buffer_pool_mb=512,
    min_connections=1,
    max_connections=12,
    durability="normal",
) as db:
    pool = db.create_pool_sync(max_connections=8)
    with pool.acquire() as conn:
        conn.execute("INSERT INTO logs VALUES (?);", ("started",))
    pool.close()
```

---

## What Does NOT Exist

- ❌ `path=` parameter — all databases live in `.nemo/<name>/`, period.
- ❌ `timeout=` parameter — connection is always immediate (embedded, local).
- ❌ `:memory:` — Nemo is a strictly disk-primary database engine.
- ❌ Connecting via a `.nm` file path — use the plain name only.

---

## Windows Application Control / Smart App Control

If importing `nemo` inside a Windows virtual environment raises:

```text
ImportError: DLL load failed while importing _nemo: An Application Control policy has blocked this file.
```

Windows Smart App Control, WDAC, or AppLocker is blocking the unsigned native extension (`_nemo*.pyd`). Recommended steps:

1. Open **Event Viewer → Applications and Services Logs → Microsoft → Windows → CodeIntegrity → Operational** to confirm which policy blocked `_nemo*.pyd`.
2. On managed/corporate machines, ask IT to allowlist `.venv\Lib\site-packages\nemo\_nemo*.pyd`.
3. On personal machines with MSVC Build Tools and CMake installed, build locally from source:
   ```bash
   pip install --no-binary nemo-py nemo-py
   ```

---

## Related

- [HOW_IT_WORKS.md](../HOW_IT_WORKS.md) — Architecture deep-dive.
- [docs/syncconnector.md](syncconnector.md) — Synchronous connection reference.
- [docs/asyncconnector.md](asyncconnector.md) — Async connection reference.
- [docs/sql.md](sql.md) — SQL syntax and DDL reference.
