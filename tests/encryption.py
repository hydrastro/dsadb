"""Encrypted stores (src/cipher.c, docs/storage.md#encrypted-stores).

The cipher against two oracles: a ChaCha20-Poly1305 written here from
RFC 8439, and the cryptography package's where it is installed. Then
stores: nothing written in the clear, the wrong key and no key refused,
a new key that rewrites no page, a page changed, moved or torn on disk
refused, base backups sealed the same, under another key or plain, the
live index, paged readers and the buffer pool's heap over sealed pages,
sorts and a paged writer's transaction spilled to sealed temporary files,
the archive of changes sealed (read back here with the key file's key)
and replayed by the store's backups, or by any store given the archiving
store's passphrase, a writer killed mid-stream,
and the command line's options.

The stores here keep their pages plain under the seal, whose layout the
damage checks write to: tests/compression.py damages compressed ones
(sealed too when DSADB_TEST_KEY is set).

    python3 tests/encryption.py PYTHON_MODULE DSADB LIBDSADB.so
"""
import ctypes
import hashlib
import importlib.util
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib

PAGE = 4096
SEALED = PAGE + 32
# make test-compressed's switch: not for these stores (above).
os.environ.pop("DSADB_TEST_COMPRESS", None)
CHECKS = [0]


def check(ok, what):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(what)


# ---- a reference ChaCha20-Poly1305 (RFC 8439) -------------------------------

def rotl(v, c):
    return ((v << c) & 0xffffffff) | (v >> (32 - c))


def quarter(x, a, b, c, d):
    x[a] = (x[a] + x[b]) & 0xffffffff; x[d] = rotl(x[d] ^ x[a], 16)
    x[c] = (x[c] + x[d]) & 0xffffffff; x[b] = rotl(x[b] ^ x[c], 12)
    x[a] = (x[a] + x[b]) & 0xffffffff; x[d] = rotl(x[d] ^ x[a], 8)
    x[c] = (x[c] + x[d]) & 0xffffffff; x[b] = rotl(x[b] ^ x[c], 7)


def chacha_block(key, counter, nonce):
    s = [0x61707865, 0x3320646e, 0x79622d32, 0x6b206574] + list(struct.unpack('<8I', key)) + \
        [counter & 0xffffffff] + list(struct.unpack('<3I', nonce))
    x = s[:]
    for _ in range(10):
        quarter(x, 0, 4, 8, 12); quarter(x, 1, 5, 9, 13); quarter(x, 2, 6, 10, 14); quarter(x, 3, 7, 11, 15)
        quarter(x, 0, 5, 10, 15); quarter(x, 1, 6, 11, 12); quarter(x, 2, 7, 8, 13); quarter(x, 3, 4, 9, 14)
    return struct.pack('<16I', *[(a + b) & 0xffffffff for a, b in zip(x, s)])


