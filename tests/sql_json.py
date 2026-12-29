#!/usr/bin/env python3
"""Exercise the documented SQL/JSON subset through the API and CLI."""
import ctypes as C
from decimal import Decimal
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from windows import Batch, Engine


def quote(text):
    return "'" + text.replace("'", "''") + "'"


def check(db, sql, expected):
    got = db.run(sql)
    assert got == expected, (sql, got, expected)


def error(db, sql, state):
    got = db.run(sql)
    assert got[0] == "error", (sql, got)
    err = db.lib.db_last_error(db.db).contents
    assert err.sqlstate.decode() == state, (sql, got, state)


def api(library):
    db = Engine(library)
    check(db, """SELECT JSON_EXISTS('{"a":[null,false]}','$.a[0]'),
          JSON_EXISTS('{"a":[null,false]}','$.a[2]'), JSON_EXISTS('{}','$'),
          JSON_VALUE('[null]','$[0]' ERROR ON EMPTY), JSON_EXISTS(NULL,'$'),
          JSON_VALUE('[]',NULL), JSON_VALUE('true','$')""",
          [(True, False, True, None, None, None, "true")])
    check(db, """SELECT JSON_VALUE('{"a":1,"a":2}','$.a' RETURNING SMALLINT),
          JSON_EXISTS('{"a":{"b":1},"a":{}}','$.a.b'),
          JSON_VALUE('{"a":1e4}','$.a' RETURNING DOUBLE PRECISION),
          JSON_VALUE('{"n":"3.145"}','$.n' RETURNING DECIMAL(8,2)),
          JSON_VALUE('9223372036854775807','$' RETURNING BIGINT),
          JSON_VALUE('true','$' RETURNING BOOLEAN)""",
          [(2, False, 10000.0, Decimal("3.15"), Decimal("9223372036854775807"), True)])
    check(db, """SELECT JSON_VALUE('{"a":"ab"}','$.a' RETURNING CHAR(3)),
          JSON_VALUE('{"a":"ééé"}','$.a' RETURNING VARCHAR(2)),
          JSON_VALUE('"x"','$' RETURNING INTEGER), JSON_VALUE('32768','$' RETURNING SMALLINT)""",
          [("ab ", "éé", None, None)])
    check(db, r"""SELECT JSON_VALUE('{"\uD83D\uDE00":"a\u0000\t\n\b\f\r\/\"\\é"}','$."\uD83D\uDE00"'),
          JSON_VALUE('{"a.b":42,"":9}','$."a.b"'), JSON_VALUE('{"":9}','$.""')""",
          [('a\0\t\n\b\f\r/"\\é', '42', '9')])
    check(db, """SELECT JSON_EXISTS('[1,]','$'), JSON_EXISTS('[1,]','$' TRUE ON ERROR),
          JSON_EXISTS('[1,]','$' UNKNOWN ON ERROR), JSON_EXISTS('[1,]','$' FALSE ON ERROR),
          JSON_VALUE('{"x":1,"z":[1,]}','$.x'), JSON_VALUE('{"a":[]}','$.a'),
          JSON_VALUE('{"a":null}','$.a' ERROR ON EMPTY NULL ON ERROR)""",
          [(False, True, None, False, None, None, None)])
    for invalid in ("", "01", "-01", "1e", "1.", "NaN", "1 true", "[,1]", '{"a":1,}', '{"a":1 "b":2}',
                    '"\\uD800"', '"\\uDC00"', '"\\uD800\\u0000"', '"\\u000Z"', '"\\x"', '"\\\\'):
        bad = quote(invalid)
        check(db, f"SELECT JSON_EXISTS({bad},'$'),JSON_VALUE({bad},'$')", [(False, None)])
        error(db, f"SELECT JSON_EXISTS({bad},'$' ERROR ON ERROR)", "22032")
    error(db, "SELECT JSON_VALUE('{}','$.absent' ERROR ON EMPTY)", "22035")
    error(db, "SELECT JSON_VALUE('[]','$' ERROR ON ERROR)", "2203F")
    error(db, "SELECT JSON_VALUE('9','$' RETURNING BOOLEAN ERROR ON ERROR)", "22018")
    error(db, "SELECT JSON_VALUE('" + "1" * 50 + "','$' RETURNING BIGINT ERROR ON ERROR)", "22003")
    for path in ("", "[]", "lax $.a", "$..x", "$[*]", "$[-1]", "$[]", "$.n[1 to 5]",
                 "$.a?", '$."\\uD800"', "$[18446744073709551616]"):
        error(db, f"SELECT JSON_EXISTS('[]',{quote(path)})", "22023")
    for stmt in ("SELECT JSON_VALUE(1,'$')", "SELECT JSON_EXISTS('{}',1)",
                 "SELECT JSON_VALUE('{}','$' RETURNING BINARY(1))",
                 "SELECT JSON_VALUE('{}','$' RETURNING VARCHAR(1) ARRAY)",
                 "SELECT JSON_VALUE('[]','$' NULL ON ERROR ERROR ON ERROR)",
                 "SELECT JSON_EXISTS('[]','$' ERROR ON EMPTY)"):
        assert db.run(stmt)[0] == "error", stmt
    error(db, "SELECT JSON_EXISTS('{}','$" + ".a" * 65 + "')", "54000")
    for depth, terminator in ((128, "null"), (128, ""), (129, "null"), (129, "")):
        sql = "SELECT JSON_EXISTS('" + "[" * depth + terminator + "]" * depth + "','$')"
        if depth == 128:
            check(db, sql, [(True,)])
        else:
            error(db, sql, "54001")
    check(db, "SELECT CASE WHEN FALSE THEN JSON_VALUE('[1,]','$' ERROR ON ERROR) ELSE 'ok' END", [("ok",)])

    check(db, "CREATE TABLE docs (id INT PRIMARY KEY, payload TEXT)", [])
    check(db, """INSERT INTO docs VALUES (1,'{"a":1.25}'),(2,'{"a":2.55}'),(3,'{}')""", [])
    check(db, """SELECT SUM(JSON_VALUE(payload,'$.a' RETURNING DECIMAL(8,1))),
                    SUM(JSON_VALUE(payload,'$.a' RETURNING DECIMAL(8,2))) FROM docs""",
          [(Decimal("3.9"), Decimal("3.80"))])
    check(db, """SELECT id, JSON_VALUE(payload,'$.a') FROM docs
                    WHERE JSON_EXISTS(payload,'$.a') ORDER BY id""", [(1, "1.25"), (2, "2.55")])
    check(db, """CREATE TABLE extracted AS
                    SELECT JSON_VALUE(payload,'$.a' RETURNING DECIMAL(8,2)) AS amount FROM docs""", [])
    check(db, """SELECT numeric_precision,numeric_scale FROM information_schema.columns
                    WHERE table_name='extracted' AND column_name='amount'""", [(8, 2)])
    check(db, """SELECT is_supported FROM information_schema.sql_features WHERE feature_id='T821'""", [("NO",)])

    st, lib = C.c_void_p(), db.lib
    lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.db_bind_text.restype = C.c_int
    assert lib.db_prepare(db.db, b"SELECT JSON_VALUE(?,?), JSON_EXISTS(?,'$')", C.byref(st)) == 0
    try:
        for doc, path, bad, expected in (
                (b'{"x":["\\u0000z"]}', b'$.x[0]', b'"\x00"', b'\x00z'),
                (b'{"z":"new"}', b'$.z', b'"\xff"', b'new')):
            for n, value in enumerate((doc, path, bad), 1):
                assert lib.db_bind_text(st, n, value, len(value)) == 0
            assert lib.db_execute(st) == 0
            batch = C.POINTER(Batch)()
            assert lib.db_next(st, C.byref(batch)) == 1
            first, second = batch.contents.columns[0], batch.contents.columns[1]
            assert first.valid[0] and C.string_at(first.texts[0].data, first.texts[0].size) == expected
            assert second.valid[0] and not second.integers[0]
            lib.db_reset(st)
    finally:
        lib.db_finalize(st)

    rng = random.Random(20261216)
    for i in range(160):
        values = [None, i, bool(i % 2), "é𐐀'\n\0", -i]
        rng.shuffle(values)
        doc = {"a": [{"a.b": v} for v in values]}
        index = rng.randrange(5)
        path = f'$.a[{index}]."a.b"'
        encoded = quote(json.dumps(doc, ensure_ascii=(i % 2 == 0)))
        val = values[index]
        expected = val if val is None or isinstance(val, str) else json.dumps(val)
        check(db, "SELECT JSON_VALUE(%s,%s),JSON_EXISTS(%s,%s)" %
              (encoded, quote(path), encoded, quote(path)), [(expected, True)])
    comparisons = fragments(db)
    predicates = predicate_oracle(db)
    assert lib.db_close(db.db) == 0
    return comparisons, predicates


