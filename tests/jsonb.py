"""JSONB (src/jsonb.c, docs/sql-json.md#jsonb): documents in binary form.

Random documents go in as literals and as parameters (str, dict, list),
and come back printed as PostgreSQL prints jsonb, ordered and grouped as
it orders jsonb, both against a model here; respelled numbers and
reordered members are the same document. Then the same rows through the
store on disk (reopened, a paged reader), a base backup brought forward
by the archive, a dump loaded by the command line tool, and COPY; the
SQL/JSON functions read the document as written; and text changed at
random is refused (22P02) exactly when a strict JSON reader here refuses
it, and otherwise printed as the model prints it.

    python3 tests/jsonb.py PYTHON_MODULE DSADB
"""
import functools
import importlib.util
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
from decimal import Decimal

CHECKS = [0]


def check(ok, what):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(what)


# ---- the model: PostgreSQL's jsonb ------------------------------------------

class Num:
    """A number as spelled, and its value."""

    def __init__(self, spelling):
        self.spelling = spelling
        self.value = Decimal(spelling)


class Bad(Exception):
    pass


def refuse(_):
    raise Bad('not JSON')


def strict(text):
    """The document text holds, as a model value, or Bad: RFC 8259 as
    Python reads it, without NaN or Infinity, and no lone surrogate."""
    try:
        value = json.loads(text, parse_float=Num, parse_int=Num, parse_constant=refuse,
                           object_pairs_hook=lambda pairs: ('object', pairs))
    except (ValueError, RecursionError):
        raise Bad('not JSON')

    def walk(v, depth):
        if depth > 128:
            raise Bad('too deep')
        if isinstance(v, str):
            v.encode('utf-8')
        elif isinstance(v, tuple):
            for k, x in v[1]:
                k.encode('utf-8')
                walk(x, depth + 1)
        elif isinstance(v, list):
            for x in v:
                walk(x, depth + 1)
    try:
        walk(value, 1 if isinstance(value, (list, tuple)) else 0)
    except UnicodeEncodeError:
        raise Bad('a lone surrogate')
    return value


def members(v):
    """An object's members, the last of each key, in key order."""
    last = {}
    for k, x in v[1]:
        last[k] = x
    return sorted(last.items(), key=lambda kv: (len(kv[0].encode('utf-8')), kv[0].encode('utf-8')))


def plain(n):
    """A number as PostgreSQL's numeric prints it: no exponent, its scale's
    digits after the point; one whose expansion would pass a thousand
    digits keeps its spelling."""
    sign, digits, exponent = n.value.as_tuple()
    scale = max(0, -exponent)
    digits = ''.join(str(d) for d in digits).lstrip('0')
    position = len(digits) + exponent if digits else 0
    if position > 1000 or position < -1000 or scale > 1000:
        return n.spelling
    if exponent >= 0:
        whole, fraction = digits + '0' * exponent, ''
    else:
        cut = len(digits) + exponent
        whole, fraction = (digits[:cut], digits[cut:]) if cut > 0 else ('', '0' * -cut + digits)
    out = (whole.lstrip('0') or '0') + ('.' + (fraction + '0' * scale)[:scale] if scale else '')
    return '-' + out if digits and sign else out


def quote(s):
    out = ['"']
    for c in s:
        if c == '"':
            out.append('\\"')
        elif c == '\\':
            out.append('\\\\')
        elif c == '\n':
            out.append('\\n')
        elif c == '\r':
            out.append('\\r')
        elif c == '\t':
            out.append('\\t')
        elif c == '\b':
            out.append('\\b')
        elif c == '\f':
            out.append('\\f')
        elif ord(c) < 32:
            out.append('\\u%04x' % ord(c))
        else:
            out.append(c)
    out.append('"')
    return ''.join(out)


