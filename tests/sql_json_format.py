#!/usr/bin/env python3
"""Independent byte/structure and restore oracles for explicit JSON fragments."""
import ctypes as C
from decimal import Decimal
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from sql_json import Batch, Engine, check, error, quote


def parse(raw):
    return json.loads(raw, parse_float=Decimal, parse_int=Decimal)


def api(library):
    db = Engine(library)
    check(db, """SELECT JSON_ARRAY('[1]', '[1]' FORMAT JSON, JSON_OBJECT('x':TRUE) FORMAT JSON),
      JSON_OBJECT(KEY 'a' VALUE JSON_ARRAY(1) FORMAT JSON, 'x' : ' { "y":1.00 } ' FORMAT JSON),
      JSON_ARRAY(NULL FORMAT JSON, 'null' FORMAT JSON ABSENT ON NULL),
      JSON_ARRAY(NULL FORMAT JSON, 'null' FORMAT JSON NULL ON NULL),
      JSON_OBJECT('sql':NULL FORMAT JSON,'json':'null' FORMAT JSON ABSENT ON NULL),
      JSON_OBJECT('sql':NULL FORMAT JSON,'json':'null' FORMAT JSON NULL ON NULL),
      JSON_OBJECT('text':JSON_OBJECT('x':1 RETURNING TEXT FORMAT JSON))""",
          [('["[1]",[1],{"x":true}]', '{"a":[1],"x":{ "y":1.00 }}', '[null]', '[null,null]',
            '{"json":null}', '{"sql":null,"json":null}', r'{"text":"{\"x\":1}"}')])
    check(db, """SELECT JSON_OBJECT('a':'{"k":1,"k":2}' FORMAT JSON WITH UNIQUE KEYS)
      IS JSON OBJECT WITH UNIQUE KEYS,
      JSON_QUERY(JSON_OBJECT('a': '5E+9999' FORMAT JSON),'$.a'),
      JSON_QUERY(JSON_ARRAY(' "résumé" ' FORMAT JSON),'$[0]'),
      JSON_VALUE(JSON_ARRAY(JSON_QUERY('{ "a":null }','$.a') FORMAT JSON),'$[0]'),
      JSON_EXISTS(JSON_ARRAY(JSON_QUERY('{ "a":null }','$.a') FORMAT JSON),'$[0]'),
      JSON_EXISTS(JSON_ARRAY(JSON_QUERY('{ "a":null }','$.missing') FORMAT JSON),'$[0]')""",
          [(False, '5E+9999', '"résumé"', None, True, False)])
    check(db, """SELECT CASE WHEN FALSE THEN JSON_ARRAY('x' FORMAT JSON) ELSE '[0]' END,
      JSON_ARRAY(CASE WHEN FALSE THEN 'x' ELSE '[ 1 ]' END FORMAT JSON),
      JSON_ARRAY((SELECT '[\u0020]') FORMAT JSON)""", [('[0]', '[[ 1 ]]', '[[ ]]')])
    check(db, "CREATE TABLE report (payload TEXT)", [])
    check(db, "INSERT INTO report VALUES ('[1]'),('[1]'),('[2]')", [])
    check(db, "SELECT JSON_ARRAY(payload FORMAT JSON), JSON_ARRAY(payload),COUNT(*) FROM report "
              "GROUP BY JSON_ARRAY(payload FORMAT JSON),payload ORDER BY 1",
          [('[[1]]', '["[1]"]', 2), ('[[2]]', '["[2]"]', 1)])
    check(db, "SELECT JSON_ARRAY(MIN(payload) FORMAT JSON), MIN(JSON_ARRAY(payload FORMAT JSON)) FROM report",
          [('[[1]]', '[[1]]')])
    bad_tokens = ("", " ", "01", "1e+", "1 2", "true false", "NaN", "Infinity", "{}[]", "[1,]",
                  '{"a":"ok","bad": null;}', '{"a":1,}', '"line\nfeed"', r'"\uD800"', r'"\uDC00"', r'"\x"')
    for bad in bad_tokens:
        error(db, f"SELECT JSON_ARRAY({quote(bad)} FORMAT JSON)", "22032")
        error(db, f"SELECT JSON_OBJECT('x':{quote(bad)} FORMAT JSON)", "22032")
    for bad_sql in ("JSON_ARRAY(2 FORMAT JSON)", "JSON_ARRAY(FALSE FORMAT JSON)",
                    "JSON_OBJECT('a':X'7B7D' FORMAT JSON)", "JSON_ARRAY('[]' FORMAT JSON ENCODING UTF8)",
                    "JSON_OBJECT('{}' FORMAT JSON : 1)", "JSON_ARRAY('[]' FORMAT JSON FORMAT JSON)",
                    "JSON_ARRAY('[]' JSON FORMAT)", "'{}' FORMAT JSON", "JSON_ARRAY('[]' FORMAT JSON,)",
                    "JSON_ARRAY('[]' FORMAT JSON RETURNING JSON)"):
        assert db.run("SELECT " + bad_sql)[0] == "error", bad_sql
    for target in ("JSON_ARRAY({} FORMAT JSON)", "JSON_OBJECT('n':{} FORMAT JSON)"):
        last = "[" * 127 + "0" + "]" * 127
        too_far = "[" + last + "]"
        check(db, f"SELECT {target.format(quote(last))} IS JSON", [(True,)])
        error(db, f"SELECT {target.format(quote(too_far))}", "54001")
        error(db, f"SELECT {target.format(quote('[' * 128 + ']' * 128))}", "54001")

    lib, stmt = db.lib, C.c_void_p()
    lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.db_bind_text.restype = C.c_int
    lib.db_bind_null.argtypes = [C.c_void_p, C.c_size_t]
    lib.db_bind_null.restype = C.c_int
    assert lib.db_prepare(db.db, b"SELECT JSON_ARRAY(? FORMAT JSON, ? FORMAT JSON)", C.byref(stmt)) == 0
    try:
        cases = ((b'  { "n" : 900719925474099300001.0e2 }\n', b'null', b'[{ "n" : 900719925474099300001.0e2 },null]'),
                 (b'"\0"', b'1', None), (b'"\xf0\x80\x80\x80"', b'1', None),
                 (br'"\uD83D\uDE00\u0000"', b'true', br'["\uD83D\uDE00\u0000",true]'),
                 (None, b'null', b'[null]'), (None, None, b'[]'))
        for first, second, expected in cases:
            for i, value in enumerate((first, second), 1):
                if value is None:
                    assert lib.db_bind_null(stmt, i) == 0
                else:
                    assert lib.db_bind_text(stmt, i, value, len(value)) == 0
            status = lib.db_execute(stmt)
            batch = C.POINTER(Batch)()
            if status == 0:
                status = lib.db_next(stmt, C.byref(batch))
            if expected is not None:
                assert status == 1, (status, db.error())
                cell = batch.contents.columns[0].texts[0]
                assert C.string_at(cell.data, cell.size) == expected
            else:
                err = lib.db_last_error(db.db).contents
                sqlstate = err.sqlstate
                assert status == -5 and sqlstate == b"22032", (status, sqlstate, db.error())
            lib.db_reset(stmt)
    finally:
        lib.db_finalize(stmt)

    rng = random.Random(91505)

    def generated(depth=0):
        kind = rng.randrange(8 if depth < 4 else 6)
        if kind == 0:
            return None
        if kind == 1:
            return bool(rng.randrange(2))
        if kind == 2:
            return rng.randrange(-10**80, 10**80)
        if kind == 3:
            return float(f"{rng.randrange(-999999,1000000)}e{rng.randrange(-280,281)}")
        if kind in (4, 5):
            return "".join(rng.choices("é😀𐐀\u2028\u2029\0\t\n\r\\;\"[]{}'", k=rng.randrange(18)))
        if kind == 6:
            return [generated(depth + 1) for _ in range(rng.randrange(6))]
        return {"k" * n: generated(depth + 1) for n in range(rng.randrange(6))}

    comparisons = 0
    for i in range(220):
        root = json.dumps(generated(), ensure_ascii=bool(i % 2), indent=i % 4, allow_nan=False)
        document = quote("\r\n" + root + "\t")
        expr = f"JSON_ARRAY({document} FORMAT JSON, {quote(root)})"
        rows = db.run("SELECT " + expr)
        assert parse(rows[0][0]) == [parse(root), root] and rows[0][0].startswith("[" + root + ","), (expr, rows)
        expr = f"JSON_OBJECT('member':{document} FORMAT JSON, 'other': JSON_ARRAY(1) FORMAT JSON)"
        rows = db.run("SELECT " + expr)
        assert rows == [('{"member":' + root + ',"other":[1]}',)], (expr, rows)
        assert parse(rows[0][0]) == {"member": parse(root), "other": [1]}
        comparisons += 2
    assert lib.db_close(db.db) == 0
    return comparisons


