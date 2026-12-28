# Copyright 2026 Pravanjan Roy (kingmon6996)
# SPDX-License-Identifier: Apache-2.0

import os
import time

import pytest

import nemo


def _file_size(path: str) -> int:
    return os.path.getsize(path) if os.path.exists(path) else 0


def test_ram_auto_cap_and_explicit_override(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)

    # Auto buffer pool must stay server-safe at <= 512 MB with bounded write buffer.
    db_auto = nemo.connect("auto_ram", durability="normal")
    try:
        stats = db_auto._db.statistics()
        bp_mb = stats["buffer_pool_bytes"] / (1024 * 1024)
        wb_mb = stats["write_buffer_bytes"] / (1024 * 1024)
        assert 32 <= bp_mb <= 512, f"Auto buffer pool {bp_mb} MB exceeded [32, 512] MB"
        assert 4 <= wb_mb <= 16, f"Auto write buffer {wb_mb} MB exceeded [4, 16] MB"
        assert "dirty_frames" in stats
        assert "min_workers" not in stats and "max_workers" not in stats
    finally:
        db_auto.close()

    # Explicit override above 512 MB and custom write buffer must be honored.
    db_override = nemo.connect(
        "override_ram",
        buffer_pool_mb=640,
        write_buffer_mb=24,
        durability="normal",
    )
    try:
        stats = db_override._db.statistics()
        assert stats["buffer_pool_bytes"] == 640 * 1024 * 1024
        assert stats["write_buffer_bytes"] == 24 * 1024 * 1024
    finally:
        db_override.close()


