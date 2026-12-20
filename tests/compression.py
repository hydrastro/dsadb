"""Compressed pages (src/pack.c, docs/storage.md#compressed-pages).

A compressed store beside a plain one under the same random workload,
reopened, checkpointed, vacuumed and read by paged readers: the same
answers, a smaller data file, pages that do not compress kept whole.
Then base backups between plain, compressed and encrypted forms, a
writer killed mid-stream, damaged records and map blocks refused, and
the command line's options.

    python3 tests/compression.py PYTHON_MODULE DSADB
"""
import importlib.util
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import time

CHECKS = [0]
BLOCK = 4 * 4096     # A compressed data file's blocks: four pages.


def check(ok, what):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(what)


def size(path, name='dsadb.pages'):
    return os.path.getsize(os.path.join(path, name))


def store(c):
    return dict(zip(('live', 'encryption', 'compression', 'pages', 'stored_pages', 'plain_pages', 'blocks',
                     'free_blocks', 'record_bytes', 'checksum_failures'), c.execute('SELECT * FROM dsadb_store')[0]))


def side_by_side(dsadb, root):
    rng = random.Random(4242)
    plain, packed = os.path.join(root, 'plain'), os.path.join(root, 'packed')
    dbs = [dsadb.connect(live=plain, memory_limit=256 << 20),
           dsadb.connect(live=packed, memory_limit=256 << 20, page_compression='lz4')]
    check(not dbs[0].compressed and dbs[1].compressed, 'the compressed store says so')
    check(dbs[1].execute('SHOW data_compression') == [('lz4',)], 'SHOW data_compression')
    for c in dbs:
        c.execute('CREATE TABLE t(id INTEGER PRIMARY KEY, kind TEXT, body TEXT, n BIGINT)')
        c.execute('SET checkpoint_pages = 64')
    query = 'SELECT id, kind, length(body), substr(body, 1, 30), n FROM t ORDER BY id'
    noise = lambda n: ''.join(rng.choice('0123456789abcdef') for _ in range(n))
    next_id = 0
    for step in range(1, 1201):
        what = rng.random()
        if what < 0.55:
            rows = []
            for _ in range(rng.randrange(1, 40)):
                next_id += 1
                body = ('the same sentence again and again ' * rng.randrange(1, 30)) if rng.random() < 0.8 \
                    else noise(rng.randrange(100, 3000))
                rows.append((next_id, rng.choice(['red', 'green', 'blue']), body, rng.randrange(10 ** 12)))
            for c in dbs:
                c.executemany('INSERT INTO t VALUES (?, ?, ?, ?)', rows)
        elif what < 0.75:
            lo = rng.randrange(1, next_id + 2)
            for c in dbs:
                c.execute("UPDATE t SET n = n + 1, body = body || 'x' WHERE id BETWEEN ? AND ?", (lo, lo + 20))
        elif what < 0.88:
            lo = rng.randrange(1, next_id + 2)
            hi = lo + rng.randrange(1, 15)
            for c in dbs:
                c.execute('DELETE FROM t WHERE id BETWEEN ? AND ?', (lo, hi))
        elif what < 0.93:
            for c in dbs:
                c.execute('CHECKPOINT')
        elif what < 0.96:
            for c in dbs:
                c.execute('VACUUM')
        else:
            for c in dbs:
                c.close()
            dbs = [dsadb.connect(live=plain, memory_limit=256 << 20),
                   dsadb.connect(live=packed, memory_limit=256 << 20)]
            check(dbs[1].compressed, 'compression is the store\'s, kept on reopening')
        if step % 100 == 0:
            check(dbs[0].execute(query) == dbs[1].execute(query), 'same rows at step %d' % step)
    for c in dbs:
        c.execute('VACUUM')
        c.execute('CHECKPOINT')
    answer = dbs[0].execute(query)
    check(answer == dbs[1].execute(query), 'same rows at the end')
    stats = store(dbs[1])
    for c in dbs:
        c.close()
    check(stats['compression'] == 'lz4' and stats['plain_pages'] > 0 and stats['stored_pages'] > stats['plain_pages'],
          'pages that do not compress stay whole: %r' % stats)
    check(size(packed) < size(plain) * 0.7, 'smaller: %d against %d' % (size(packed), size(plain)))
    # Paged readers and an indexed base over compressed pages.
    for path in (plain, packed):
        c = dsadb.connect(live=path, memory_limit=256 << 20)
        c.vacuum_indexed()
        c.close()
    readers = [dsadb.connect(live=p, reader=True, memory_limit=256 << 20) for p in (plain, packed)]
    check(readers[0].execute(query) == readers[1].execute(query) == answer, 'paged readers agree')
    for r in readers:
        r.close()
    print('side by side: %d rows, the data file %.0f%% of the plain one (%d of %d pages kept whole)' %
          (len(answer), 100.0 * size(packed) / size(plain), stats['plain_pages'], stats['stored_pages']))
    return plain, packed, answer


