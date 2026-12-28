# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

import os
import shutil
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

import pytest

import nemo


def _folder_sizes(root: str) -> tuple[int, int, int]:
    total = 0
    data_bytes = 0
    wal_bytes = 0
    for dp, _, files in os.walk(root):
        for fn in files:
            sz = os.path.getsize(os.path.join(dp, fn))
            total += sz
            if fn == "data.nm":
                data_bytes += sz
            elif fn.endswith(".wal"):
                wal_bytes += sz
    return total, data_bytes, wal_bytes


def test_version_matches_native_engine():
    assert nemo.__version__ == nemo.Database.engine_version()


def test_adaptive_worker_defaults_and_validation(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)

    db = nemo.connect("adaptive_defaults", buffer_pool_mb=32)
    try:
        stats = db._db.statistics()
        assert stats["worker_count"] == 1
        assert stats["max_connections"] == 16
        assert "min_workers" not in stats
        assert "max_workers" not in stats
        assert "buffer_pool_bytes" in stats
        assert "write_buffer_bytes" in stats
        assert "dirty_frames" in stats
    finally:
        db.close()

    db2 = nemo.connect(
        "adaptive_custom",
        buffer_pool_mb=32,
        write_buffer_mb=4,
        min_connections=1,
        max_connections=6,
        durability="normal",
    )
    try:
        stats2 = db2._db.statistics()
        assert stats2["worker_count"] == 1
        assert stats2["max_connections"] == 6
    finally:
        db2.close()

    with pytest.raises(ValueError):
        nemo.connect("bad_dur", durability="bogus")
    with pytest.raises(ValueError):
        nemo.connect("bad_min_c", min_connections=0)
    with pytest.raises(ValueError):
        nemo.connect("bad_max_c", min_connections=4, max_connections=2)
    with pytest.raises(ValueError):
        nemo.connect("bad_bp", buffer_pool_mb=0)
    with pytest.raises(ValueError):
        nemo.connect("bad_wb", write_buffer_mb=0)
    # min_workers / max_workers inputs were completely removed.
    with pytest.raises(TypeError):
        nemo.connect("removed_min_w", min_workers=1)
    with pytest.raises(TypeError):
        nemo.connect("removed_max_w", max_workers=4)


def test_wal_checkpoint_truncates_active_segment_and_vacuum_preserves_data(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db_name = "wal_truncate_test"
    rows = 3000

    db = nemo.connect(db_name, buffer_pool_mb=32, durability="normal")
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, payload TEXT);"
        )
        stmt = conn.prepare("INSERT INTO items (id, name, payload) VALUES (?, ?, ?);")
        for i in range(1, rows + 1):
            stmt.execute((i, f"item_{i}", f'{{"id":{i},"tag":"alpha"}}'))

    db.flush()
    _, _, wal_before = _folder_sizes(os.path.join(tmp_path, ".nemo", db_name))
    db.checkpoint()
    _, _, wal_after = _folder_sizes(os.path.join(tmp_path, ".nemo", db_name))

    assert wal_before > wal_after
    assert wal_after < 65536

    with db.connect_sync() as conn:
        conn.execute("VACUUM;")
    db.close()

    db2 = nemo.connect(db_name, buffer_pool_mb=32, durability="normal")
    try:
        with db2.connect_sync() as conn:
            cnt = conn.execute("SELECT COUNT(*) FROM items;").fetchone()[0]
            assert cnt == rows
    finally:
        db2.close()


def test_prepared_statement_schema_invalidation_and_single_vs_multi_writer(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)

    # Single-writer prepared statement fast path + schema change invalidation
    db_schema = nemo.connect("stmt_schema", buffer_pool_mb=32, durability="normal")
    try:
        with db_schema.connect_sync() as conn:
            conn.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT);")
            stmt = conn.prepare("INSERT INTO t (id, name) VALUES (?, ?);")
            stmt.execute((1, "a"))
            stmt.execute((2, "b"))
            conn.execute("ALTER TABLE t ADD COLUMN note TEXT DEFAULT 'ok';")
            stmt.execute((3, "c"))
            rows = conn.execute("SELECT id, name, note FROM t ORDER BY id;").fetchall()
            assert len(rows) == 3
            assert rows[2][0] == 3 and rows[2][1] == "c"
    finally:
        db_schema.close()

    # 1w vs 5w insert parity in durability='normal'
    total_rows = 2500
    sql_create = "CREATE TABLE bench (id INTEGER PRIMARY KEY, worker_id INTEGER, msg TEXT);"
    sql_insert = "INSERT INTO bench (id, worker_id, msg) VALUES (?, ?, ?);"

    def run_case(name: str, workers: int) -> float:
        db = nemo.connect(
            name,
            buffer_pool_mb=32,
            max_connections=max(workers, 2),
            durability="normal",
        )
        with db.connect_sync() as conn:
            conn.execute(sql_create)

        t0 = time.perf_counter()
        if workers == 1:
            with db.connect_sync() as conn:
                stmt = conn.prepare(sql_insert)
                for i in range(1, total_rows + 1):
                    stmt.execute((i, 0, f"msg_{i}"))
        else:
            per = total_rows // workers

            def worker(w: int) -> None:
                with db.connect_sync() as conn:
                    stmt = conn.prepare(sql_insert)
                    start = w * per + 1
                    end = total_rows if w == workers - 1 else (w + 1) * per
                    for i in range(start, end + 1):
                        stmt.execute((i, w, f"msg_{i}"))

            with ThreadPoolExecutor(max_workers=workers) as ex:
                list(ex.map(worker, range(workers)))
        elapsed = time.perf_counter() - t0
        db.flush()
        db.checkpoint()
        db.close()

        db_verify = nemo.connect(name, buffer_pool_mb=32, durability="normal")
        try:
            with db_verify.connect_sync() as conn:
                assert conn.execute("SELECT COUNT(*) FROM bench;").fetchone()[0] == total_rows
        finally:
            db_verify.close()
        return total_rows / max(elapsed, 1e-9)

    rps_1w = run_case("parity_1w", 1)
    rps_5w = run_case("parity_5w", 5)
    assert rps_1w > 1000.0
    assert rps_5w > 1000.0


def test_cross_connection_visibility_for_dynamic_write_batches(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db = nemo.connect("dyn_vis", buffer_pool_mb=32, max_connections=8, durability="normal")
    try:
        with db.connect_sync() as c_init:
            c_init.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT);")

        c_writer = db.connect_sync()
        c_reader = db.connect_sync()
        try:
            stmt = c_writer.prepare("INSERT INTO items (id, name) VALUES (?, ?);")
            # Fewer than batch size (64): must still be immediately visible to c_reader.
            for i in range(1, 16):
                stmt.execute((i, f"item_{i}"))
            assert c_reader.execute("SELECT COUNT(*) FROM items;").fetchone()[0] == 15

            # Larger than multiple batches: triggers dynamic worker dispatch + clean drain.
            for i in range(16, 2001):
                stmt.execute((i, f"item_{i}"))
            assert c_reader.execute("SELECT COUNT(*) FROM items;").fetchone()[0] == 2000
        finally:
            c_writer.close()
            c_reader.close()

        db.flush()
        db.checkpoint()
    finally:
        db.close()

    # Reopen and confirm InsertBatchAutoCommit WAL replay preserved all 2,000 rows.
    db2 = nemo.connect("dyn_vis", buffer_pool_mb=32, durability="normal")
    try:
        with db2.connect_sync() as c:
            assert c.execute("SELECT COUNT(*) FROM items;").fetchone()[0] == 2000
    finally:
        db2.close()