def test_immediate_batched_flush_latency_and_dirty_telemetry(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db = nemo.connect("flush_lat", buffer_pool_mb=64, durability="normal")
    try:
        with db.connect_sync() as conn:
            conn.execute(
                "CREATE TABLE events (id INT PRIMARY KEY, grp INT, val DOUBLE, msg TEXT);"
            )
            batch = [(i, i % 10, float(i) * 0.5, f"ev_{i:06d}") for i in range(100_000)]
            conn.executemany("INSERT INTO events VALUES (?, ?, ?, ?);", batch)

        assert db._db.statistics()["dirty_frames"] > 0
        t0 = time.perf_counter()
        db.flush()
        flush_s = time.perf_counter() - t0
        assert flush_s < 5.0, f"Batched flush took too long: {flush_s:.2f}s"
        assert db._db.statistics()["dirty_frames"] == 0
    finally:
        db.close()


def test_vacuum_compaction_reclaims_space_and_preserves_data(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db_name = "vac_compact_test"
    data_path = os.path.join(tmp_path, ".nemo", db_name, "data.nm")
    n = 100_000

    db = nemo.connect(db_name, buffer_pool_mb=64, durability="normal")
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE items (id INT PRIMARY KEY, grp INT, amount DOUBLE, name TEXT);"
        )
        conn.executemany(
            "INSERT INTO items VALUES (?, ?, ?, ?);",
            [(i, i % 10, float(i) * 1.25, f"item_{i:06d}") for i in range(n)],
        )
    db.checkpoint()
    full_bytes = _file_size(data_path)

    with db.connect_sync() as conn:
        conn.execute("DELETE FROM items WHERE grp < 5;")
    db.checkpoint()
    with db.connect_sync() as conn:
        conn.execute("VACUUM;")
    db.checkpoint()
    vac_bytes = _file_size(data_path)
    db.close()

    assert vac_bytes < full_bytes * 0.65, (
        f"Expected >35% shrinkage after 50% delete + VACUUM: full={full_bytes}, vac={vac_bytes}"
    )

    db2 = nemo.connect(db_name, buffer_pool_mb=64, durability="normal")
    try:
        with db2.connect_sync() as conn:
            cnt = conn.execute("SELECT COUNT(*) FROM items;").fetchone()[0]
            sum_grp = conn.execute("SELECT SUM(grp) FROM items;").fetchone()[0]
            assert cnt == 50_000
            assert abs(sum_grp - 10_000 * (5 + 6 + 7 + 8 + 9)) < 1e-3
    finally:
        db2.close()


def test_compact_zigzag_ints_roundtrip(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db_name = "zigzag_ints"
    rows = [
        (1, -32768, -2147483648, -9223372036854775808, 1.5, "min"),
        (2, 32767, 2147483647, 9223372036854775807, -2.5, "max"),
        (3, 0, 0, 0, 0.0, "zero"),
        (4, -1, -1, -1, 3.25, "neg1"),
        (5, None, None, None, None, None),
        (6, 42, 1000, 123456, 99.75, "normal"),
    ]
    db = nemo.connect(db_name, buffer_pool_mb=32, durability="normal")
    with db.connect_sync() as conn:
        conn.execute(
            "CREATE TABLE t (id BIGINT, s SMALLINT, i INT, b BIGINT, d DOUBLE, label TEXT);"
        )
        conn.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?);", rows)
        conn.execute("UPDATE t SET d = 7.5 WHERE id = 4;")
        conn.execute("UPDATE t SET i = 999999 WHERE id = 6;")
    db.checkpoint()
    db.close()

    db2 = nemo.connect(db_name, buffer_pool_mb=32, durability="normal")
    try:
        with db2.connect_sync() as conn:
            got = conn.execute("SELECT id, s, i, b, d, label FROM t ORDER BY id;").fetchall()
            expected = list(rows)
            expected[3] = (4, -1, -1, -1, 7.5, "neg1")
            expected[5] = (6, 42, 999999, 123456, 99.75, "normal")
            assert got == expected
    finally:
        db2.close()


def test_query_correctness_distinct_join_cte_array_sum_and_count_where(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db = nemo.connect("p5_query_corr", buffer_pool_mb=64, durability="normal")
    try:
        with db.connect_sync() as c:
            c.execute("CREATE TABLE items (id INT PRIMARY KEY, grp INT, val DOUBLE, name TEXT);")
            c.executemany(
                "INSERT INTO items VALUES (?, ?, ?, ?);",
                [(i, i % 5, float(i), f"n{i}") for i in range(10_000)],
            )
            # DISTINCT cold and cached
            assert len(c.execute("SELECT DISTINCT grp FROM items;").fetchall()) == 5
            assert len(c.execute("SELECT DISTINCT grp FROM items;").fetchall()) == 5

            # Aliased INNER / LEFT / AS / reversed ON JOIN
            c.execute("CREATE TABLE users (id INT PRIMARY KEY, uname TEXT);")
            c.execute("CREATE TABLE orders (id INT PRIMARY KEY, user_id INT, total DOUBLE);")
            c.executemany("INSERT INTO users VALUES (?, ?);", [(i, f"u{i}") for i in range(1, 11)])
            c.executemany(
                "INSERT INTO orders VALUES (?, ?, ?);",
                [(i, (i % 10) + 1, float(i) * 2.0) for i in range(1, 101)],
            )
            assert (
                len(c.execute("SELECT o.id, u.uname FROM orders o INNER JOIN users u ON o.user_id = u.id;").fetchall())
                == 100
            )
            assert (
                len(c.execute("SELECT o.id, u.uname FROM orders o LEFT JOIN users u ON o.user_id = u.id;").fetchall())
                == 100
            )
            assert (
                len(
                    c.execute(
                        "SELECT o.id AS oid, u.uname AS un FROM orders AS o INNER JOIN users AS u ON u.id = o.user_id;"
                    ).fetchall()
                )
                == 100
            )

            # CTE + COUNT(*) and filtered CTE + subsequent CREATE TABLE
            assert (
                c.execute("WITH cte AS (SELECT id FROM items WHERE id > 0) SELECT COUNT(*) FROM cte;").fetchall()
                == [(9999,)]
            )
            assert (
                c.execute(
                    "WITH cte AS (SELECT id, grp FROM items WHERE grp = 1) SELECT COUNT(*) FROM cte WHERE id < 100;"
                ).fetchall()
                == [(20,)]
            )

            # ARRAY_SUM
            asum = c.execute("SELECT ARRAY_SUM('[10, 20, 30]');").fetchall()
            assert abs(asum[0][0] - 60.0) < 1e-9

            # Indexed non-paged_only COUNT(*) WHERE
            c.execute("CREATE TABLE idx_t (id INT, val INT);")
            c.execute("CREATE INDEX idx_v ON idx_t(val);")
            c.executemany("INSERT INTO idx_t VALUES (?, ?);", [(i, i % 50) for i in range(1000)])
            assert c.execute("SELECT COUNT(*) FROM idx_t;").fetchall() == [(1000,)]
            assert c.execute("SELECT COUNT(*) FROM idx_t WHERE val = 30;").fetchall() == [(20,)]
    finally:
        db.close()


def test_paged_only_pk_lookup_zero_based_and_between(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    db = nemo.connect("pk_paged", buffer_pool_mb=64, durability="normal")
    try:
        with db.connect_sync() as c:
            c.execute("CREATE TABLE big (id INT PRIMARY KEY, grp INT, amount DOUBLE, name TEXT);")
            n = 80_000
            c.executemany(
                "INSERT INTO big VALUES (?, ?, ?, ?);",
                [(i, i % 100, float(i) * 0.5, f"r_{i:06d}") for i in range(n)],
            )
            for k in (0, 1, 39_999, 65_536, 79_999):
                row = c.execute(f"SELECT * FROM big WHERE id = {k};").fetchone()
                assert row is not None and row[0] == k
            assert c.execute("SELECT * FROM big WHERE id = 999999;").fetchone() is None

            r0 = c.execute("SELECT * FROM big WHERE id BETWEEN 0 AND 49;").fetchall()
            assert len(r0) == 50 and r0[0][0] == 0 and r0[-1][0] == 49
            r1 = c.execute("SELECT * FROM big WHERE id BETWEEN 70000 AND 70099;").fetchall()
            assert len(r1) == 100 and r1[0][0] == 70_000 and r1[-1][0] == 70_099
    finally:
        db.close()


def test_async_context_managers_database_and_pool(tmp_path, monkeypatch):
    import asyncio

    monkeypatch.chdir(tmp_path)

    async def scenario():
        async with nemo.connect("async_ctx", buffer_pool_mb=32, durability="normal") as db:
            async with db.create_pool_async(max_connections=4, min_connections=1) as pool:
                async with pool.acquire() as conn:
                    await conn.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT);")
                    await conn.execute("INSERT INTO t VALUES (?, ?);", (1, "ok"))
                    row = await (await conn.execute("SELECT id, name FROM t WHERE id = 1;")).fetchone()
                    assert row == (1, "ok")

    asyncio.run(scenario())