def backups(dsadb, root, plain, packed, answer):
    query = 'SELECT id, kind, length(body), substr(body, 1, 30), n FROM t ORDER BY id'

    def read(path, **kw):
        c = dsadb.connect(live=path, memory_limit=256 << 20, **kw)
        out = (c.execute(query), c.compressed, c.encrypted)
        c.close()
        return out

    c = dsadb.connect(live=packed, memory_limit=256 << 20)
    c.backup(os.path.join(root, 'b-same'))
    c.backup(os.path.join(root, 'b-plain'), compression='off')
    c.backup(os.path.join(root, 'b-sealed'), key='k', iterations=1000)
    c.close()
    c = dsadb.connect(live=plain, memory_limit=256 << 20)
    c.backup(os.path.join(root, 'b-packed'), compression='lz4')
    c.close()
    c = dsadb.connect(live=os.path.join(root, 'b-sealed'), key='k', memory_limit=256 << 20)
    try:
        c.backup(os.path.join(root, 'b-nope'), compression='off')
        check(False, 'an encrypted copy with other compression and no key choice')
    except ValueError:
        pass
    c.backup(os.path.join(root, 'b-sealed-plain'), key='k', compression='off', iterations=1000)
    c.close()
    check(read(os.path.join(root, 'b-same')) == (answer, True, False), 'a backup compressed as its source')
    check(read(os.path.join(root, 'b-plain')) == (answer, False, False), 'a plain copy of a compressed store')
    check(read(os.path.join(root, 'b-packed')) == (answer, True, False), 'a compressed copy of a plain store')
    check(read(os.path.join(root, 'b-sealed'), key='k') == (answer, True, True), 'sealed and compressed')
    check(read(os.path.join(root, 'b-sealed-plain'), key='k') == (answer, False, True), 'sealed, not compressed')
    check(b'the same sentence' not in open(os.path.join(root, 'b-sealed', 'dsadb.pages'), 'rb').read(), 'sealed')
    print('backups: compressed, plain and sealed, each way')


def damaged(dsadb, root, packed):
    path = os.path.join(root, 'damaged')
    shutil.copytree(packed, path)
    pages = os.path.join(path, 'dsadb.pages')
    good = open(pages, 'rb').read()
    blocks = len(good) // BLOCK
    hit = 0
    for block in range(2, blocks):
        data = bytearray(good)
        data[block * BLOCK + 100] ^= 0x40
        open(pages, 'wb').write(bytes(data))
        try:
            c = dsadb.connect(live=path, memory_limit=256 << 20)
            c.execute('SELECT sum(length(body)) FROM t')
            c.close()
        except dsadb.Error as e:
            check('CORRUPT' in str(e) or 'corrupt' in str(e) or 'invalid' in str(e), str(e))
            hit += 1
        if block > 60:
            break
    open(pages, 'wb').write(good)
    check(hit > 0, 'a damaged block is refused')
    data = bytearray(good)
    data[0:2 * BLOCK] = b'\0' * (2 * BLOCK)
    open(pages, 'wb').write(bytes(data))
    try:
        dsadb.connect(live=path, memory_limit=256 << 20).close()
        opened = True
    except dsadb.Error:
        opened = False
    check(not opened, 'a data file with no superblock left is refused')
    print('damage: %d of the blocks changed were refused' % hit)