def fragments(db):
    check(db, """SELECT JSON_QUERY('null','$'), JSON_QUERY(NULL,'$' EMPTY OBJECT ON EMPTY),
          JSON_QUERY('null',NULL EMPTY ARRAY ON EMPTY),
          JSON_QUERY('{"a":null}','$.a' ERROR ON EMPTY),
          JSON_QUERY('{"a":null}','$.missing' EMPTY ARRAY ON EMPTY),
          JSON_VALUE('null','$'), JSON_EXISTS('null','$')""",
          [("null", None, None, "null", "[]", None, True)])
    check(db, r"""SELECT JSON_QUERY(' { "x" : {"a" : [922337203685477580812345, -0.00e+17]}} ','$.x'),
          JSON_QUERY('{"\uD83D\uDE00":"\u0000\u00E9\uD801\uDC00"}','$."😀"' KEEP QUOTES ON SCALAR STRING),
          JSON_QUERY('{"é":"x\t\n\"\\\/"}','$."\u00e9"' RETURNING TEXT FORMAT JSON)""",
          [('{"a" : [922337203685477580812345, -0.00e+17]}',
            r'"\u0000\u00E9\uD801\uDC00"', r'"x\t\n\"\\\/"')])
    check(db, """SELECT JSON_QUERY('null','$' WITH WRAPPER),
          JSON_QUERY('{"a":[1,2]}','$.a' WITH UNCONDITIONAL ARRAY WRAPPER),
          JSON_QUERY('[4]','$[*]' WITH CONDITIONAL ARRAY WRAPPER),
          JSON_QUERY('[null]','$[*]' WITH CONDITIONAL ARRAY WRAPPER),
          JSON_QUERY('[4, 5]','$[*]' WITH CONDITIONAL WRAPPER),
          JSON_QUERY('[]','$[*]' WITH WRAPPER),
          JSON_QUERY('[]','$[*]' WITH CONDITIONAL WRAPPER EMPTY OBJECT ON EMPTY),
          JSON_QUERY('[[1]]','$[*]' WITHOUT WRAPPER),
          JSON_QUERY('[4,5]','$[*]' WITHOUT ARRAY WRAPPER),
          JSON_QUERY('[4,5]','$[*]' WITHOUT ARRAY WRAPPER EMPTY OBJECT ON ERROR),
          JSON_QUERY('{"a":9}','$.a[*]' EMPTY ARRAY ON EMPTY),
          JSON_QUERY('{"a":[1],"a":[2,3]}','$.a[*]' WITH WRAPPER),
          JSON_QUERY('{"a":[1],"a":2}','$.a[*]' EMPTY ON EMPTY)""",
          [("[null]", "[[1,2]]", "4", "null", "[4, 5]", None, "{}", "[1]", None, "{}", "[]", "[2,3]", "[]")])
    for malformed in ('{"a":[1],"x":[2,]}', '[1,]', 'nullx', '"\\uD800"', '01', ''):
        sql = "SELECT JSON_QUERY(%s,'$' %s)"
        for policy, value in (("", None), ("NULL ON ERROR", None),
                              ("EMPTY ARRAY ON ERROR", "[]"), ("EMPTY OBJECT ON ERROR", "{}")):
            check(db, sql % (quote(malformed), policy), [(value,)])
        error(db, sql % (quote(malformed), "ERROR ON ERROR"), "22032")
    error(db, """SELECT JSON_QUERY('{"a":[1],"x":[2,]}','$.a[*]' WITH WRAPPER ERROR ON ERROR)""", "22032")
    error(db, "SELECT JSON_QUERY('[]','$[*]' ERROR ON EMPTY EMPTY OBJECT ON ERROR)", "22035")
    error(db, "SELECT JSON_QUERY('[1,2]','$[*]' EMPTY OBJECT ON EMPTY ERROR ON ERROR)", "22034")
    for path in ("$.a[*].b", "$[*][*]", "$.*", "$[1 to 5]", "$[-1]"):
        error(db, f"SELECT JSON_QUERY('[]',{quote(path)} EMPTY ARRAY ON ERROR)", "22023")
    for clause in ("WITH CONDITIONAL", "WITHOUT WITH WRAPPER", "WITH WRAPPER OMIT QUOTES", "RETURNING INTEGER",
                   "EMPTY OBJECT ON EMPTY NULL ON EMPTY", "NULL ON ERROR NULL ON EMPTY",
                   "EMPTY OBJECT ON ERROR ERROR ON ERROR"):
        assert db.run(f"SELECT JSON_QUERY('[]','$' {clause})")[0] == "error", clause
    # PostgreSQL's OMIT QUOTES and RETURNING json (the text) and jsonb.
    check(db, """SELECT JSON_QUERY('{"a":"x\\ty"}','$.a' OMIT QUOTES), JSON_QUERY('[1]','$' RETURNING JSON),
          JSON_QUERY('{"a":"x"}','$.a' RETURNING JSONB OMIT QUOTES)""", [("x\ty", "[1]", None)])
    for func in ("JSON_VALUE", "JSON_EXISTS"):
        error(db, f"SELECT {func}('[1]','$[*]')", "22023")
    check(db, "SELECT JSON_QUERY('{}','$" + ".a" * 63 + "[*]')", [(None,)])
    error(db, "SELECT JSON_QUERY('{}','$" + ".a" * 64 + "[*]')", "54000")
    error(db, "SELECT JSON_QUERY('" + "[" * 129 + "0" + "]" * 129 + "','$' EMPTY ARRAY ON ERROR)", "54001")
    check(db, """SELECT MAX(JSON_QUERY(payload,'$.a')), MAX(JSON_QUERY(payload,'$.a' WITH WRAPPER))
          FROM docs""", [("2.55", "[2.55]")])
    check(db, """SELECT COUNT(JSON_QUERY(payload,'$.x')),COUNT(JSON_QUERY(payload,'$.x' EMPTY ARRAY ON EMPTY))
          FROM docs""", [(0, 3)])

    rng = random.Random(20261216)
    comparisons = 0
    for i in range(160):
        values = [None, i, bool(i % 2), "é𐐀'\\\n\0", -i, [4, 5], {"z": "à"}]
        count = rng.randrange(6)
        chosen = rng.sample(values, count)
        encoded = json.dumps({"a.b": [{"readings": chosen}]}, ensure_ascii=(i % 2 == 0))
        oracle = json.loads(encoded)["a.b"][0]["readings"]
        for clause, wanted in (("WITHOUT WRAPPER", oracle[0] if count == 1 else []),
                               ("WITH CONDITIONAL ARRAY WRAPPER", oracle[0] if count == 1 else oracle),
                               ("WITH UNCONDITIONAL ARRAY WRAPPER", oracle)):
            sql = (f"SELECT JSON_QUERY({quote(encoded)},'$.\"a.b\"[0].readings[*]' "
                   f"{clause} EMPTY ARRAY ON EMPTY EMPTY ARRAY ON ERROR)")
            row = db.run(sql)
            assert type(row) is list and type(row[0][0]) is str, (sql, row)
            assert json.loads(row[0][0]) == wanted, (sql, row, wanted)
            comparisons += 1
    return comparisons


