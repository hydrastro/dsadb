"""PostgreSQL's monitoring views and functions over the engine's counters,
as postgres_exporter, pgwatch and the cloud agents read them:
pg_stat_user_tables with PostgreSQL 16's 26 columns, pg_stat_user_indexes
per index, pg_statio_*, pg_stat_database (every autocommit statement a
transaction), pg_stat_wal, pg_stat_bgwriter, pg_stat_database_conflicts,
the empty views (replication slots, prepared transactions, function
timings), pg_ls_waldir(), pg_database_size, txid_current and
pg_current_xact_id, pg_stat_reset and its kin, the predefined roles
(pg_monitor, pg_read_all_data, pg_write_all_data), and TIMESTAMP beside
TIMESTAMP WITH TIME ZONE (now() - pg_postmaster_start_time()).
"""
import glob
import importlib.util
import os
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def fails(db, sql, state):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        check(getattr(e, "sqlstate", state), state, sql)
        return
    raise AssertionError(("no failure", sql))


PG16_TABLE_COLUMNS = [
    "relid", "schemaname", "relname", "seq_scan", "last_seq_scan", "seq_tup_read", "idx_scan", "last_idx_scan",
    "idx_tup_fetch", "n_tup_ins", "n_tup_upd", "n_tup_del", "n_tup_hot_upd", "n_tup_newpage_upd", "n_live_tup",
    "n_dead_tup", "n_mod_since_analyze", "n_ins_since_vacuum", "last_vacuum", "last_autovacuum", "last_analyze",
    "last_autoanalyze", "vacuum_count", "autovacuum_count", "analyze_count", "autoanalyze_count"]


def tables_and_indexes(db):
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, n INTEGER)")
    db.execute("CREATE INDEX t_n ON t (n)")
    db.execute("CREATE UNIQUE INDEX t_v ON t (v)")
    db.execute("INSERT INTO t SELECT x, 'v' || x, x % 10 FROM generate_series(1, 200) AS g(x)")
    columns = [r[0] for r in db.execute("SELECT column_name FROM information_schema.columns WHERE table_name = "
                                        "'pg_stat_user_tables' ORDER BY ordinal_position")]
    if columns:
        check(columns, PG16_TABLE_COLUMNS, "pg_stat_user_tables' columns")
    check(db.execute("SELECT seq_scan, idx_scan, n_tup_ins, n_live_tup, n_mod_since_analyze, n_ins_since_vacuum, "
                     "analyze_count FROM pg_stat_user_tables WHERE relname = 't'"),
          [(0, 0, 200, 200, 200, 200, 0)], "after the inserts")
    for k in range(3):
        db.execute("SELECT * FROM t WHERE id = %d" % (k + 1))
    for k in range(2):
        db.execute("SELECT * FROM t WHERE n = %d" % k)
    db.execute("SELECT * FROM t WHERE v = 'v9'")
    db.execute("SELECT count(*) FROM t WHERE v LIKE '%1%'")
    check(db.execute("SELECT indexrelname, idx_scan, last_idx_scan IS NOT NULL, idx_tup_read = idx_scan "
                     "FROM pg_stat_user_indexes ORDER BY indexrelname"),
          [("t_n", 2, True, True), ("t_pkey", 3, True, True), ("t_v", 1, True, True)], "per index")
    check(db.execute("SELECT seq_scan, seq_tup_read, idx_scan, idx_tup_fetch, last_seq_scan IS NOT NULL, "
                     "last_idx_scan IS NOT NULL FROM pg_stat_user_tables WHERE relname = 't'"),
          [(1, 200, 6, 6, True, True)], "scans by kind")
    # Under DSADB_EVICT_TORTURE the rows come from the buffer pool: its
    # page hits count too.
    if not os.environ.get("DSADB_EVICT_TORTURE"):
        check(db.execute("SELECT heap_blks_read, heap_blks_hit, idx_blks_hit, toast_blks_read FROM pg_statio_user_tables "
                         "WHERE relname = 't'"), [(0, 206, 6, None)], "pg_statio_user_tables")
    check(db.execute("SELECT indexrelname, idx_blks_read, idx_blks_hit FROM pg_statio_user_indexes "
                     "ORDER BY 1"), [("t_n", 0, 2), ("t_pkey", 0, 3), ("t_v", 0, 1)], "pg_statio_user_indexes")
    check(db.execute("SELECT count(*) FROM pg_stat_user_indexes s JOIN pg_class c ON c.oid = s.indexrelid "
                     "JOIN pg_class r ON r.oid = s.relid AND r.relname = 't'"), [(3,)], "oids join pg_class")
    db.execute("ANALYZE t")
    db.execute("UPDATE t SET n = 0 WHERE id <= 10")
    db.execute("DELETE FROM t WHERE id > 195")
    check(db.execute("SELECT n_tup_upd, n_tup_del, n_live_tup, n_mod_since_analyze, analyze_count, "
                     "last_analyze IS NOT NULL FROM pg_stat_user_tables WHERE relname = 't'"),
          [(10, 5, 195, 15, 1, True)], "after ANALYZE")
    check(db.execute("SELECT count(*) FROM pg_stat_all_tables WHERE relname = 't'"), [(1,)], "pg_stat_all_tables")
    check(db.execute("SELECT count(*) FROM pg_stat_sys_tables"), [(0,)], "pg_stat_sys_tables")