def pg_text(v):
    if v is None:
        return 'null'
    if v is True:
        return 'true'
    if v is False:
        return 'false'
    if isinstance(v, Num):
        return plain(v)
    if isinstance(v, str):
        return quote(v)
    if isinstance(v, list):
        return '[' + ', '.join(pg_text(x) for x in v) + ']'
    return '{' + ', '.join(quote(k) + ': ' + pg_text(x) for k, x in members(v)) + '}'


def rank(v):
    if v is None:
        return 0
    if isinstance(v, str):
        return 1
    if isinstance(v, Num):
        return 2
    if isinstance(v, bool):
        return 3
    if isinstance(v, list):
        return 4
    return 5


def compare(a, b):
    """PostgreSQL's jsonb order."""
    ra, rb = rank(a), rank(b)
    if ra != rb:
        return -1 if ra < rb else 1
    if a is None:
        return 0
    if isinstance(a, bool):
        return (a > b) - (a < b)
    if isinstance(a, str):
        x, y = a.encode('utf-8'), b.encode('utf-8')
        return (x > y) - (x < y)
    if isinstance(a, Num):
        return (a.value > b.value) - (a.value < b.value)
    if isinstance(a, list):
        if len(a) != len(b):
            return -1 if len(a) < len(b) else 1
        for x, y in zip(a, b):
            c = compare(x, y)
            if c:
                return c
        return 0
    ma, mb = members(a), members(b)
    if len(ma) != len(mb):
        return -1 if len(ma) < len(mb) else 1
    for (k, x), (j, y) in zip(ma, mb):
        kb, jb = k.encode('utf-8'), j.encode('utf-8')
        if kb != jb:
            return -1 if kb < jb else 1
        c = compare(x, y)
        if c:
            return c
    return 0


def identity(v):
    """Equal documents' common key."""
    if isinstance(v, Num):
        return ('n', v.value.normalize() if v.value else Decimal(0))
    if isinstance(v, list):
        return ('a', tuple(identity(x) for x in v))
    if isinstance(v, tuple):
        return ('o', tuple((k, identity(x)) for k, x in members(v)))
    return ('s', v) if isinstance(v, str) else ('v', v)


# ---- random documents -------------------------------------------------------

KEYS = ['a', 'b', 'ab', '', 'id', 'name', 'été', 'x"y', 'tab\there', 'z', '😀']


def number(rng):
    s = rng.choice(['', '-'])
    s += '0' if rng.random() < 0.25 else str(rng.randint(1, 9)) + ''.join(rng.choice('0123456789')
                                                                       for _ in range(rng.randint(0, 12)))
    if rng.random() < 0.4:
        s += '.' + ''.join(rng.choice('0123456789') for _ in range(rng.randint(1, 5)))
    if rng.random() < 0.25:
        s += rng.choice('eE') + rng.choice(['', '+', '-']) + str(rng.randint(0, 20))
    return s


def string(rng):
    chars = []
    for _ in range(rng.randint(0, 8)):
        k = rng.random()
        if k < 0.1:
            chars.append(chr(rng.randint(0, 31)))
        elif k < 0.2:
            chars.append(rng.choice('"\\/'))
        elif k < 0.3:
            chars.append(chr(rng.randint(0x80, 0x7ff)))
        elif k < 0.35:
            chars.append(chr(rng.randint(0x10000, 0x10ffff)))
        else:
            chars.append(chr(rng.randint(32, 126)))
    return ''.join(chars)


def text_of(rng, depth=0):
    """A random document's text, as written (spacing, escapes, duplicate
    keys), and its model value."""
    k = rng.random()
    if depth < 4 and k < 0.35:
        n = rng.randint(0, 5)
        if rng.random() < 0.5:
            parts = [text_of(rng, depth + 1) for _ in range(n)]
            return '[' + ' , '.join(p[0] for p in parts) + ']', [p[1] for p in parts]
        pairs = []
        out = []
        for _ in range(n):
            key = rng.choice(KEYS) if rng.random() < 0.8 else string(rng)
            t, v = text_of(rng, depth + 1)
            pairs.append((key, v))
            out.append(json.dumps(key, ensure_ascii=rng.random() < 0.3) + rng.choice([':', ' : ', ':\n']) + t)
        return '{' + rng.choice([',', ', ']).join(out) + '}', ('object', pairs)
    if k < 0.45:
        return 'null', None
    if k < 0.55:
        b = rng.random() < 0.5
        return ('true' if b else 'false'), b
    if k < 0.75:
        n = number(rng)
        return n, Num(n)
    s = string(rng)
    return json.dumps(s, ensure_ascii=rng.random() < 0.3), s