def predicate_oracle(db):
    check(db, r"""SELECT NULL IS JSON, NULL IS NOT JSON, 'null' IS JSON VALUE,
          'null' IS JSON SCALAR, 'null' IS JSON OBJECT, 'false' IS JSON SCALAR,
          '[]' IS JSON ARRAY, '{}' IS JSON OBJECT, '""' IS JSON SCALAR,
          ' 1e+4000 ' IS JSON SCALAR, '922337203685477580812345' IS JSON VALUE,
          'NaN' IS NOT JSON, '[0,]' IS JSON""",
          [(None, None, True, True, False, True, True, True, True, True, True, True, False)])
    check(db, r"""SELECT '{"é":1,"\u00E9":2}' IS JSON OBJECT WITH UNIQUE KEYS,
          '{"😀":1,"a":0,"\uD83D\uDE00":2}' IS JSON OBJECT WITH UNIQUE KEYS,
          '{"\u0000":1,"x":2,"\u0000":3}' IS JSON WITH UNIQUE KEYS,
          '{"":1,"x":0,"":2}' IS JSON WITH UNIQUE,
          '{"é":1,"e\u0301":2,"A":3,"a":4}' IS JSON WITH UNIQUE KEYS,
          '{"outer":{"x":1,"x":2}}' IS NOT JSON WITH UNIQUE KEYS,
          '{"outer":{"x":1,"x":2}}' IS JSON WITHOUT UNIQUE KEYS,
          '[{"x":1,"y":1},{"x":2,"y":2}]' IS JSON ARRAY WITH UNIQUE KEYS,
          '[{"x":1},{"x":2,"y":1,"y":2}]' IS JSON ARRAY WITH UNIQUE KEYS,
          'true' IS JSON SCALAR WITH UNIQUE KEYS""",
          [(False, False, False, False, True, True, True, True, False, True)])
    for malformed in ('', '+1', '01', '[0,]', '{"x":[1,]}', '"\\uD800"', 'null true', '[] {}',
                      '{"x":0,"y":0,"z":0,"oops":01}', 'true\x0b'):
        check(db, f"SELECT {quote(malformed)} IS JSON WITH UNIQUE KEYS,"
                  f"{quote(malformed)} IS NOT JSON", [(False, True)])
    for sql in ("SELECT 4 IS JSON", "SELECT CAST(X'FF' AS VARBINARY) IS JSON",
                "SELECT '1' IS JSON FOO WITH UNIQUE", "SELECT '1' IS JSON WITH KEYS"):
        assert db.run(sql)[0] == "error", sql
    check(db, "SELECT '[]' IS JSON ARRAY AND NOT '[]' IS JSON OBJECT,"
              "'0' IS JSON IS TRUE, 'bad' IS JSON OR TRUE", [(True, True, True)])
    check(db, "SELECT '{}' IS JSON OBJECT AS obj", [(True,)])
    check(db, "SELECT ((JSON_QUERY('[1,2]','$[*]' WITH WRAPPER)) IS JSON ARRAY)", [(True,)])
    check(db, "SELECT COUNT(CASE WHEN payload IS JSON OBJECT THEN 1 END),"
              " COUNT(CASE WHEN payload IS JSON ARRAY THEN 1 END) FROM docs", [(3, 0)])
    for unique in ("", " WITH UNIQUE KEYS"):
        check(db, "SELECT " + quote("[" * 128 + "null" + "]" * 128) + " IS JSON ARRAY" + unique, [(True,)])
        error(db, "SELECT " + quote("[" * 129 + "null" + "]" * 129) + " IS JSON ARRAY" + unique, "54001")
    # Having already found a duplicate does not hide a later resource error.
    too_deep = '{"k":1,"k":2,"d":' + "[" * 128 + "null" + "]" * 128 + "}"
    error(db, "SELECT " + quote(too_deep) + " IS JSON WITH UNIQUE KEYS", "54001")

    lib, st = db.lib, C.c_void_p()
    assert lib.db_prepare(db.db, b"SELECT ? IS JSON, ? IS JSON WITH UNIQUE KEYS", C.byref(st)) == 0
    try:
        for text, expected in ((b'"\x00"', (False, False)), (b'"\xed\xa0\x80"', (False, False)),
                               (b'{"\\u0000":1,"a":2,"\\u0000":3}', (True, False)),
                               (b'[]', (True, True))):
            for i in (1, 2):
                assert lib.db_bind_text(st, i, text, len(text)) == 0
            assert lib.db_execute(st) == 0
            batch = C.POINTER(Batch)()
            assert lib.db_next(st, C.byref(batch)) == 1
            actual = tuple(bool(batch.contents.columns[i].integers[0]) for i in range(2))
            assert actual == expected, (text, actual, expected)
            lib.db_reset(st)
    finally:
        lib.db_finalize(st)

    class ObjectPairs(list):
        pass

    def unique_keys(value):
        if isinstance(value, ObjectPairs):
            return len({key for key, _ in value}) == len(value) and all(unique_keys(v) for _, v in value)
        if isinstance(value, list):
            return all(unique_keys(v) for v in value)
        return True

    rng = random.Random(39101)

    def json_lexeme(depth):
        kind = rng.randrange(3) if depth else 0
        if kind == 0:
            return json.dumps(rng.choice((None, True, False, "é😀\0'\\\n", -123, 1234567890987654321)),
                              ensure_ascii=bool(rng.randrange(2)))
        if kind == 1:
            return "[" + ",".join(json_lexeme(depth - 1) for _ in range(rng.randrange(4))) + "]"
        keys = [rng.choice(("", "a", "á", "é", "e\u0301", "😀", "\0", "b", "B", "a'", "α"))
                for _ in range(rng.randrange(6))]
        return "{" + ",".join(json.dumps(k, ensure_ascii=bool(rng.randrange(2))) + ":" +
                              json_lexeme(depth - 1) for k in keys) + "}"

    cases = 320
    for i in range(cases):
        text = json_lexeme(4)
        obj = json.loads(text, object_pairs_hook=ObjectPairs)
        malformed = i % 9 == 0
        if malformed:
            text += " false"
        is_object = isinstance(obj, ObjectPairs)
        is_array = type(obj) is list
        lit = quote(text)
        check(db, "SELECT " + ", ".join(f"{lit} IS {predicate}" for predicate in (
            "JSON", "JSON SCALAR", "JSON ARRAY", "JSON OBJECT", "JSON WITH UNIQUE KEYS",
            "NOT JSON WITHOUT UNIQUE KEYS",
        )), [(not malformed, not malformed and not (is_array or is_object),
              not malformed and is_array, not malformed and is_object,
              not malformed and unique_keys(obj), malformed)])
    return cases