def database_counters(db):
    before = db.execute("SELECT xact_commit, xact_rollback FROM pg_stat_database")[0]
    db.execute("SELECT 1")
    db.execute("SELECT 2")
    fails(db, "SELECT 1 / 0", "22012")
    db.execute("BEGIN")
    db.execute("SELECT 3")
    db.execute("SELECT 4")
    db.execute("COMMIT")
    db.execute("BEGIN")
    db.execute("ROLLBACK")
    after = db.execute("SELECT xact_commit, xact_rollback FROM pg_stat_database")[0]
    # Each statement outside a block, and each block, is a transaction; the
    # view's own SELECT counts too.
    check((after[0] - before[0], after[1] - before[1]), (4, 2), "xact_commit and xact_rollback")
    row = db.execute("SELECT datid, datname, numbackends, tup_inserted >= 200, tup_updated >= 10, "
                     "tup_deleted >= 5, blks_read, blks_hit > 0, deadlocks, conflicts, checksum_failures, "
                     "stats_reset IS NOT NULL FROM pg_stat_database")
    check(row, [(16384, "dsadb", 1, True, True, True, 0, True, 0, 0, 0, True)], "pg_stat_database")
    check(db.execute("SELECT datname, confl_snapshot, confl_lock FROM pg_stat_database_conflicts"),
          [("dsadb", 0, 0)], "pg_stat_database_conflicts")
    for view in ("pg_replication_slots", "pg_prepared_xacts", "pg_stat_user_functions"):
        check(db.execute("SELECT count(*) FROM " + view), [(0,)], view)
    check(len(db.execute("SELECT * FROM pg_replication_slots WHERE false")), 0, "slots' columns")


def transaction_ids(db):
    a = db.execute("SELECT txid_current()")[0][0]
    b = db.execute("SELECT pg_current_xact_id()")[0][0]
    check(a > 0 and b > a, True, "a statement each, growing")
    check(db.execute("SELECT txid_current_if_assigned() IS NULL, pg_current_xact_id_if_assigned() IS NULL"),
          [(True, True)], "none assigned outside")
    db.execute("BEGIN")
    check(db.execute("SELECT txid_current_if_assigned() IS NULL"), [(True,)], "not yet")
    x = db.execute("SELECT txid_current()")[0][0]
    check(db.execute("SELECT txid_current(), pg_current_xact_id_if_assigned()"), [(x, x)], "kept in the block")
    db.execute("COMMIT")
    check(db.execute("SELECT txid_current()")[0][0] > x, True, "the next one larger")


def timestamps(db):
    check(db.execute("SELECT now() - pg_postmaster_start_time() >= INTERVAL '0' SECOND, "
                     "pg_postmaster_start_time() <= now(), pg_conf_load_time() IS NOT NULL, "
                     "EXTRACT(EPOCH FROM now() - pg_postmaster_start_time()) >= 0"),
          [(True, True, True, True)], "now() beside timestamptz")
    check(db.execute("SELECT TIMESTAMP '2024-01-01 12:00:00' = TIMESTAMP WITH TIME ZONE '2024-01-01 12:00:00+00', "
                     "DATE '2024-01-01' < TIMESTAMP WITH TIME ZONE '2024-01-01 00:00:01+00'"),
          [(True, True)], "mixed comparisons")
    db.execute("SET TIME ZONE 'Europe/Rome'")
    check(db.execute("SELECT TIMESTAMP '2024-07-01 14:00:00' = TIMESTAMP WITH TIME ZONE '2024-07-01 12:00:00+00', "
                     "TIMESTAMP WITH TIME ZONE '2024-01-01 12:00:00+00' - TIMESTAMP '2024-01-01 12:00:00' "
                     "= INTERVAL '1' HOUR"),
          [(True, True)], "read in the session's zone")
    db.execute("SET TIME ZONE 'UTC'")


