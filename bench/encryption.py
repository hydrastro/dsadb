"""Plain against encrypted stores (docs/storage.md#encrypted-stores).

Durable one-row commits, a load of ROWS rows in one statement, reopening
(replaying) the store, and a paged reader's scan after VACUUM INDEXED,
each run ROUNDS times alternating which store goes first.

    python3 bench/encryption.py --module build/python/dsadb...so [--rows N] [--rounds N]
"""
import argparse
import importlib.util
import os
import shutil
import statistics
import tempfile
import time


def run(dsadb, root, key, rows, commits):
    path = os.path.join(root, 'sealed' if key else 'plain')
    shutil.rmtree(path, ignore_errors=True)
    kw = {'key': key, 'key_iterations': 1000} if key else {}
    kw['memory_limit'] = 512 << 20
    out = {}
    c = dsadb.connect(live=path, **kw)
    c.execute('CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n INTEGER)')
    times = []
    for i in range(commits):
        t0 = time.perf_counter()
        c.execute('INSERT INTO t VALUES (?, ?, ?)', (-1 - i, 'commit %d' % i, i))
        times.append(time.perf_counter() - t0)
    out['commit_us'] = statistics.median(times) * 1e6
    t0 = time.perf_counter()
    c.execute("INSERT INTO t SELECT n, 'row ' || CAST(n AS TEXT) || ' of a longer text value', n * 7 "
              "FROM generate_series(1, ?) AS g(n)", (rows,))
    out['load_s'] = time.perf_counter() - t0
    c.close()
    t0 = time.perf_counter()
    c = dsadb.connect(live=path, **kw)
    out['reopen_s'] = time.perf_counter() - t0
    c.vacuum_indexed()
    c.close()
    out['bytes'] = sum(os.path.getsize(os.path.join(path, f)) for f in os.listdir(path)
                       if os.path.isfile(os.path.join(path, f)))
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
    ap.add_argument('--commits', type=int, default=2000)
    ap.add_argument('--rounds', type=int, default=3)
    args = ap.parse_args()
    spec = importlib.util.spec_from_file_location('dsadb', args.module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    os.environ.pop('DSADB_TEST_KEY', None)
    root = tempfile.mkdtemp(prefix='dsadb-bench-encryption-')
    results = {None: [], 'bench key': []}
    try:
        for r in range(args.rounds):
            order = [None, 'bench key'] if r % 2 == 0 else ['bench key', None]
            for key in order:
                results[key].append(run(dsadb, root, key, args.rows, args.commits))
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print('%-10s %12s %10s %10s %10s %12s' % ('store', 'commit us', 'load s', 'reopen s', 'scan s', 'bytes'))
    for key, name in ((None, 'plain'), ('bench key', 'encrypted')):
        med = {k: statistics.median(x[k] for x in results[key]) for k in results[key][0]}
        print('%-10s %12.1f %10.3f %10.3f %10.3f %12d' % (name, med['commit_us'], med['load_s'], med['reopen_s'],
                                                          med['scan_s'], med['bytes']))


if __name__ == '__main__':
    main()