def respelled(rng, v):
    """The same document, spelled otherwise: numbers in other forms,
    members in another order (the kept ones)."""
    if isinstance(v, Num):
        x = v.value
        if x == 0:
            return rng.choice(['0', '-0', '0.000', '0e5'])
        forms = [format(x, 'f'), format(x, 'e').replace('e+', 'e'), str(x)]
        return rng.choice(forms)
    if isinstance(v, list):
        return '[' + ','.join(respelled(rng, x) for x in v) + ']'
    if isinstance(v, tuple):
        kept = members(v)
        rng.shuffle(kept)
        return '{' + ','.join(json.dumps(k) + ':' + respelled(rng, x) for k, x in kept) + '}'
    return json.dumps(v)


def python_value(v):
    """The model as Python's json makes it (for dict and list parameters)."""
    if isinstance(v, Num):
        return float(v.value) if '.' in v.spelling or 'e' in v.spelling.lower() else int(v.value)
    if isinstance(v, list):
        return [python_value(x) for x in v]
    if isinstance(v, tuple):
        return {k: python_value(x) for k, x in v[1]}
    return v


# ---- the suites -------------------------------------------------------------

def rows(db, sql):
    return [tuple(r) for r in db.execute(sql)]


def documents(dsadb, root, rng):
    path = os.path.join(root, 'live')
    db = dsadb.connect(live=path)
    db.execute('CREATE TABLE d(id INTEGER PRIMARY KEY, j JSONB, t TEXT)')
    model = {}
    for i in range(1, 401):
        text, value = text_of(rng)
        if i > 300:
            # The same value spelled otherwise, as another row.
            value = model[rng.randint(1, 300)]
            text = respelled(rng, value)
            value = strict(text)
        how = i % 4
        if how == 0:
            db.execute("INSERT INTO d VALUES (%d, '%s', ?)" % (i, text.replace("'", "''")), (text,))
        elif how == 1:
            db.execute('INSERT INTO d VALUES (?, ?, ?)', (i, text, text))
        elif how == 2:
            db.execute('INSERT INTO d VALUES (?, CAST(? AS JSONB), ?)', (i, text, text))
        else:
            # Python's own values, through json.dumps.
            py = python_value(value)
            if isinstance(py, (dict, list)):
                db.execute('INSERT INTO d VALUES (?, ?, ?)', (i, py, text))
                value = strict(json.dumps(py))
            else:
                db.execute('INSERT INTO d VALUES (?, ?, ?)', (i, text, text))
        model[i] = value
    db.execute('INSERT INTO d VALUES (0, NULL, NULL)')
    want = [(i, pg_text(model[i])) for i in sorted(model)]
    check(rows(db, 'SELECT id, j FROM d WHERE id > 0 ORDER BY id') == want, 'printed as PostgreSQL prints jsonb')
    check(rows(db, 'SELECT id, CAST(j AS TEXT) FROM d WHERE id > 0 ORDER BY id') == want, 'CAST AS TEXT')
    order = sorted(model, key=functools.cmp_to_key(lambda a, b: compare(model[a], model[b]) or (a > b) - (a < b)))
    check([r[0] for r in rows(db, 'SELECT id FROM d WHERE id > 0 ORDER BY j, id')] == order, 'jsonb order')
    check([r[0] for r in rows(db, 'SELECT id FROM d WHERE id > 0 ORDER BY j DESC, id')] ==
          sorted(model, key=functools.cmp_to_key(lambda a, b: compare(model[b], model[a]) or (a > b) - (a < b))),
          'descending')
    classes = {}
    for i, v in model.items():
        classes.setdefault(identity(v), []).append(i)
    groups = sorted(sorted(ids) for ids in classes.values())
    got = sorted(sorted(int(x) for x in r[0].split(','))
                 for r in rows(db, "SELECT string_agg(CAST(id AS TEXT), ',') FROM d WHERE id > 0 GROUP BY j"))
    check(got == groups, 'grouped by value: %d groups' % len(groups))
    check(rows(db, 'SELECT count(DISTINCT j) FROM d') == [(len(groups),)], 'DISTINCT')
    # Equal across spellings: each row finds its class through =.
    for i in rng.sample(sorted(model), 40):
        found = sorted(r[0] for r in rows(db, "SELECT id FROM d WHERE j = CAST((SELECT t FROM d WHERE id = %d) "
                                              "AS JSONB)" % i))
        check(found == sorted(classes[identity(model[i])]), ('=', i))
        found = sorted(r[0] for r in db.execute('SELECT id FROM d WHERE j = ?', (model_text(model[i]),)))
        check(found == sorted(classes[identity(model[i])]), ('= ?', i))
    # The SQL/JSON functions read the document as written.
    for i in sorted(model):
        v = model[i]
        if isinstance(v, tuple) and members(v):
            k, x = members(v)[0]
            if isinstance(x, (Num, str)) and '"' not in k and '\\' not in k and "'" not in k and k.isidentifier():
                got = db.execute("SELECT JSON_VALUE(j, '$.%s') FROM d WHERE id = ?" % k, (i,))[0][0]
                check(got == (x.spelling if isinstance(x, Num) else x), ('JSON_VALUE', i, k, got))
        kind = 'OBJECT' if isinstance(v, tuple) else 'ARRAY' if isinstance(v, list) else 'SCALAR'
        check(db.execute('SELECT j IS JSON %s FROM d WHERE id = ?' % kind, (i,)) == [(True,)], ('IS JSON', i))
    db.execute('CREATE INDEX dj ON d(j)')
    for i in rng.sample(sorted(model), 20):
        found = sorted(r[0] for r in db.execute('SELECT id FROM d WHERE j = ?', (model_text(model[i]),)))
        check(found == sorted(classes[identity(model[i])]), ('indexed =', i))
    db.close()
    print('jsonb: %d documents printed, ordered and grouped as PostgreSQL does (%d classes)' %
          (len(model), len(groups)))
    return path, model, want