def persistence(binary):
    def run(args, sql=b"", state=None):
        if isinstance(sql, str):
            sql = sql.encode()
        result = subprocess.run([binary, *args], input=sql, check=False, capture_output=True, timeout=30)
        if state is None:
            assert result.returncode == 0, (args, result.stderr)
        else:
            assert result.returncode != 0 and state.encode() in result.stderr, result.stderr
        return result.stdout

    raw = r'{ "amount":1.2300e+800, "value":["\u0000","\uD83D\uDE00"] }'
    command = """CREATE TABLE document_rows (
      id INT PRIMARY KEY, payload TEXT,
      array_out TEXT GENERATED ALWAYS AS (JSON_ARRAY(payload FORMAT JSON, 'null' FORMAT JSON)) STORED,
      object_out TEXT DEFAULT JSON_OBJECT('prepared':JSON_ARRAY(TRUE,'3.000' FORMAT JSON) FORMAT JSON),
      CHECK (array_out IS JSON ARRAY WITH UNIQUE KEYS),
      CHECK (object_out IS JSON OBJECT));
"""
    command += f"INSERT INTO document_rows(id,payload) VALUES(1,{quote('  ' + raw + '   ')}),(2,NULL),(3,'null');"
    query = "SELECT id,HEX(array_out),HEX(object_out) FROM document_rows ORDER BY id;"
    with tempfile.TemporaryDirectory(prefix="dsadb-json-format-") as directory:
        path = Path(directory)
        live = ("--database", str(path / "fragments.db"))
        restored = ("--database", str(path / "restored.db"))
        snapshot = str(path / "fragments.snap")
        run(live, command)
        raw_dump = run((*live, "--dump"))
        assert b"JSON_ARRAY(payload FORMAT JSON, 'null' FORMAT JSON)" in raw_dump and b"\0" not in raw_dump
        run(restored, raw_dump)
        run(("--save", snapshot), raw_dump)
        for args in (live, restored, ("--paged", *restored), ("--load", snapshot), ("--paged", "--load", snapshot)):
            lines = run(args, query).decode().splitlines()[1:]
            columns = [line.split("\t") for line in lines]
            assert [col[0] for col in columns] == ["1", "2", "3"], (args, columns)
            for col, expected in zip(columns, ["[" + raw + ",null]", "[null]", "[null,null]"]):
                actual = bytes.fromhex(col[1]).decode()
                obj = bytes.fromhex(col[2]).decode()
                assert actual == expected and parse(actual) == parse(expected), (args, actual, expected)
                assert obj == '{"prepared":[true,3.000]}' and parse(obj) == {"prepared": [True, Decimal("3.000")]}
        assert run((*restored, "--dump")) == raw_dump
        run(restored, "INSERT INTO document_rows(id,payload) VALUES(4,'[2,]');", "22032")
        run(restored, """INSERT INTO document_rows(id,payload) VALUES(4,'{"k":1,"k":2}');""", "23514")
        run(restored, "INSERT INTO document_rows(id,payload) VALUES(4,'[true]');")
        assert run(restored, query).decode().splitlines()[-1].startswith("4\t")


if __name__ == "__main__":
    comparisons = api(sys.argv[1])
    persistence(str(Path(sys.argv[2]).resolve()))
    print(f"FORMAT JSON: {comparisons} independent structural/exact byte comparisons, API error/rebind and 5 CLI reopen modes passed")
