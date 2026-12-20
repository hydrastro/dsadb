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


def top_compare(a, b):
    """The order of documents: PostgreSQL keeps a scalar document as an
    array of one, so an empty array sorts below every scalar, at the top
    alone."""
    def empty(v):
        return isinstance(v, list) and not v

    def scalar(v):
        return not isinstance(v, (list, tuple))
    if empty(a) and scalar(b):
        return -1
    if empty(b) and scalar(a):
        return 1
    return compare(a, b)


def identity(v):
    """Equal documents' common key."""
    if isinstance(v, Num):
        return ('n', v.value.normalize() if v.value else Decimal(0))
    if isinstance(v, list):
        return ('a', tuple(identity(x) for x in v))
    if isinstance(v, tuple):
        return ('o', tuple((k, identity(x)) for k, x in members(v)))
    return ('s', v) if isinstance(v, str) else ('v', v)


# ---- the model of the operators and functions: PostgreSQL's ------------------

SQLNULL = object()      # an SQL NULL, apart from JSON's null
INT_MIN, INT_MAX = -2 ** 31, 2 ** 31 - 1


class Refused(Exception):
    def __init__(self, state):
        Exception.__init__(self, state)
        self.state = state


def is_object(v):
    return isinstance(v, tuple)


def composite(v):
    return isinstance(v, (list, tuple))


def kind_of(v):
    return 'object' if is_object(v) else 'array' if isinstance(v, list) else 'scalar'


def size_of(v):
    return len(members(v)) if is_object(v) else len(v)


def obj(pairs):
    return ('object', list(pairs))


def position(step):
    """A path step as PostgreSQL's strtoint reads it, or None."""
    i, n = 0, len(step)
    while i < n and step[i] in ' \t\n\v\f\r':
        i += 1
    j = i
    if j < n and step[j] in '+-':
        j += 1
    if j == n or any(c not in '0123456789' for c in step[j:]):
        return None
    value = int(step[i:])
    return value if INT_MIN <= value <= INT_MAX else None


def member(v, key):
    for k, x in members(v):
        if k == key:
            return x
    return SQLNULL


def element(v, at):
    n = len(v)
    if at < 0:
        if at < -n:
            return SQLNULL
        at += n
    return v[at] if at < n else SQLNULL


def as_text(v):
    if v is SQLNULL or v is None:
        return SQLNULL
    return v if isinstance(v, str) else pg_text(v)


def get(v, key):
    """-> by text or position (an int)."""
    if isinstance(key, str):
        return member(v, key) if is_object(v) else SQLNULL
    if isinstance(v, list):
        return element(v, key)
    if is_object(v):
        return SQLNULL
    return v if key in (0, -1) else SQLNULL


def path_get(v, steps):
    if any(x is None for x in steps):
        return SQLNULL
    for step in steps:
        if is_object(v):
            v = member(v, step)
        elif isinstance(v, list):
            at = position(step)
            v = SQLNULL if at is None else element(v, at)
        else:
            return SQLNULL
        if v is SQLNULL:
            return v
    return v


def same_scalar(a, b):
    return not composite(a) and not composite(b) and compare(a, b) == 0


def contains(a, b, top=True):
    if not composite(b):
        if not composite(a):
            return same_scalar(a, b)
        return top and isinstance(a, list) and any(same_scalar(x, b) for x in a)
    if kind_of(a) != kind_of(b):
        return False
    if is_object(b):
        mine = dict(members(a))
        theirs = members(b)
        if len(theirs) > len(mine):
            return False
        for k, y in theirs:
            if k not in mine:
                return False
            x = mine[k]
            if composite(y):
                if kind_of(x) != kind_of(y) or not contains(x, y, False):
                    return False
            elif not same_scalar(x, y):
                return False
        return True
    for y in b:
        if composite(y):
            found = any(kind_of(x) == kind_of(y) and contains(x, y, False) for x in a)
        else:
            found = any(same_scalar(x, y) for x in a)
        if not found:
            return False
    return True


def exists(v, key):
    if is_object(v):
        return member(v, key) is not SQLNULL
    if isinstance(v, list):
        return any(isinstance(x, str) and not isinstance(x, bool) and x == key for x in v)
    return isinstance(v, str) and v == key