def roles(db):
    db.execute("CREATE TABLE secret (a INTEGER)")
    db.execute("INSERT INTO secret VALUES (1)")
    db.execute("CREATE ROLE reader")
    db.execute("CREATE ROLE writer")
    db.execute("CREATE ROLE watcher")
    db.execute("GRANT pg_read_all_data TO reader")
    db.execute("GRANT pg_write_all_data TO writer")
    db.execute("GRANT pg_monitor TO watcher")
    check(db.execute("SELECT count(*) FROM pg_roles WHERE rolname IN ('pg_monitor', 'pg_read_all_data', "
                     "'pg_read_all_stats', 'pg_signal_backend')"), [(4,)], "predefined roles listed")
    fails(db, "DROP ROLE pg_monitor", "42939")
    fails(db, "CREATE ROLE pg_mine", "42939")
    db.execute("SET SESSION AUTHORIZATION reader")
    check(db.execute("SELECT a FROM secret"), [(1,)], "pg_read_all_data reads")
    fails(db, "INSERT INTO secret VALUES (2)", "42501")
    db.execute("SET SESSION AUTHORIZATION writer")
    db.execute("INSERT INTO secret VALUES (2)")
    fails(db, "SELECT a FROM secret", "42501")
    db.execute("SET SESSION AUTHORIZATION watcher")
    fails(db, "SELECT a FROM secret", "42501")
    fails(db, "SELECT pg_stat_reset()", "42501")
    check(len(db.execute("SELECT * FROM pg_ls_waldir()")) >= 0, True, "pg_monitor lists the log")
    db.execute("SET SESSION AUTHORIZATION reader")
    fails(db, "SELECT * FROM pg_ls_waldir()", "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")


def live_database(root):
    db = dsadb.connect(live=os.path.join(root, "live"))
    db.execute("CREATE TABLE w (id INTEGER PRIMARY KEY, v TEXT)")
    for k in range(20):
        db.execute("INSERT INTO w VALUES (%d, 'x')" % k)
    check(db.execute("SELECT wal_records >= 20, wal_bytes > 0, wal_write >= 20, wal_sync > 0, "
                     "stats_reset IS NOT NULL FROM pg_stat_wal"), [(True, True, True, True, True)], "pg_stat_wal")
    db.execute("CHECKPOINT")
    check(db.execute("SELECT checkpoints_timed, checkpoints_req >= 1, buffers_checkpoint > 0 FROM pg_stat_bgwriter"),
          [(0, True, True)], "pg_stat_bgwriter")
    size = db.execute("SELECT pg_database_size('dsadb'), pg_database_size(current_database())")[0]
    check(size[0] == size[1] and size[0] > 0, True, "pg_database_size")
    check(db.execute("SELECT name, size > 0 FROM pg_ls_waldir()"), [("dsadb.wal", True)], "pg_ls_waldir")
    check(db.execute("SELECT count(*) FROM pg_ls_waldir() AS w WHERE w.name ~ '^[0-9A-F]{24}$'"), [(0,)],
          "postgres_exporter's WAL query")
    db.execute("VACUUM")
    check(db.execute("SELECT vacuum_count, last_vacuum IS NOT NULL, n_ins_since_vacuum FROM pg_stat_user_tables "
                     "WHERE relname = 'w'"), [(1, True, 0)], "VACUUM counted")
    db.execute("SELECT pg_stat_reset_shared('wal')")
    check(db.execute("SELECT wal_records FROM pg_stat_wal"), [(0,)], "pg_stat_reset_shared('wal')")
    db.execute("SELECT pg_stat_reset_shared('bgwriter')")
    check(db.execute("SELECT checkpoints_req FROM pg_stat_bgwriter"), [(0,)], "pg_stat_reset_shared('bgwriter')")
    fails(db, "SELECT pg_stat_reset_shared('nothing')", "22023")
    oid = db.execute("SELECT relid FROM pg_stat_user_tables WHERE relname = 'w'")[0][0]
    db.execute("SELECT pg_stat_reset_single_table_counters(%d)" % oid)
    check(db.execute("SELECT n_tup_ins, vacuum_count FROM pg_stat_user_tables WHERE relname = 'w'"), [(0, 0)],
          "one table reset")
    db.execute("SELECT pg_stat_reset()")
    check(db.execute("SELECT xact_commit <= 1, xact_rollback FROM pg_stat_database"), [(True, 0)], "pg_stat_reset")
    db.close()


def main():
    db = dsadb.connect()
    tables_and_indexes(db)
    database_counters(db)
    transaction_ids(db)
    timestamps(db)
    roles(db)
    with tempfile.TemporaryDirectory() as root:
        live_database(root)
    print("monitoring: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