def json_allocations(library):
    # The allocator callbacks mirror the first eight fields of db_config
    # (the original ABI). Arm one failure after preparing and binding,
    # leaving a large temporary output to be the first rejected allocation.
    allocate = C.CFUNCTYPE(C.c_void_p, C.c_size_t, C.c_void_p)
    release = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p)

    class Config(C.Structure):
        _fields_ = [(name, C.c_size_t) for name in (
            "memory_limit", "max_sql_bytes", "max_expression_nodes", "max_expression_depth", "batch_rows"
        )] + [("allocate", allocate), ("release", release), ("allocator_user", C.c_void_p)]

    ctl = {"armed": False, "failures": 0, "threshold": 0}
    outstanding = set()
    crt = C.CDLL(None)
    crt.malloc.argtypes = [C.c_size_t]
    crt.malloc.restype = C.c_void_p
    crt.free.argtypes = [C.c_void_p]
    crt.free.restype = None

    @allocate
    def alloc(size, _):
        if ctl["armed"] and size >= ctl["threshold"]:
            ctl["failures"] += 1
            return None
        pointer = crt.malloc(size)
        if pointer:
            outstanding.add(pointer)
        return pointer

    @release
    def free(pointer, _):
        if pointer:
            outstanding.discard(pointer)
            crt.free(pointer)

    db = Engine(library)
    lib = db.lib
    assert lib.db_close(db.db) == 0
    lib.db_config_init_sized.argtypes = [C.POINTER(Config), C.c_size_t]
    lib.db_config_init_sized.restype = None
    cfg = Config()
    lib.db_config_init_sized(C.byref(cfg), C.sizeof(cfg))
    cfg.allocate, cfg.release = alloc, free
    assert lib.db_open(C.byref(cfg), C.byref(db.db)) == 0
    doc = b'"' + b"x" * 80000 + b'"'
    wide = {str(i): i for i in range(2000)}
    key_doc = json.dumps({"a": 0, "b": 1, "nested": wide}).encode()
    lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.db_bind_text.restype = C.c_int
    for sql, bound, threshold, expected in (
            (b"SELECT JSON_QUERY(?,'$' WITH WRAPPER EMPTY OBJECT ON ERROR)", doc, 80000, b"[" + doc + b"]"),
            (b"SELECT ? IS JSON OBJECT WITH UNIQUE KEYS", key_doc, 5000, True)):
        st = C.c_void_p()
        assert lib.db_prepare(db.db, sql, C.byref(st)) == 0
        try:
            assert lib.db_bind_text(st, 1, bound, len(bound)) == 0
            batch = C.POINTER(Batch)()
            ctl.update(armed=True, failures=0, threshold=threshold)
            status = lib.db_execute(st)
            if status == 0:
                status = lib.db_next(st, C.byref(batch))
            ctl["armed"] = False
            assert status == -2 and ctl["failures"] > 0, (status, ctl, db.error())
            lib.db_reset(st)
            assert lib.db_execute(st) == 0
            assert lib.db_next(st, C.byref(batch)) == 1
            column = batch.contents.columns[0]
            assert column.valid[0]
            if isinstance(expected, bytes):
                value = column.texts[0]
                assert C.string_at(value.data, value.size) == expected
            else:
                assert bool(column.integers[0]) == expected
        finally:
            lib.db_finalize(st)
    assert lib.db_close(db.db) == 0
    assert not outstanding, outstanding