def concat(a, b):
    if is_object(a) and is_object(b):
        merged = dict(members(a))
        merged.update(dict(members(b)))
        return obj(merged.items())
    return (a if isinstance(a, list) else [a]) + (b if isinstance(b, list) else [b])


def delete(v, key):
    """jsonb - text, - text[] (a list) and - integer."""
    if not composite(v):
        raise Refused('22023')
    if isinstance(key, int):
        if is_object(v):
            raise Refused('22023')
        n = len(v)
        if key < 0:
            key = n if -key > n else n + key
        return v if key >= n else v[:key] + v[key + 1:]
    keys = set(k for k in (key if isinstance(key, list) else [key]) if k is not None)
    if is_object(v):
        return obj((k, x) for k, x in members(v) if k not in keys)
    return [x for x in v if not (isinstance(x, str) and x in keys)]


def set_path(v, path, level, value, how):
    """PostgreSQL's setPath: how is create, replace, before, after or
    delete."""
    if path[level] is None:
        raise Refused('22004')
    last = level == len(path) - 1
    creates = how in ('create', 'before', 'after')
    if is_object(v):
        out, found = [], False
        for k, x in members(v):
            if k != path[level]:
                out.append((k, x))
                continue
            found = True
            if last:
                if how in ('before', 'after'):
                    raise Refused('22023')
                if how != 'delete':
                    out.append((k, value))
            else:
                out.append((k, set_path(x, path, level + 1, value, how)))
        if not found and last and creates:
            out.append((path[level], value))
        return obj(out)
    if not isinstance(v, list):
        return v
    at = position(path[level])
    if at is None:
        raise Refused('22P02')
    n, front = len(v), False
    if at < 0:
        if -at > n:
            front = True
        else:
            at += n
    out, done = [], False
    if (front or not n) and last and creates:
        out.append(value)
        done = True
    for i, x in enumerate(v):
        if front or i != at:
            out.append(x)
            continue
        done = True
        if not last:
            out.append(set_path(x, path, level + 1, value, how))
            continue
        if how == 'before':
            out.append(value)
        if how in ('before', 'after'):
            out.append(x)
        if how in ('create', 'replace', 'after'):
            out.append(value)
    if not done and last and creates:
        out.append(value)
    return out


def jsonb_set(v, path, value, create=True):
    if not composite(v):
        raise Refused('22023')
    if (not size_of(v) and not create) or not path:
        return v
    return set_path(v, path, 0, value, 'create' if create else 'replace')


def jsonb_insert(v, path, value, after=False):
    if not composite(v):
        raise Refused('22023')
    if not path:
        return v
    return set_path(v, path, 0, value, 'after' if after else 'before')


def delete_path(v, path):
    if not composite(v):
        raise Refused('22023')
    if not size_of(v) or not path:
        return v
    return set_path(v, path, 0, None, 'delete')


def strip_nulls(v):
    if is_object(v):
        return obj((k, strip_nulls(x)) for k, x in members(v) if x is not None)
    if isinstance(v, list):
        return [strip_nulls(x) for x in v]
    return v


def pretty(v, level=0):
    pad = '    '
    if not composite(v):
        return pg_text(v)
    items = (['%s: %s' % (quote(k), pretty(x, level + 1)) for k, x in members(v)] if is_object(v)
             else [pretty(x, level + 1) for x in v])
    head, tail = ('{', '}') if is_object(v) else ('[', ']')
    inner = ''.join(('\n' if i == 0 else ',\n') + pad * (level + 1) + item for i, item in enumerate(items))
    return head + inner + '\n' + pad * level + tail


def type_of(v):
    if v is None:
        return 'null'
    if isinstance(v, bool):
        return 'boolean'
    if isinstance(v, Num):
        return 'number'
    if isinstance(v, str):
        return 'string'
    return 'array' if isinstance(v, list) else 'object'


def array_length(v):
    if not isinstance(v, list):
        raise Refused('22023')
    return len(v)


# SQL values for the builders: ('int', 5), ('text', s), ('bool', b),
# ('null',), ('dec', '1.50') and ('jsonb', model).
def sql_literal(x):
    if x[0] == 'int':
        return str(x[1])
    if x[0] == 'text':
        return "CAST('%s' AS TEXT)" % x[1].replace("'", "''")
    if x[0] == 'bool':
        return 'TRUE' if x[1] else 'FALSE'
    if x[0] == 'null':
        return 'CAST(NULL AS INTEGER)'
    if x[0] == 'dec':
        return x[1]
    return document_literal(x[1])


