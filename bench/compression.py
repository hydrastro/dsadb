"""Plain against compressed pages (docs/storage.md#compressed-pages).

For two tables, one of text and one of numbers: durable one-row commits,
a load of ROWS rows in one statement, a checkpoint, reopening (replaying)
the store, a paged reader's scan after VACUUM INDEXED, and the data
file's size, each run ROUNDS times alternating which store goes first.

    python3 bench/compression.py --module build/python/dsadb...so [--rows N] [--rounds N]
"""
import argparse
import importlib.util
import os
import shutil
import statistics
import tempfile
import time

TABLES = {
    'text': ("CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n INTEGER)",
             "INSERT INTO t SELECT n, 'customer ' || CAST(n % 977 AS TEXT) || ' ordered item ' || "
             "CAST(n % 53 AS TEXT) || ', shipped by courier, status delivered', n % 1000 "
             "FROM generate_series(1, ?) AS g(n)"),
    'numbers': ("CREATE TABLE t(id INTEGER PRIMARY KEY, a BIGINT, b DOUBLE PRECISION, n INTEGER)",
                "INSERT INTO t SELECT n, CAST(n AS BIGINT) * 2654435761 % 1000000007, n * 0.37, n % 1000 "
                "FROM generate_series(1, ?) AS g(n)"),
}


def run(dsadb, root, compression, table, rows, commits):
    path = os.path.join(root, compression)
    shutil.rmtree(path, ignore_errors=True)
    kw = {'memory_limit': 512 << 20}
    out = {}
    c = dsadb.connect(live=path, page_compression=compression, **kw)
    c.execute(TABLES[table][0])
    times = []
    for i in range(commits):
        t0 = time.perf_counter()
        c.execute('INSERT INTO t(id, n) VALUES (?, ?)', (-1 - i, i))
        times.append(time.perf_counter() - t0)
    out['commit_us'] = statistics.median(times) * 1e6
    t0 = time.perf_counter()
    c.execute(TABLES[table][1], (rows,))
    c.execute('CHECKPOINT')
    out['load_s'] = time.perf_counter() - t0
    c.close()
    t0 = time.perf_counter()
    c = dsadb.connect(live=path, **kw)
    out['reopen_s'] = time.perf_counter() - t0
    c.vacuum_indexed()
    c.close()
    out['bytes'] = os.path.getsize(os.path.join(path, 'dsadb.pages'))
    r = dsadb.connect(live=path, reader=True, **kw)
    t0 = time.perf_counter()
    r.execute('SELECT count(*), sum(CAST(n AS BIGINT)) FROM t')
    out['scan_s'] = time.perf_counter() - t0
    r.close()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--module', required=True)
    ap.add_argument('--rows', type=int, default=200000)
    ap.add_argument('--commits', type=int, default=1000)
    ap.add_argument('--rounds', type=int, default=3)
    args = ap.parse_args()
    spec = importlib.util.spec_from_file_location('dsadb', args.module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    os.environ.pop('DSADB_TEST_KEY', None)
    os.environ.pop('DSADB_TEST_COMPRESS', None)
    root = tempfile.mkdtemp(prefix='dsadb-bench-compression-')
    print('%-8s %-6s %10s %8s %9s %8s %12s' % ('table', 'pages', 'commit us', 'load s', 'reopen s', 'scan s',
                                               'data bytes'))
    try:
        for table in TABLES:
            results = {'off': [], 'lz4': []}
            for r in range(args.rounds):
                for compression in (['off', 'lz4'] if r % 2 == 0 else ['lz4', 'off']):
                    results[compression].append(run(dsadb, root, compression, table, args.rows, args.commits))
            for compression in ('off', 'lz4'):
                med = {k: statistics.median(x[k] for x in results[compression]) for k in results[compression][0]}
                print('%-8s %-6s %10.1f %8.3f %9.3f %8.3f %12d' % (table, compression, med['commit_us'],
                      med['load_s'], med['reopen_s'], med['scan_s'], med['bytes']))
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == '__main__':
    main()