def chacha20(key, nonce, counter, data):
    out = bytearray()
    for i in range(0, len(data), 64):
        stream = chacha_block(key, counter + i // 64, nonce)
        out += bytes(a ^ b for a, b in zip(data[i:i + 64], stream))
    return bytes(out)


def poly1305(key, message):
    r = int.from_bytes(key[:16], 'little') & 0x0ffffffc0ffffffc0ffffffc0fffffff
    s = int.from_bytes(key[16:], 'little')
    p = (1 << 130) - 5
    acc = 0
    for i in range(0, len(message), 16):
        acc = (acc + int.from_bytes(message[i:i + 16] + b'\x01', 'little')) * r % p
    return ((acc + s) % (1 << 128)).to_bytes(16, 'little')


def aead_seal(key, nonce, aad, plain):
    one_time = chacha_block(key, 0, nonce)[:32]
    sealed = chacha20(key, nonce, 1, plain)
    pad = lambda b: b + b'\x00' * (-len(b) % 16)
    tag = poly1305(one_time, pad(aad) + pad(sealed) + struct.pack('<QQ', len(aad), len(sealed)))
    return sealed, tag


def primitives(lib_path):
    lib = ctypes.CDLL(lib_path)
    lib.db_aead_seal.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t,
                                 ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p]
    lib.db_aead_open.argtypes = lib.db_aead_seal.argtypes
    lib.db_aead_open.restype = ctypes.c_int
    lib.db_poly1305.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p]

    def seal(key, nonce, aad, plain):
        out = ctypes.create_string_buffer(len(plain) + 1)
        tag = ctypes.create_string_buffer(16)
        lib.db_aead_seal(key, nonce, aad, len(aad), plain, out, len(plain), tag)
        return out.raw[:len(plain)], tag.raw

    def opened(key, nonce, aad, sealed, tag):
        out = ctypes.create_string_buffer(len(sealed) + 1)
        ok = lib.db_aead_open(key, nonce, aad, len(aad), sealed, out, len(sealed), tag)
        return out.raw[:len(sealed)] if ok else None

    rng = random.Random(8439)
    other = None
    if importlib.util.find_spec('cryptography'):
        from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
        other = ChaCha20Poly1305
    for n in list(range(0, 140)) + [255, 256, 257, 1000, 4095, 4096, 4097, 8192]:
        key, nonce = rng.randbytes(32), rng.randbytes(12)
        aad, plain = rng.randbytes(rng.randrange(0, 40)), rng.randbytes(n)
        sealed, tag = seal(key, nonce, aad, plain)
        if n <= 600:
            check((sealed, tag) == aead_seal(key, nonce, aad, plain), 'seal differs from RFC 8439 at %d' % n)
            mac_key = rng.randbytes(32)
            out = ctypes.create_string_buffer(16)
            lib.db_poly1305(mac_key, plain, n, out)
            check(out.raw == poly1305(mac_key, plain), 'poly1305 differs at %d' % n)
        if other:
            check(sealed + tag == other(key).encrypt(nonce, plain, aad), 'seal differs from cryptography at %d' % n)
        check(opened(key, nonce, aad, sealed, tag) == plain, 'open fails at %d' % n)
        if n:
            i = rng.randrange(n)
            bad = sealed[:i] + bytes([sealed[i] ^ (1 << rng.randrange(8))]) + sealed[i + 1:]
            check(opened(key, nonce, aad, bad, tag) is None, 'a changed byte opens at %d' % n)
        check(opened(key, nonce, aad + b'x', sealed, tag) is None, 'other associated data opens')
    print('cipher agrees with RFC 8439%s on %d messages' % (' and cryptography' if other else '', 148))


# ---- stores -------------------------------------------------------------------------

def raw(path):
    data = b''
    for name in ('dsadb.pages', 'dsadb.wal', 'dsadb.idx'):
        full = os.path.join(path, name)
        if os.path.exists(full):
            with open(full, 'rb') as f:
                data += f.read()
    return data


def expect_error(dsadb, what, **kwargs):
    try:
        dsadb.connect(**kwargs).close()
    except dsadb.Error as e:
        return str(e)
    raise AssertionError(what + ': opened')