def killed(binary, root):
    path = os.path.join(root, 'killed')
    subprocess.run([binary, '--database', path, '--page-compression', 'lz4', '-e',
                    'CREATE TABLE k(id INTEGER PRIMARY KEY, v TEXT); SET checkpoint_pages = 32;'],
                   check=True, capture_output=True)
    script = ''.join("INSERT INTO k VALUES (%d, 'row %d of a compressed store');\n" % (i, i) for i in range(1, 200001))
    p = subprocess.Popen([binary, '--database', path, '--set', 'checkpoint_pages=32'], stdin=subprocess.PIPE,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    p.stdin.write(script.encode()[:3000000])
    p.stdin.flush()
    time.sleep(1.5)
    os.kill(p.pid, signal.SIGKILL)
    p.wait()
    out = subprocess.run([binary, '--database', path, '-e', 'SELECT count(*), max(id), sum(CAST(id AS BIGINT)) FROM k;'
                          ' SHOW data_compression;'], capture_output=True, text=True)
    check(out.returncode == 0, 'reopens after a kill: %s' % out.stderr)
    lines = out.stdout.split('\n')
    count, top, total = (int(x) for x in lines[1].split('\t'))
    check(count == top and total == top * (top + 1) // 2 and 'lz4' in out.stdout, 'a prefix: %d %d' % (count, top))
    print('a writer killed after %d commits, checkpointing every 32 pages, reopens with all of them' % count)


def cli(binary, root):
    path = os.path.join(root, 'cli')
    r = subprocess.run([binary, '--database', path, '--page-compression', 'lz4', '-e',
                        "CREATE TABLE c(v TEXT); INSERT INTO c SELECT repeat('abc', 500) FROM generate_series(1, 200);"
                        " CHECKPOINT; SHOW data_compression;"], capture_output=True, text=True)
    check(r.returncode == 0 and 'lz4' in r.stdout, r.stderr)
    with open(os.path.join(path, 'dsadb.pages'), 'rb') as f:
        check(b'DSPK' in f.read(8192), 'a superblock opens the data file')
    copy = os.path.join(root, 'cli-copy')
    r = subprocess.run([binary, '--database', path, '--base-backup', copy, '--backup-compression', 'off'],
                       capture_output=True, text=True)
    check(r.returncode == 0, r.stderr)
    r = subprocess.run([binary, '--database', copy, '-e', 'SELECT count(*) FROM c; SHOW data_compression;'],
                       capture_output=True, text=True)
    check(r.returncode == 0 and '200' in r.stdout and 'off' in r.stdout, r.stdout + r.stderr)
    r = subprocess.run([binary, '--database', path, '--page-compression', 'zstd', '-e', 'SELECT 1;'],
                       capture_output=True, text=True)
    check(r.returncode != 0, 'an unknown compression')
    print('command line: --page-compression, --backup-compression')


def main():
    module, binary = sys.argv[1:3]
    spec = importlib.util.spec_from_file_location('dsadb', module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    os.environ.pop('DSADB_TEST_COMPRESS', None)
    os.environ.pop('DSADB_TEST_KEY', None)
    root = tempfile.mkdtemp(prefix='dsadb-compression-')
    try:
        plain, packed, answer = side_by_side(dsadb, root)
        backups(dsadb, root, plain, packed, answer)
        damaged(dsadb, root, packed)
        killed(binary, root)
        cli(binary, root)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print('compression: %d checks passed' % CHECKS[0])


if __name__ == '__main__':
    main()
