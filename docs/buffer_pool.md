# Buffer Pool

The Nemo buffer pool is an in-process page cache that sits between the query engine and the disk. It keeps hot 8 KB pages in RAM and evicts cold ones using a **CLOCK (second-chance)** algorithm. Every dirty page is flushed to `data.nm` before the buffer pool frame is reused or the database is closed.

---

## Configuration

```python
import nemo

# Auto-detect: 1/4 of available system RAM, capped to [32 MB, 512 MB] for server safety
db = nemo.connect("mydb")

# Explicit override: pinned at 640 MB with a 24 MB WAL write buffer
db = nemo.connect("mydb", buffer_pool_mb=640, write_buffer_mb=24)
```

| Parameter | Type | Behaviour |
|:---|:---|:---|
| `buffer_pool_mb` *(omitted)* | auto | 1/4 of available RAM, clamped `[32 MB, 512 MB]` |
| `buffer_pool_mb=N` | `int` | Exactly N MB, clamped to `[32 MB, 8 GB]` |
| `write_buffer_mb` *(omitted)* | auto | Bounded write buffer in `[4 MB, 16 MB]` |
| `write_buffer_mb=N` | `int` | Explicit write buffer size, up to `128 MB` |

> [!NOTE]
> "Available RAM" means free physical memory at open time, **not** total installed RAM.
> Auto-sizing caps at **512 MB** by default so Nemo never overwhelms shared servers; pass `buffer_pool_mb=N` to override explicitly.
> The page table is sharded across **16 stripes** (`PageTableShard`) with a dedicated free-list mutex to reduce contention under concurrent readers and writers.

---

## Architecture

```
nemo.connect("mydb", buffer_pool_mb=256)
         │
         ▼  Python layer
  _validate_db_name()
  _resolve_db_path()   → .nemo/mydb/data.nm
         │
         ▼  C++ layer  (database.cpp :: Database::open)
  compute_buffer_pool_bytes(256 MB)       ← clamp [32 MB, 8 GB]
  bytes_to_frame_count(pool_bytes, 8192)  ← pool_bytes / page_size
         │
         ▼
  DiskManager::open(".nemo/mydb/data.nm", Config)
  WALManager(".nemo/mydb/wal/")
  BufferPool(frame_count, disk_manager, wal_manager)
```

### CLOCK Replacer

The `ClockReplacer` maintains a circular array of `FrameState` slots. Each slot tracks:
- `is_pinned` — frame is in active use; never evict
- `reference_bit` — set on access; cleared on CLOCK sweep
- `is_empty` — frame has never held a page

On each eviction request:
1. Walk the clock hand forward until a frame with `reference_bit == false` and `is_pinned == false` is found.
2. If `reference_bit == true`, clear it (second-chance) and advance.
3. The found frame is the victim; if dirty → flush to disk first.

### Pin / Unpin

Every `fetch_page()` call **pins** the frame atomically:
- `pin_count` increments → frame is safe from eviction.
- The caller gets a `PageHandle` RAII wrapper.
- When `PageHandle` goes out of scope → `unpin_page()` is called → `pin_count` decrements.
- When `pin_count` reaches 0 → frame is re-eligible for eviction.

### WAL-before-data Rule

When a WAL manager is available, before any dirty page is written to `data.nm`,
the buffer pool calls:
```cpp
wal_manager->flush_up_to(page_lsn);
```
This ensures the WAL record for every change is durable before the page itself hits disk.
The database constructs the WAL manager before the buffer pool so pages loaded
on open and later SQL work use the same pool. If WAL initialization fails, the
pool can still run without the WAL-before-data check; end-to-end WAL failure
handling remains a Phase 3 gap.

---

## Flush, Checkpoint & `VACUUM`

```python
db.flush()       # two-phase 128-page batched flush (WAL-before-data via flush_up_to_immediate)
db.checkpoint()  # fuzzy checkpoint, WAL rotation/truncation, updates master.nm
```

Both are called automatically in `db.close()` unless a clean checkpoint already covers the latest WAL LSN and zero frames are dirty. SQL `VACUUM` repacks live rows across sparse pages, relocates high pages low, rebuilds secondary indexes, and truncates `data.nm`.

---

## Statistics

```python
stats = db._db.statistics()
print(stats["buffer_hits"])         # pages served from RAM
print(stats["buffer_misses"])       # pages read from disk
print(stats["buffer_pool_frames"])  # allocated page frames
print(stats["buffer_pool_bytes"])   # total pool memory in bytes
print(stats["write_buffer_bytes"])  # WAL write buffer capacity in bytes
print(stats["dirty_frames"])        # current dirty frame count (atomic)
print(stats["worker_count"])        # live dynamic workers (starts at 1)
print(stats["max_connections"])     # configured connection cap
print(stats["pending_write_batches"]) # queued async micro-batches
```

Hit ratio = `hits / (hits + misses)`. A well-warmed pool should exceed 95% on OLTP workloads.
`buffer_pool_frames` reports the actual configured frame count.

---

## Memory Layout

| Component | RAM cost |
|:---|:---|
| Each buffer frame | `page_size` bytes = 8 KB |
| Frame metadata | ~64 bytes/frame (`BufferFrame` struct) |
| Page table | ~40 bytes/entry (hash map, one per cached page) |
| CLOCK array | ~3 bytes/frame |

For a 512 MB pool at 8 KB pages: **65,536 frames**, ~512 MB data + ~4 MB metadata.

---

## Related

- [HOW_IT_WORKS.md](../HOW_IT_WORKS.md) — Full architecture overview.
- [docs/connect.md](connect.md) — `nemo.connect()` reference.
- Phase 3 (WAL) will complete durable commit ordering and WAL failure handling.