def stores(dsadb, root):
    secret = 'the-plaintext-%d' % random.randrange(10 ** 9)
    path = os.path.join(root, 'a')
    c = dsadb.connect(live=path, key='first key', key_iterations=2000)
    check(c.encrypted, 'a store made with a key is encrypted')
    c.execute('CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n INTEGER)')
    for i in range(400):
        c.execute('INSERT INTO t VALUES (?, ?, ?)', (i, '%s %d' % (secret, i), i * i))
    c.execute('CHECKPOINT')
    for i in range(0, 400, 7):
        c.execute('UPDATE t SET n = n + 1 WHERE id = ?', (i,))
    check(c.execute('SHOW data_encryption') == [('chacha20-poly1305',)], 'SHOW data_encryption')
    c.close()
    check(secret.encode() not in raw(path), 'the store holds no plaintext')
    check(os.path.getsize(os.path.join(path, 'dsadb.wal')) % SEALED == 0, 'the log is in sealed pages')
    check(os.path.getsize(os.path.join(path, 'dsadb.keys')) == 128, 'dsadb.keys')

    def contents(p, key):
        c = dsadb.connect(live=p, key=key)
        rows = c.execute('SELECT id, v, n FROM t ORDER BY id')
        c.close()
        return rows

    expected = contents(path, 'first key')
    check(len(expected) == 400 and expected[7][2] == 50, 'the rows read back')
    check('does not open' in expect_error(dsadb, 'wrong key', live=path, key='second key'), 'wrong key')
    check('give its key' in expect_error(dsadb, 'no key', live=path), 'no key')
    check('does not open' in expect_error(dsadb, 'wrong reader key', live=path, key='nope', reader=True), 'reader')

    # A new key: dsadb.keys alone changes.
    before = raw(path)
    keys_before = open(os.path.join(path, 'dsadb.keys'), 'rb').read()
    c = dsadb.connect(live=path, key='first key')
    c.rekey('second key', iterations=1000)
    c.close()
    check(raw(path) == before, 'a new key rewrites no page')
    check(open(os.path.join(path, 'dsadb.keys'), 'rb').read() != keys_before, 'dsadb.keys changed')
    check('does not open' in expect_error(dsadb, 'old key', live=path, key='first key'), 'old key refused')
    check(contents(path, 'second key') == expected, 'the new key opens it')
    c = dsadb.connect(live=path, key=b'second key')
    try:
        c.rekey('')
        check(False, 'an empty key')
    except ValueError:
        pass
    c.close()

    # A plain store refuses a key; a key opens nothing plain.
    plain = os.path.join(root, 'plain')
    c = dsadb.connect(live=plain)
    check(not c.encrypted, 'plain')
    c.execute('CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n INTEGER)')
    c.close()
    check('plain store' in expect_error(dsadb, 'key on plain', live=plain, key='x'), 'key on a plain store')

    # Pages changed, moved and swapped on disk: refused, as damaged ones.
    c = dsadb.connect(live=path, key='second key')
    c.execute('VACUUM')
    c.close()
    pages = os.path.join(path, 'dsadb.pages')
    good = open(pages, 'rb').read()
    check(len(good) >= 3 * SEALED, 'vacuum leaves pages home')
    for how in ('flip', 'swap', 'trailer'):
        data = bytearray(good)
        if how == 'flip':
            data[SEALED + 100] ^= 0x10
        elif how == 'swap':
            data[0:SEALED], data[SEALED:2 * SEALED] = good[SEALED:2 * SEALED], good[0:SEALED]
        else:
            data[2 * SEALED - 5] ^= 1
        open(pages, 'wb').write(bytes(data))
        message = expect_error(dsadb, how, live=path, key='second key')
        check('CORRUPT' in message or 'FORMAT' in message, '%s: %s' % (how, message))
    open(pages, 'wb').write(good)
    check(contents(path, 'second key') == expected, 'the store opens again once repaired')

    # A failed page counts in pg_stat_database.checksum_failures: a
    # paged reader reads its pages as needed.
    c = dsadb.connect(live=path, key='second key')
    c.vacuum_indexed()
    c.close()
    check(b'DSLI' not in raw(path) and secret.encode() not in raw(path), 'the live index is sealed too')
    r = dsadb.connect(live=path, key='second key', reader=True)
    check(r.execute('SELECT count(*) FROM t') == [(400,)], 'a paged reader reads sealed pages')
    check(r.execute('SELECT checksum_failures FROM pg_stat_database')[0][0] == 0, 'no failures')
    r.close()
    data = bytearray(good := open(pages, 'rb').read())
    last = len(data) // SEALED - 1
    data[last * SEALED + 7] ^= 0xFF
    open(pages, 'wb').write(bytes(data))
    try:
        r = dsadb.connect(live=path, key='second key', reader=True)
        try:
            r.execute('SELECT sum(n) FROM t')
            failed = False
        except dsadb.Error:
            failed = True
        check(failed, 'a damaged page fails the query')
        check(r.execute('SELECT checksum_failures FROM pg_stat_database')[0][0] >= 1, 'the failure counted')
        r.close()
    except dsadb.Error:
        pass
    open(pages, 'wb').write(good)
    return path, expected, secret