def cli(binary):
    def run(args, sql):
        return subprocess.run([binary] + args, input=sql, check=True, text=True, capture_output=True).stdout

    with tempfile.TemporaryDirectory() as directory:
        dest = str(Path(directory) / "json.snap")
        live = str(Path(directory) / "live.db")
        seed = """CREATE TABLE docs(id INT PRIMARY KEY, payload TEXT, fragment TEXT, CHECK (payload IS JSON OBJECT WITH UNIQUE KEYS));
INSERT INTO docs(id,payload) VALUES (1,'{"score":[7, 9]}'),(2,'{"other":3}'),(3,'{"score":[8]}');
UPDATE docs SET fragment=JSON_QUERY(payload,'$.score[*]' WITH CONDITIONAL WRAPPER EMPTY ARRAY ON EMPTY);
"""
        scalar = "SELECT JSON_VALUE(payload,'$.score[0]' RETURNING INTEGER) AS score FROM docs "
        scalar += "WHERE JSON_EXISTS(payload,'$.score[0]') ORDER BY id;"
        fragment = "SELECT id, fragment, JSON_QUERY(payload,'$.score[*]' WITH CONDITIONAL WRAPPER"
        fragment += " EMPTY ARRAY ON EMPTY) AS extracted FROM docs WHERE payload IS JSON OBJECT WITH UNIQUE KEYS ORDER BY id;"
        expected = "score\n7\n8\nid\tfragment\textracted\n1\t[7, 9]\t[7, 9]\n2\t[]\t[]\n3\t8\t8\n"
        assert run([], seed + scalar + fragment).endswith(expected)
        assert "OK 3" in run(["--save", dest], seed)
        assert "OK 3" in run(["--database", live], seed)
        for bad in ("[1]", '{"a":1,"a":2}', '{"a":[0,]}'):
            got = subprocess.run([binary, "--database", live], text=True, capture_output=True,
                                 input="INSERT INTO docs(id,payload) VALUES(99," + quote(bad) + ");")
            assert got.returncode == 1 and "23514" in got.stderr, (bad, got.stderr)
        assert "OK 1" in run(["--database", live], "INSERT INTO docs(id,payload) VALUES(100,NULL);")
        for args in (["--load", dest], ["--paged", "--load", dest],
                     ["--database", live], ["--paged", "--database", live]):
            assert run(args, scalar + fragment) == expected, args


if __name__ == "__main__":
    comparisons, predicates = api(sys.argv[1])
    json_allocations(sys.argv[1])
    cli(sys.argv[2])
    print(f"SQL/JSON: 160 scalar/existence cases, {comparisons} JSON_QUERY and {predicates} IS JSON oracle comparisons, allocation failure and resident/live/paged cases passed")