def json_of(x):
    if x[0] in ('int', 'dec'):
        return Num(str(x[1]))
    if x[0] in ('text', 'bool'):
        return x[1]
    if x[0] == 'null':
        return None
    return x[1]


def key_of(x):
    if x[0] == 'null':
        raise Refused('22023')
    if x[0] == 'jsonb':
        raise Refused('22023')
    if x[0] == 'bool':
        return 'true' if x[1] else 'false'
    return str(x[1])


def document_literal(v):
    return "CAST('%s' AS JSONB)" % model_text(v).replace("'", "''")


def path_literal(steps):
    if not steps:
        return "CAST('{}' AS TEXT ARRAY)"
    return 'ARRAY[%s]' % ', '.join('CAST(NULL AS TEXT)' if x is None else "'%s'" % x.replace("'", "''")
                                   for x in steps)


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
    order = sorted(model, key=functools.cmp_to_key(lambda a, b: top_compare(model[a], model[b]) or (a > b) - (a < b)))
    check([r[0] for r in rows(db, 'SELECT id FROM d WHERE id > 0 ORDER BY j, id')] == order, 'jsonb order')
    check([r[0] for r in rows(db, 'SELECT id FROM d WHERE id > 0 ORDER BY j DESC, id')] ==
          sorted(model, key=functools.cmp_to_key(lambda a, b: top_compare(model[b], model[a]) or (a > b) - (a < b))),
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


def keys_in(v, out):
    if is_object(v):
        for k, x in members(v):
            out.append(k)
            keys_in(x, out)
    elif isinstance(v, list):
        for x in v:
            keys_in(x, out)
    return out


def random_step(rng, v):
    # A key from the document, but none with a NUL, which SQL text can't hold.
    found = [k for k in keys_in(v, []) if '\x00' not in k]
    k = rng.random()
    if found and k < 0.4:
        return rng.choice(found)
    if k < 0.6:
        return rng.choice(KEYS)
    if k < 0.9:
        return str(rng.randint(-4, 4))
    return rng.choice([' 1', '+0', '01', '1x', '', '2147483647', '-2147483648', '99999999999'])


def random_path(rng, v):
    return [None if rng.random() < 0.04 else random_step(rng, v) for _ in range(rng.randint(0, 4))]


def random_sql(rng, depth=0):
    k = rng.randrange(7)
    if k == 0:
        return ('int', rng.randint(-50, 50))
    if k == 1:
        return ('text', rng.choice(KEYS + ['', 'two words', 'q"uote', 'back\\slash']))
    if k == 2:
        return ('bool', rng.random() < 0.5)
    if k == 3:
        return ('null',)
    if k == 4:
        return ('dec', rng.choice(['1.50', '-0.001', '12345.6789', '0.0']))
    return ('jsonb', document(rng))


def document(rng):
    """A random document, a container more often than not."""
    for _ in range(3):
        v = strict(text_of(rng)[0])
        if composite(v):
            break
    return v


def operation(rng):
    """A random operator or function: its SQL and the model's result, a
    thunk that may raise Refused."""
    v, w = document(rng), document(rng)
    if rng.random() < 0.3 and composite(v):
        # Often a part of the first, to contain or be found.
        parts = [x for _, x in members(v)] if is_object(v) else list(v)
        if parts:
            w = rng.choice(parts) if rng.random() < 0.5 else v
    a, b = document_literal(v), document_literal(w)
    k = rng.randrange(25)
    if k == 0:
        key = random_step(rng, v)
        return '%s -> %s' % (a, "'%s'" % key.replace("'", "''")), lambda: ('doc', get(v, key))
    if k == 1:
        at = rng.randint(-4, 4)
        return '%s -> %d' % (a, at), lambda: ('doc', get(v, at))
    if k == 2:
        key = random_step(rng, v)
        return '%s ->> %s' % (a, "'%s'" % key.replace("'", "''")), lambda: ('text', as_text(get(v, key)))
    if k == 3:
        at = rng.randint(-4, 4)
        return '%s ->> %d' % (a, at), lambda: ('text', as_text(get(v, at)))
    if k == 4:
        p = random_path(rng, v)
        return '%s #> %s' % (a, path_literal(p)), lambda: ('doc', path_get(v, p))
    if k == 5:
        p = random_path(rng, v)
        return '%s #>> %s' % (a, path_literal(p)), lambda: ('text', as_text(path_get(v, p)))
    if k == 6:
        return '%s @> %s' % (a, b), lambda: ('bool', contains(v, w))
    if k == 7:
        return '%s <@ %s' % (b, a), lambda: ('bool', contains(v, w))
    if k == 8:
        key = random_step(rng, v)
        return "%s ? '%s'" % (a, key.replace("'", "''")), lambda: ('bool', exists(v, key))
    if k in (9, 10):
        keys = [None if rng.random() < 0.1 else random_step(rng, v) for _ in range(rng.randint(0, 3))]
        live = [x for x in keys if x is not None]
        if k == 9:
            return '%s ?| %s' % (a, path_literal(keys)), lambda: ('bool', any(exists(v, x) for x in live))
        return '%s ?& %s' % (a, path_literal(keys)), lambda: ('bool', all(exists(v, x) for x in live))
    if k == 11:
        return '%s || %s' % (a, b), lambda: ('doc', concat(v, w))
    if k == 12:
        key = random_step(rng, v)
        return "%s - '%s'" % (a, key.replace("'", "''")), lambda: ('doc', delete(v, key))
    if k == 13:
        at = rng.randint(-4, 4)
        return '%s - %d' % (a, at), lambda: ('doc', delete(v, at))
    if k == 14:
        keys = [None if rng.random() < 0.1 else random_step(rng, v) for _ in range(rng.randint(1, 3))]
        return '%s - %s' % (a, path_literal(keys)), lambda: ('doc', delete(v, keys))
    if k == 15:
        p = random_path(rng, v)
        return '%s #- %s' % (a, path_literal(p)), lambda: ('doc', delete_path(v, p))
    if k in (16, 17):
        p = random_path(rng, v)
        flag = rng.choice([None, True, False])
        name = 'jsonb_set' if k == 16 else 'jsonb_insert'
        sql = '%s(%s, %s, %s%s)' % (name, a, path_literal(p), b, '' if flag is None else ', %s' % flag)
        if k == 16:
            return sql, lambda: ('doc', jsonb_set(v, p, w, True if flag is None else flag))
        return sql, lambda: ('doc', jsonb_insert(v, p, w, bool(flag)))
    if k == 18:
        return 'jsonb_strip_nulls(%s)' % a, lambda: ('doc', strip_nulls(v))
    if k == 19:
        return 'jsonb_pretty(%s)' % a, lambda: ('text', pretty(v))
    if k == 20:
        return 'jsonb_typeof(%s)' % a, lambda: ('text', type_of(v))
    if k == 21:
        return 'jsonb_array_length(%s)' % a, lambda: ('int', array_length(v))
    if k == 22:
        steps = [random_step(rng, v) for _ in range(rng.randint(1, 3))]
        name = rng.choice(['jsonb_extract_path', 'jsonb_extract_path_text'])
        sql = '%s(%s, %s)' % (name, a, ', '.join("'%s'" % x.replace("'", "''") for x in steps))
        if name == 'jsonb_extract_path':
            return sql, lambda: ('doc', path_get(v, steps))
        return sql, lambda: ('text', as_text(path_get(v, steps)))
    if k == 23:
        args = [random_sql(rng) for _ in range(rng.randint(0, 4))]
        if rng.random() < 0.5:
            def built():
                return ('doc', [json_of(x) for x in args])
            return 'jsonb_build_array(%s)' % ', '.join(sql_literal(x) for x in args), built
        pairs = [(args[i], args[i + 1]) for i in range(0, len(args) - 1, 2)]
        for i, (key, x) in enumerate(pairs):
            if rng.random() < 0.85:
                pairs[i] = (('text', random_step(rng, v)), x)

        def built():
            return ('doc', obj((key_of(key), json_of(x)) for key, x in pairs))
        return 'jsonb_build_object(%s)' % ', '.join(sql_literal(key) + ', ' + sql_literal(x) for key, x in pairs), built
    x = random_sql(rng)
    return 'to_jsonb(%s)' % sql_literal(x), lambda: ('doc', SQLNULL if x[0] == 'null' else json_of(x))


def expected(result):
    tag, value = result
    if value is SQLNULL:
        return None
    return pg_text(value) if tag == 'doc' else value


def operators(dsadb, rng):
    db = dsadb.connect()
    errors = 0
    for _ in range(3000):
        sql, thunk = operation(rng)
        try:
            want = expected(thunk())
        except Refused as e:
            want = e
        try:
            got = db.execute('SELECT ' + sql)[0][0]
        except dsadb.Error as e:
            check(isinstance(want, Refused) and e.sqlstate == want.state, (sql, e.sqlstate, str(e), want))
            errors += 1
            continue
        check(not isinstance(want, Refused) and got == want, (sql, got, want))
    # The same over a table's rows, nulls among them, and with parameters.
    db.execute('CREATE TABLE o(id INTEGER PRIMARY KEY, j JSONB)')
    docs = {}
    for i in range(1, 121):
        docs[i] = document(rng)
        db.execute('INSERT INTO o VALUES (?, ?)', (i, model_text(docs[i])))
    db.execute('INSERT INTO o VALUES (0, NULL)')
    for _ in range(12):
        probe = document(rng)
        key = rng.choice(KEYS)
        at = rng.randint(-2, 2)
        p = random_path(rng, probe)
        while None in p:
            p = random_path(rng, probe)
        sql = ("SELECT id, j -> '%s', j ->> %d, j #> %s, j @> %s, j ? '%s', j || %s, j - '%s', jsonb_typeof(j), "
               "jsonb_strip_nulls(j) FROM o ORDER BY id" %
               (key.replace("'", "''"), at, path_literal(p), document_literal(probe), key.replace("'", "''"),
                document_literal(probe), key.replace("'", "''")))
        want = [(0,) + (None,) * 9]
        for i in sorted(docs):
            v = docs[i]
            try:
                removed = pg_text(delete(v, key))
            except Refused:
                removed = 'refused'
            want.append((i, expected(('doc', get(v, key))), expected(('text', as_text(get(v, at)))),
                         expected(('doc', path_get(v, p))), contains(v, probe), exists(v, key),
                         pg_text(concat(v, probe)), removed, type_of(v), pg_text(strip_nulls(v))))
        if any(r[7] == 'refused' for r in want):
            # A scalar's row refuses the whole query.
            try:
                rows(db, sql)
                check(False, ('a scalar refused', sql))
            except dsadb.Error as e:
                check(e.sqlstate == '22023', ('a scalar refused', sql, e.sqlstate))
            sql = sql.replace('FROM o', "FROM o WHERE jsonb_typeof(j) IN ('object', 'array') OR j IS NULL")
            want = [r for r in want if r[7] != 'refused']
        check(rows(db, sql) == want, ('over the table', sql))
        found = sorted(r[0] for r in db.execute('SELECT id FROM o WHERE j @> ?', (model_text(probe),)))
        check(found == sorted(i for i in docs if contains(docs[i], probe)), ('@> ?', model_text(probe)))
        found = sorted(r[0] for r in db.execute('SELECT id FROM o WHERE j ? ?', (key,)))
        check(found == sorted(i for i in docs if exists(docs[i], key)), ('? ?', key))
    db.close()
    print('jsonb: 3000 operators and functions as PostgreSQL\'s (%d refused alike), and over a table' % errors)


def sets_and_aggregates(dsadb, rng):
    """jsonb_array_elements[_text], jsonb_each[_text] and jsonb_object_keys
    in FROM, laterally over a table and in the select list; jsonb_agg and
    jsonb_object_agg over groups, ordered and DISTINCT."""
    db = dsadb.connect()
    db.execute('CREATE TABLE s(id INTEGER PRIMARY KEY, g INTEGER, j JSONB)')
    docs = {}
    for i in range(1, 81):
        docs[i] = document(rng)
        db.execute('INSERT INTO s VALUES (?, ?, ?)', (i, i % 4, model_text(docs[i])))
    db.execute('INSERT INTO s VALUES (0, 0, NULL)')
    arrays = sorted(i for i in docs if isinstance(docs[i], list))
    objects = sorted(i for i in docs if is_object(docs[i]))
    kind = "jsonb_typeof(s.j) = '%s'"
    # Laterally, in order: an array's elements, an object's members by key.
    got = rows(db, 'SELECT s.id, e.ordinality, e.value FROM s, jsonb_array_elements(s.j) WITH ORDINALITY AS e '
                   'WHERE %s ORDER BY s.id, e.ordinality' % (kind % 'array'))
    want = [(i, n + 1, pg_text(x)) for i in arrays for n, x in enumerate(docs[i])]
    check(got == want, 'jsonb_array_elements')
    got = rows(db, 'SELECT s.id, e.value FROM s CROSS JOIN LATERAL jsonb_array_elements_text(s.j) AS e '
                   'WHERE %s' % (kind % 'array'))
    check(sorted(got, key=repr) == sorted([(i, expected(('text', as_text(x)))) for i in arrays for x in docs[i]],
                                          key=repr), 'jsonb_array_elements_text')
    got = rows(db, 'SELECT s.id, e.key, e.value FROM s, jsonb_each(s.j) WITH ORDINALITY AS e '
                   'WHERE %s ORDER BY s.id, e.ordinality' % (kind % 'object'))
    want = [(i, k, pg_text(x)) for i in objects for k, x in members(docs[i])]
    check(got == want, 'jsonb_each, in key order')
    got = rows(db, 'SELECT s.id, e.key, e.value FROM s, jsonb_each_text(s.j) WITH ORDINALITY AS e '
                   'WHERE %s ORDER BY s.id, e.ordinality' % (kind % 'object'))
    check(got == [(i, k, expected(('text', as_text(x)))) for i in objects for k, x in members(docs[i])],
          'jsonb_each_text')
    got = rows(db, 'SELECT s.id, k FROM s, jsonb_object_keys(s.j) WITH ORDINALITY AS o(k, n) '
                   'WHERE %s ORDER BY s.id, o.n' % (kind % 'object'))
    check(got == [(i, k) for i in objects for k, _ in members(docs[i])], 'jsonb_object_keys')
    # In the select list, a row for each.
    for i in rng.sample(arrays, min(5, len(arrays))):
        got = rows(db, 'SELECT jsonb_array_elements(j) FROM s WHERE id = %d' % i)
        check(sorted(got, key=repr) == sorted([(pg_text(x),) for x in docs[i]], key=repr), ('select list', i))
    for i in rng.sample(objects, min(5, len(objects))):
        got = rows(db, 'SELECT jsonb_object_keys(j) FROM s WHERE id = %d' % i)
        check(sorted(got) == sorted((k,) for k, _ in members(docs[i])), ('select list keys', i))
    # Refused as PostgreSQL refuses them; NULL gives no rows.
    for sql, state in (("SELECT * FROM jsonb_array_elements('5')", '22023'),
                       ("SELECT * FROM jsonb_array_elements('{}')", '22023'),
                       ("SELECT * FROM jsonb_each('[]')", '22023'),
                       ("SELECT * FROM jsonb_object_keys('\"s\"')", '22023')):
        try:
            db.execute(sql)
            check(False, sql)
        except dsadb.Error as e:
            check(e.sqlstate == state, (sql, e.sqlstate))
    check(rows(db, 'SELECT * FROM jsonb_array_elements(NULL)') == [], 'NULL: no rows')
    # Aggregates: grouped, ordered, filtered, DISTINCT, and over no rows.
    got = rows(db, 'SELECT g, jsonb_agg(j ORDER BY id DESC), jsonb_object_agg(CAST(id AS TEXT), j ORDER BY id) '
                   'FROM s GROUP BY g ORDER BY g')
    check([r[0] for r in got] == [0, 1, 2, 3], 'four groups')
    for g, a, o in got:
        ids = sorted((i for i in docs if i % 4 == g), reverse=True)
        check(a == pg_text([docs[i] for i in ids] + ([None] if g == 0 else [])), ('jsonb_agg', g))
        check(o == pg_text(obj([(str(i), docs[i]) for i in ids] + ([('0', None)] if g == 0 else []))),
              ('jsonb_object_agg', g))
    check(rows(db, 'SELECT jsonb_agg(j) FROM s WHERE id < 0') == [(None,)], 'no rows: NULL')
    got = rows(db, 'SELECT jsonb_agg(g ORDER BY g) FILTER (WHERE id > 40), jsonb_agg(DISTINCT g) FROM s')
    check(got == [(pg_text([Num(str(i % 4)) for i in sorted(i % 4 for i in docs if i > 40)]),
                   pg_text([Num(str(g)) for g in range(4)]))], 'FILTER and DISTINCT')
    got = rows(db, "SELECT jsonb_object_agg(k, v) FROM (VALUES ('a', 1), ('b', NULL), ('a', 3)) AS t(k, v)")
    check(got == [('{"a": 3, "b": null}',)], 'a later key replaces an earlier one')
    try:
        db.execute('SELECT jsonb_object_agg(CAST(NULL AS TEXT), 1)')
        check(False, 'a NULL key')
    except dsadb.Error as e:
        check(e.sqlstate == '22023', ('a NULL key', e.sqlstate))
    # The round trip: a document's members back into it.
    for i in rng.sample(objects, min(10, len(objects))):
        got = rows(db, 'SELECT jsonb_object_agg(e.key, e.value) FROM s, jsonb_each(s.j) AS e WHERE s.id = %d' % i)
        check(got == [(pg_text(docs[i]) if members(docs[i]) else None,)], ('each and back', i))
    db.close()
    print('jsonb: %d arrays and %d objects through the set-returning functions, and the aggregates' %
          (len(arrays), len(objects)))


def index(dsadb, rng):
    """A JSONB index answering @>, ?, ?| and ?&: the rows a scan finds,
    as rows are written between the queries, under EXPLAIN's plan."""
    db = dsadb.connect()
    db.execute('CREATE TABLE x(id INTEGER PRIMARY KEY, j JSONB)')
    docs = {}
    for i in range(1, 301):
        docs[i] = document(rng)
        db.execute('INSERT INTO x VALUES (?, ?)', (i, model_text(docs[i])))
    db.execute('CREATE INDEX xj ON x USING GIN (j)')
    queries = 0
    next_id = 301
    for round_ in range(400):
        # Writes the index folds in at its next query.
        k = rng.random()
        if k < 0.15:
            docs[next_id] = document(rng)
            db.execute('INSERT INTO x VALUES (?, ?)', (next_id, model_text(docs[next_id])))
            next_id += 1
        elif k < 0.3 and docs:
            i = rng.choice(sorted(docs))
            docs[i] = document(rng)
            db.execute('UPDATE x SET j = ? WHERE id = ?', (model_text(docs[i]), i))
        elif k < 0.35 and docs:
            i = rng.choice(sorted(docs))
            del docs[i]
            db.execute('DELETE FROM x WHERE id = ?', (i,))
        # A probe from a document, or made up.
        source = docs[rng.choice(sorted(docs))] if docs and rng.random() < 0.7 else document(rng)
        kind = rng.randrange(4)
        if kind == 0:
            probe = source
            if composite(source) and rng.random() < 0.7:
                parts = members(source) if is_object(source) else list(source)
                if parts:
                    pick = rng.sample(parts, rng.randint(1, len(parts)))
                    probe = obj(pick) if is_object(source) else pick
            sql, param = 'SELECT id FROM x WHERE j @> ? ORDER BY id', model_text(probe)
            want = sorted(i for i in docs if contains(docs[i], probe))
        elif kind == 1:
            key = random_step(rng, source)
            sql, param = 'SELECT id FROM x WHERE j ? ? ORDER BY id', key
            want = sorted(i for i in docs if exists(docs[i], key))
        else:
            ks = [random_step(rng, source) for _ in range(rng.randint(1, 3))]
            op = '?|' if kind == 2 else '?&'
            sql = 'SELECT id FROM x WHERE j %s %s ORDER BY id' % (op, path_literal(ks))
            param = None
            test = any if kind == 2 else all
            want = sorted(i for i in docs if test(exists(docs[i], x) for x in ks))
        got = [r[0] for r in (db.execute(sql, (param,)) if param is not None else db.execute(sql))]
        check(got == want, (sql, param, len(got), len(want)))
        queries += 1
        if round_ % 50 == 0:
            plan = db.execute('EXPLAIN ' + sql, (param,)) if param is not None else db.execute('EXPLAIN ' + sql)
            check('JSONB SEARCH USING INDEX xj' in plan[0][0], ('the index answers', plan))
            check(db.integrity_check() is None, 'integrity')
    check(rows(db, "SELECT inverted_built FROM dsadb_indexes WHERE indexname = 'xj'") == [(True,)], 'built')
    db.close()
    print('jsonb: %d searches through a JSONB index, as rows change, find what a scan finds' % queries)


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
        operators(dsadb, rng)
        sets_and_aggregates(dsadb, rng)
        index(dsadb, rng)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print('jsonb: %d checks passed' % CHECKS[0])


if __name__ == '__main__':
    main()