def backups(dsadb, root, path, expected):
    def contents(p, key):
        c = dsadb.connect(live=p, key=key)
        rows = c.execute('SELECT id, v, n FROM t ORDER BY id')
        encrypted = c.encrypted
        c.close()
        return rows, encrypted

    c = dsadb.connect(live=path, key='second key')
    same, other, plain = (os.path.join(root, n) for n in ('same', 'other', 'plain-copy'))
    c.backup(same)
    c.backup(other, key='third key', iterations=1000)
    c.backup(plain, plain=True)
    c.close()
    check(contents(same, 'second key') == (expected, True), 'a backup opens with the same key')
    check(open(os.path.join(same, 'dsadb.keys'), 'rb').read() ==
          open(os.path.join(path, 'dsadb.keys'), 'rb').read(), 'the same keys')
    check(contents(other, 'third key') == (expected, True), 'a backup under its own key')
    check('does not open' in expect_error(dsadb, 'other with old', live=other, key='second key'), 'its own')
    check(contents(plain, None) == (expected, False), 'a plain backup')
    # A plain store made encrypted, and back.
    c = dsadb.connect(live=plain)
    c.backup(os.path.join(root, 'sealed-again'), key='fourth key', iterations=1000)
    c.close()
    check(contents(os.path.join(root, 'sealed-again'), 'fourth key') == (expected, True), 'plain made sealed')
    print('backups: sealed the same, under their own key, and plain')


def unwrap(path, passphrase):
    """A store's key, out of its dsadb.keys by the cipher here."""
    f = open(os.path.join(path, 'dsadb.keys'), 'rb').read()
    check(f[:4] == b'DSKY' and struct.unpack('<I', f[124:])[0] == zlib.crc32(f[:124]), 'a key file')
    rounds = struct.unpack('<I', f[16:20])[0]
    kek = hashlib.pbkdf2_hmac('sha256', passphrase, f[24:40], rounds, 32)
    key = chacha20(kek, f[40:52], 1, f[52:84])
    check(aead_seal(kek, f[40:52], f[:40], key) == (f[52:84], f[84:100]), 'the passphrase opens the key file')
    return key


def sealed_records(folder, key):
    """A history's sealed archive files, record by record (serial, kind,
    bytes), opened by the cipher here: their CRCs and tags checked."""
    out = []
    for name in sorted(n for n in os.listdir(folder) if n.endswith('.dsar')):
        data = open(os.path.join(folder, name), 'rb').read()
        check(data[:4] == b'DSAR' and struct.unpack('<I', data[4:8])[0] == 2, 'a sealed file')
        check(data[32:48] == chacha_block(key, 0, b'\xff' * 12)[:16], 'the key check value')
        identity, at = data[8:24], 48
        while at < len(data):
            head = data[at:at + 29]
            size = struct.unpack('<I', head[:4])[0]
            body = data[at + 29:at + 29 + size]
            trailer = data[at + 29 + size:at + 61 + size]
            check(struct.unpack('<I', head[4:8])[0] == zlib.crc32(head[8:]), 'a head CRC')
            check(struct.unpack('<I', trailer[28:])[0] == zlib.crc32(body + trailer[:28]), 'a trailer CRC')
            plain = chacha20(key, trailer[:12], 1, body)
            check(aead_seal(key, trailer[:12], identity + head[8:], plain) == (body, trailer[12:28]), 'a tag')
            high, low = struct.unpack('<II', head[8:16])
            out.append((high << 32 | low, head[28:], plain))
            at += 61 + size
    return out