def model_text(v):
    """A document's text from the model (compact)."""
    if isinstance(v, Num):
        return v.spelling
    if isinstance(v, list):
        return '[' + ','.join(model_text(x) for x in v) + ']'
    if isinstance(v, tuple):
        return '{' + ','.join(json.dumps(k) + ':' + model_text(x) for k, x in v[1]) + '}'
    return json.dumps(v)


def stores(dsadb, binary, root, path, model, want):
    # Reopened, and through a paged reader.
    db = dsadb.connect(live=path)
    check(rows(db, 'SELECT id, j FROM d WHERE id > 0 ORDER BY id') == want, 'reopened')
    db.vacuum_indexed()
    db.close()
    r = dsadb.connect(live=path, reader=True)
    check(rows(r, 'SELECT id, j FROM d WHERE id > 0 ORDER BY id') == want, 'a paged reader')
    r.close()
    # A base backup brought forward by the archive.
    db = dsadb.connect(live=path)
    backup = os.path.join(root, 'backup')
    db.backup(backup)
    archive = os.path.join(root, 'archive')
    db.archive(archive)
    db.execute("""INSERT INTO d VALUES (1001, '{"later": [1, 2.50, "three"]}', NULL)""")
    db.execute("""UPDATE d SET j = '{"changed": true}' WHERE id = 1""")
    after = rows(db, 'SELECT id, j FROM d ORDER BY id')
    db.close()
    b = dsadb.connect(live=backup)
    b.recover(archive)
    check(rows(b, 'SELECT id, j FROM d ORDER BY id') == after, 'a backup brought forward by the archive')
    b.close()
    # A dump, loaded by the command line tool.
    db = dsadb.connect(live=path)
    dump = db.dump()
    db.close()
    script = os.path.join(root, 'dump.sql')
    with open(script, 'w', encoding='utf-8') as f:
        f.write(dump)
    snap = os.path.join(root, 'loaded.db')
    with open(script, 'rb') as f:
        done = subprocess.run([binary, '--save', snap], stdin=f, capture_output=True)
    check(done.returncode == 0, done.stderr.decode(errors='replace'))
    loaded = dsadb.connect(load=snap)
    check(rows(loaded, 'SELECT id, j FROM d ORDER BY id') == after, 'a dump loaded')
    check(loaded.execute("SELECT data_type FROM information_schema.columns WHERE table_name = 'd' "
                         "AND column_name = 'j'") == [('jsonb',)], 'still jsonb')
    loaded.close()
    # COPY out and back in.
    db = dsadb.connect(live=path)
    out = os.path.join(root, 'd.csv')
    db.execute("COPY (SELECT id, j FROM d ORDER BY id) TO '%s' (FORMAT csv)" % out)
    db.execute('CREATE TABLE c(id INTEGER, j JSONB)')
    db.execute("COPY c FROM '%s' (FORMAT csv)" % out)
    check(rows(db, 'SELECT id, j FROM c ORDER BY id') == after, 'COPY out and in')
    db.close()
    print('jsonb: through the store, a paged reader, the archive, a dump and COPY')