def archives(dsadb, binary, root):
    src, folder = os.path.join(root, 'archived'), os.path.join(root, 'archive')
    same, again, other, plain, cli_copy = (os.path.join(root, 'archived-' + n)
                                           for n in ('same', 'again', 'other', 'plain', 'cli'))
    c = dsadb.connect(live=src, key='archive key', key_iterations=1000)
    c.execute('CREATE TABLE r(id INTEGER PRIMARY KEY, v TEXT)')
    c.backup(same)
    c.backup(again)
    c.backup(other, key='other key', iterations=1000)
    c.backup(plain, plain=True)
    c.backup(cli_copy, plain=True)
    c.archive(folder)
    for i in range(150):
        c.execute("INSERT INTO r VALUES (%d, 'archived secret %04d')" % (i, i))
    c.close()
    # Reopened under a new key: the keys are the same, the file goes on.
    c = dsadb.connect(live=src, key='archive key')
    c.rekey('archive key 2', iterations=1000)
    c.archive(folder)
    for i in range(150, 300):
        c.execute("INSERT INTO r VALUES (%d, 'archived secret %04d')" % (i, i))
    c.execute("UPDATE r SET v = v || ' changed' WHERE id % 7 = 0")
    expected = c.execute('SELECT id, v FROM r ORDER BY id')
    history = os.path.join(folder, c.identity)
    c.close()
    files = [n for n in os.listdir(history) if n.endswith('.dsar')]
    check(len(files) == 1, 'archiving goes on in its file: %s' % files)
    check(b'archived secret' not in open(os.path.join(history, files[0]), 'rb').read(), 'nothing in the clear')
    records = sealed_records(history, unwrap(src, b'archive key 2'))
    serials = [r[0] for r in records]
    check(serials == list(range(serials[0], serials[0] + len(serials))) and len(serials) >= 300, 'every serial')
    check(sum(b'archived secret 0042' in r[2] for r in records) >= 1, 'the records open under the key file\'s key')
    # A backup with the store's keys replays it; another key or none is refused.
    c = dsadb.connect(live=same, key='archive key')
    check(c.recover(folder) == len(records), 'every record replayed')
    check(c.execute('SELECT id, v FROM r ORDER BY id') == expected, 'a backup with the keys brought forward')
    c.close()
    # The archive keeps the store's key file, wrapped under its latest key.
    kept = [n for n in os.listdir(history) if n.endswith('.keys')]
    check(len(kept) == 1 and open(os.path.join(history, kept[0]), 'rb').read() ==
          open(os.path.join(src, 'dsadb.keys'), 'rb').read(), 'the archive keeps the key file: %s' % kept)
    for path, key, words in ((other, 'other key', "another store's key"), (plain, None, 'opened with its key')):
        c = dsadb.connect(live=path, key=key) if key else dsadb.connect(live=path)
        for given in (None, 'archive key'):
            try:
                c.recover(folder, key=given)
                check(False, 'a sealed archive replayed without its keys')
            except dsadb.Error as e:
                check(getattr(e, 'status', None) == 'DENIED' and (given or words in str(e)), str(e))
            check(c.execute('SELECT count(*) FROM r') == [(0,)], 'nothing replayed')
        # The archiving store's passphrase opens the key file it keeps.
        check(c.recover(folder, key='archive key 2') == len(records), 'replayed with the passphrase')
        check(c.execute('SELECT id, v FROM r ORDER BY id') == expected, 'brought forward with the passphrase')
        c.close()
    # The command line: --archive-key-file, or none.
    kf = os.path.join(root, 'archive.key')
    with open(kf, 'wb') as f:
        f.write(b'archive key 2')
    r = subprocess.run([binary, '--database', cli_copy, '--recover-from', folder], capture_output=True, text=True)
    check(r.returncode != 0 and 'DENIED' in r.stderr, r.stderr)
    r = subprocess.run([binary, '--database', cli_copy, '--recover-from', folder, '--archive-key-file', kf],
                       capture_output=True, text=True)
    check(r.returncode == 0 and 'recovered %d records' % len(records) in r.stderr, r.stderr)
    # A record altered on disk, its CRCs made good: refused as altered.
    altered = os.path.join(root, 'archive-altered')
    shutil.copytree(folder, altered)
    name = os.path.join(altered, os.path.basename(history), files[0])
    data = bytearray(open(name, 'rb').read())
    at = 48
    for _ in range(40):
        at += 61 + struct.unpack('<I', data[at:at + 4])[0]
    size = struct.unpack('<I', data[at:at + 4])[0]
    data[at + 29 + size // 2] ^= 0x20
    end = at + 29 + size + 28
    data[end:end + 4] = struct.pack('<I', zlib.crc32(bytes(data[at + 29:end])))
    open(name, 'wb').write(bytes(data))
    c = dsadb.connect(live=again, key='archive key')
    try:
        c.recover(altered)
        check(False, 'an altered record replayed')
    except dsadb.Error as e:
        check(getattr(e, 'status', None) == 'CORRUPT' and 'altered' in str(e), str(e))
    c.close()
    # A plain store's history, then the same history encrypted: a sealed
    # file begins where the plain one ends.
    mixed = os.path.join(root, 'archive-mixed')
    p = dsadb.connect(live=os.path.join(root, 'archived-p'))
    p.execute('CREATE TABLE q(id INTEGER PRIMARY KEY, v TEXT)')
    p.archive(mixed)
    p.execute("INSERT INTO q VALUES (1, 'plain row')")
    p.backup(os.path.join(root, 'archived-p-sealed'), key='later key', iterations=1000)
    p.close()
    e = dsadb.connect(live=os.path.join(root, 'archived-p-sealed'), key='later key')
    e.archive(mixed)
    e.execute("INSERT INTO q VALUES (2, 'sealed row')")
    history = os.path.join(mixed, e.identity)
    e.close()
    versions = [struct.unpack('<I', open(os.path.join(history, n), 'rb').read()[4:8])[0]
                for n in sorted(os.listdir(history)) if n.endswith('.dsar')]
    check(versions == [1, 2], 'a plain file, then a sealed one: %s' % versions)
    print('archive: sealed, read back with the key file, replayed by backups with the keys, '
          'refused to others, %d records' % len(records))


def heap_and_paged(dsadb, root, secret):
    path = os.path.join(root, 'pool')
    c = dsadb.connect(live=path, key='pool key', key_iterations=1000, memory_limit=8 << 20, buffer_pool=1 << 20)
    c.execute('CREATE TABLE big(id INTEGER PRIMARY KEY, v TEXT)')
    pad = 'x' * 200
    for i in range(0, 20000, 500):
        c.execute('INSERT INTO big SELECT n, ? || CAST(n AS TEXT) FROM generate_series(?, ?) AS g(n)',
                  (secret + pad, i, i + 499))
    pool = c.execute('SELECT evicted_rows FROM dsadb_buffer_pool')
    rows = c.execute("SELECT count(*), sum(length(v)), min(v) FROM big WHERE v LIKE '%' || ?",
                     ('9999',))
    check(rows[0][0] == 2 and rows[0][2].startswith(secret), 'rows read back through the sealed heap')
    check(c.execute('SELECT count(*) FROM big') == [(20000,)], 'every row')
    c.close()
    check(pool and pool[0][0] > 0, 'rows left memory for the heap file: %r' % (pool,))
    check(secret.encode() not in raw(path), 'no plaintext')
    print('buffer pool over a sealed heap: %d rows evicted' % pool[0][0])


def temporary(dsadb, root, secret):
    """Sorts that spill and a paged writer's private file, sealed: the
    answers match a plain store's, and the files were written."""
    rows = [(i, '%s %06d %s' % (secret, (i * 7919) % 5000, 'y' * (i % 50))) for i in range(5000)]
    answers = {}
    for key in (None, 'temporary key'):
        path = os.path.join(root, 'temporary-%s' % ('sealed' if key else 'plain'))
        kw = {'key': key, 'key_iterations': 1000} if key else {}
        c = dsadb.connect(live=path, sort_memory=4096, **kw)
        c.execute('CREATE TABLE s(id INTEGER PRIMARY KEY, v TEXT)')
        c.executemany('INSERT INTO s VALUES (?, ?)', rows)
        before = c.execute('SELECT temp_files FROM pg_stat_database')[0][0]
        got = c.execute('SELECT v, id FROM s ORDER BY v DESC, id')
        got += c.execute('SELECT DISTINCT substr(v, 1, 40) FROM s ORDER BY 1')
        spilled = c.execute('SELECT temp_files FROM pg_stat_database')[0][0] - before
        c.execute('VACUUM')
        c.vacuum_indexed()
        c.close()
        check(spilled > 0, 'the sorts spilled')
        # A paged writer's transaction past its memory, rewound by
        # savepoints into the middle of what it spilled, then committed.
        w = dsadb.connect(live=path, paged_write=True, write_memory=4096, write_spill_limit=1 << 24, **kw)
        w.execute('BEGIN')
        for i in range(5000, 5600):
            w.execute('INSERT INTO s VALUES (?, ?)', (i, '%s paged %d' % (secret, i)))
        w.execute('SAVEPOINT a')
        for i in range(5600, 6400):
            w.execute('INSERT INTO s VALUES (?, ?)', (i, 'gone %d' % i))
        w.execute('ROLLBACK TO a')
        for i in range(5600, 6000):
            w.execute('INSERT INTO s VALUES (?, ?)', (i, '%s kept %d' % (secret, i)))
        w.execute('SAVEPOINT b')
        w.execute('UPDATE s SET v = v || ? WHERE id BETWEEN 5590 AND 5610', ('!',))
        w.execute('ROLLBACK TO b')
        check(w.paged_spill_stats['files'] >= 1, 'the transaction spilled: %r' % (w.paged_spill_stats,))
        w.execute('COMMIT')
        w.close()
        c = dsadb.connect(live=path, **kw)
        got += c.execute('SELECT id, v FROM s WHERE id >= 5000 ORDER BY id')
        c.close()
        answers[key] = got
        check(len(got) > 6000, 'the rows came back')
    check(answers[None] == answers['temporary key'], 'sealed temporary files answer as plain ones')
    print('temporary files: sorts spilled and a paged writer rewound into its file, sealed')


def spill_files(dsadb_binary, root):
    """The temporary files themselves, read through /proc while they live:
    a plain store's sorts and paged transactions spill in the clear, an
    encrypted one's never."""
    instrumented = os.getenv('DSADB_SPILL_PROBE')
    if not instrumented and not os.path.isdir('/proc/self/fd'):
        print('spill files: no /proc, not inspected')
        return
    key = os.path.join(root, 'spill.key')
    open(key, 'w').write('spill key')
    sealed, plain = os.path.join(root, 'spill-sealed'), os.path.join(root, 'spill-plain')
    big = ['--memory-limit', '1GB']
    fill = ("CREATE TABLE s(id INTEGER PRIMARY KEY, v TEXT); INSERT INTO s SELECT n, 'SPILLMARK-' || "
            "CAST((CAST(n AS BIGINT) * 7919) % 100000 AS TEXT) || repeat('z', 200) FROM generate_series(1, 150000) "
            "AS g(n);")
    subprocess.run([dsadb_binary, '--database', sealed, '--key-file', key, '--key-iterations', '1000',
                    '--vacuum-indexed', '-e', fill] + big, check=True, capture_output=True)
    subprocess.run([dsadb_binary, '--database', sealed, '--key-file', key, '--base-backup', plain, '--backup-plain']
                   + big, check=True, capture_output=True)
    subprocess.run([dsadb_binary, '--database', plain, '--vacuum-indexed', '-e', 'SELECT 1;'] + big, check=True,
                   capture_output=True)

    def probe(args, sql):
        if instrumented:
            result = subprocess.run([instrumented] + args + big + ['-e', sql], capture_output=True,
                                    text=True, timeout=180)
            check(result.returncode == 0, result.stderr)
            kind = 'descriptor' if '--paged-write' in args else 'stream'
            observations = [int(line.split()[-1]) for line in result.stderr.splitlines()
                            if line.startswith('spill-probe ' + kind + ' ')]
            return len(observations), sum(observations)
        p = subprocess.Popen([dsadb_binary] + args + big + ['-e', sql], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        seen = clear = 0
        while p.poll() is None:
            try:
                descriptors = os.listdir('/proc/%d/fd' % p.pid)
            except FileNotFoundError:
                break
            for fd in descriptors:
                path = '/proc/%d/fd/%s' % (p.pid, fd)
                try:
                    if 'deleted' not in os.readlink(path):
                        continue
                    data = open(path, 'rb').read()
                except OSError:
                    continue
                if len(data) > 65536:
                    seen += 1
                    clear += b'SPILLMARK' in data
            time.sleep(0.01)
        out, err = p.communicate()
        check(p.returncode == 0, err.decode())
        return seen, clear

    sort = 'SELECT count(*) FROM (SELECT v FROM s ORDER BY v DESC) AS x;'
    write = ("BEGIN; INSERT INTO s SELECT n, 'SPILLMARK-' || CAST(n AS TEXT) || repeat('w', 200) "
             "FROM generate_series(200001, 260000) AS g(n); SELECT count(*) FROM s; ROLLBACK;")
    for what, args, sql in (('sort', ['--sort-memory', '65536'], sort),
                            ('paged transaction', ['--paged-write', '--write-memory', '65536'], write)):
        seen, clear = probe(['--database', plain] + args, sql)
        check(seen and clear, '%s: a plain store spills in the clear (%d of %d)' % (what, clear, seen))
        seen, clear = probe(['--database', sealed, '--key-file', key] + args, sql)
        check(seen and not clear, '%s: sealed spills (%d of %d in the clear)' % (what, clear, seen))
        print('spill files of a %s: %d looks, none in the clear' % (what, seen))


def killed(dsadb_binary, root):
    path = os.path.join(root, 'killed')
    key = os.path.join(root, 'kill.key')
    open(key, 'w').write('kill key\n')
    subprocess.run([dsadb_binary, '--database', path, '--key-file', key, '--key-iterations', '1000', '-e',
                    'CREATE TABLE k(id INTEGER PRIMARY KEY, v TEXT);'], check=True, capture_output=True)
    script = ''.join("INSERT INTO k VALUES (%d, 'row %d');\n" % (i, i) for i in range(1, 200001))
    p = subprocess.Popen([dsadb_binary, '--database', path, '--key-file', key], stdin=subprocess.PIPE,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    p.stdin.write(script.encode()[:3000000])
    p.stdin.flush()
    time.sleep(1.5)
    os.kill(p.pid, signal.SIGKILL)
    p.wait()
    out = subprocess.run([dsadb_binary, '--database', path, '--key-file', key, '-e',
                          'SELECT count(*), max(id), sum(CAST(id AS BIGINT)) FROM k;'], capture_output=True, text=True)
    check(out.returncode == 0, 'reopens after a kill: %s' % out.stderr)
    count, top, total = (int(x) for x in out.stdout.split('\n')[1].split('\t'))
    check(count == top and total == top * (top + 1) // 2, 'a prefix of the commits: %d %d' % (count, top))
    print('a writer killed after %d commits reopens with all of them' % count)


def cli(dsadb_binary, root):
    def run(*args):
        return subprocess.run([dsadb_binary] + list(args), capture_output=True, text=True)

    k1, k2, k3 = (os.path.join(root, n) for n in ('one.key', 'two.key', 'three.key'))
    open(k1, 'w').write('one\n')
    open(k2, 'wb').write(b'\x00two\xff')
    open(k3, 'w').write('three\r\n')
    path = os.path.join(root, 'cli')
    r = run('--database', path, '--key-file', k1, '--key-iterations', '1000', '-e',
            "CREATE TABLE c(v TEXT); INSERT INTO c VALUES ('cli secret');")
    check(r.returncode == 0, r.stderr)
    check(b'cli secret' not in raw(path), 'no plaintext')
    r = run('--database', path, '-e', 'SELECT 1;')
    check(r.returncode and 'give its key with --key-file' in r.stderr, r.stderr)
    r = run('--database', path, '--key-file', k2, '-e', 'SELECT 1;')
    check(r.returncode and 'does not open' in r.stderr, r.stderr)
    r = run('--database', path, '--key-file', k1, '--new-key-file', k2)
    check(r.returncode == 0 and 'new key' in r.stderr, r.stderr)
    r = run('--database', path, '--key-file', k2, '-e', 'SELECT v FROM c;')
    check(r.returncode == 0 and 'cli secret' in r.stdout, r.stderr)
    copy, plain = os.path.join(root, 'cli-copy'), os.path.join(root, 'cli-plain')
    r = run('--database', path, '--key-file', k2, '--base-backup', copy, '--backup-key-file', k3)
    check(r.returncode == 0, r.stderr)
    r = run('--database', copy, '--key-file', k3, '-e', 'SELECT v FROM c;')
    check(r.returncode == 0 and 'cli secret' in r.stdout, r.stderr)
    r = run('--database', path, '--key-file', k2, '--base-backup', plain, '--backup-plain')
    check(r.returncode == 0, r.stderr)
    r = run('--database', plain, '-e', 'SELECT v FROM c;')
    check(r.returncode == 0 and 'cli secret' in r.stdout, r.stderr)
    r = run('--database', plain, '--key-file', k1, '-e', 'SELECT 1;')
    check(r.returncode != 0, 'a key on a plain store')
    print('command line: --key-file, --new-key-file, --backup-key-file, --backup-plain')


def main():
    module, binary, lib = sys.argv[1:4]
    spec = importlib.util.spec_from_file_location('dsadb', module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    os.environ.pop('DSADB_TEST_KEY', None)
    primitives(lib)
    root = tempfile.mkdtemp(prefix='dsadb-encryption-')
    try:
        path, expected, secret = stores(dsadb, root)
        backups(dsadb, root, path, expected)
        archives(dsadb, binary, root)
        heap_and_paged(dsadb, root, secret)
        temporary(dsadb, root, secret)
        spill_files(binary, root)
        killed(binary, root)
        cli(binary, root)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print('encryption: %d checks passed' % CHECKS[0])


if __name__ == '__main__':
    main()