def fuzz(dsadb, rng):
    db = dsadb.connect()
    marks = '{}[]",:\\ 0-.eEtfnu\x01é\ud83d'
    accepted = refused = 0
    for _ in range(3000):
        text, _ = text_of(rng)
        chars = list(text)
        for _ in range(rng.randint(1, 3)):
            at = rng.randint(0, len(chars))
            k = rng.random()
            if k < 0.4 and at < len(chars):
                chars[at] = rng.choice(marks)
            elif k < 0.7 and at < len(chars):
                del chars[at]
            else:
                chars.insert(at, rng.choice(marks))
        text = ''.join(chars)
        try:
            text.encode('utf-8')
        except UnicodeEncodeError:
            continue
        try:
            want = pg_text(strict(text))
        except Bad:
            want = None
        try:
            got = db.execute('SELECT CAST(CAST(? AS JSONB) AS TEXT)', (text,))[0][0]
        except dsadb.Error as e:
            check(want is None and e.sqlstate == '22P02', ('refused', text, e, want))
            refused += 1
            continue
        check(got == want, ('accepted', text, got, want))
        accepted += 1
    # Errors.
    for sql, state in (("SELECT CAST('{' AS JSONB)", '22P02'), ("SELECT CAST(1 AS JSONB)", '42804'),
                       ("CREATE TABLE a(j JSONB ARRAY)", '42804')):
        try:
            db.execute(sql)
            check(False, sql)
        except dsadb.Error as e:
            check(e.sqlstate == state, (sql, e.sqlstate))
    db.close()
    print('jsonb: %d changed texts accepted and %d refused, as a strict reader takes them' % (accepted, refused))


def main():
    module, binary = sys.argv[1:3]
    spec = importlib.util.spec_from_file_location('dsadb', module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    rng = random.Random(int(os.environ.get('JSONB_SEED', '20261220')))
    root = tempfile.mkdtemp(prefix='dsadb-jsonb-')
    try:
        path, model, want = documents(dsadb, root, rng)
        stores(dsadb, binary, root, path, model, want)
        fuzz(dsadb, rng)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print('jsonb: %d checks passed' % CHECKS[0])


if __name__ == '__main__':
    main()
