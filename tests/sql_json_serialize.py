#!/usr/bin/env python3
"""Exercise JSON text validation, UTF-8 bytes, and replay for JSON_SERIALIZE."""
import ctypes as C
from decimal import Decimal
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from sql_json import Batch, Engine, check, error, quote


def api(library):
    db = Engine(library)
    check(db, """SELECT JSON_SERIALIZE(NULL), JSON_SERIALIZE(NULL RETURNING BLOB),
      JSON_SERIALIZE(' null '), HEX(JSON_SERIALIZE(' null ' RETURNING BLOB FORMAT JSON)),
      JSON_SERIALIZE('  {"x": 1.00, "x":2} ' FORMAT JSON RETURNING TEXT FORMAT JSON),
      JSON_SERIALIZE(' true ') IS JSON SCALAR,
      JSON_SERIALIZE(' { "x" : null } ') IS JSON OBJECT""",
          [(None, None, "null", "6E756C6C", '{"x": 1.00, "x":2}', True, True)])
    check(db, """SELECT JSON_ARRAY(JSON_SERIALIZE(' [ 3, 4 ] ') FORMAT JSON),
      JSON_VALUE(JSON_SERIALIZE('{ "x" : 1E+20000 }'),'$.x'),
      JSON_SERIALIZE(JSON_QUERY('{"a":{"b":true}}','$.a'))""",
          [('[[ 3, 4 ]]', '1E+20000', '{"b":true}')])
    check(db, "CREATE TABLE serial (doc TEXT)", [])
    check(db, "INSERT INTO serial VALUES ('[1]'),('[1]'),('[2]')", [])
    check(db, "SELECT JSON_SERIALIZE(doc),HEX(JSON_SERIALIZE(doc RETURNING BLOB)),COUNT(*) "
              "FROM serial GROUP BY JSON_SERIALIZE(doc),doc ORDER BY 1",
          [('[1]', '5B315D', 2), ('[2]', '5B325D', 1)])
    for malformed in ("", " ", "01", "1e", "1 true", "NaN", "[,1]", '{"a":1,}', r'"\uD800"', r'"\uXYZ1"'):
        for target in ("TEXT", "BLOB"):
            error(db, f"SELECT JSON_SERIALIZE({quote(malformed)} RETURNING {target})", "22032")
    for expression in ("JSON_SERIALIZE()", "JSON_SERIALIZE(1)", "JSON_SERIALIZE(X'5B5D' FORMAT JSON)",
                       "JSON_SERIALIZE('[]' RETURNING JSON)", "JSON_SERIALIZE('[]' RETURNING CHAR(1))",
                       "JSON_SERIALIZE('[]' FORMAT JSON ENCODING UTF8)",
                       "JSON_SERIALIZE('[]' RETURNING BLOB FORMAT JSON ENCODING UTF8)",
                       "JSON_SERIALIZE('[]' NULL ON ERROR)", "JSON_SERIALIZE('[]','[]')"):
        assert db.run("SELECT " + expression)[0] == "error", expression
    for inner in ("", "null"):
        at_limit = "[" * 128 + inner + "]" * 128
        check(db, f"SELECT JSON_SERIALIZE({quote(at_limit)})", [(at_limit,)])
        error(db, f"SELECT JSON_SERIALIZE({quote('[' + at_limit + ']')} RETURNING BLOB)", "54001")
    check(db, "SELECT CASE WHEN FALSE THEN JSON_SERIALIZE('invalid') ELSE '{}' END", [('{}',)])

    lib, stmt = db.lib, C.c_void_p()
    lib.db_bind_text.argtypes, lib.db_bind_text.restype = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t], C.c_int
    lib.db_bind_null.argtypes, lib.db_bind_null.restype = [C.c_void_p, C.c_size_t], C.c_int
    assert lib.db_prepare(db.db, b"SELECT JSON_SERIALIZE(?),JSON_SERIALIZE(? FORMAT JSON RETURNING BLOB)", C.byref(stmt)) == 0
    try:
        cases = ((b'  [1, 2]\t', b'[1, 2]', False), (b' "\xc3\xa9" ', '"é"'.encode(), False),
                 (br'"\u0000\uD83D\uDE00"', br'"\u0000\uD83D\uDE00"', False),
                 (b'null', b'null', False), (b'null\0', None, True),
                 (b'"\xed\xa0\x80"', None, True), (b'{}', b'{}', False), (None, None, False))
        for value, expected, invalid in cases:
            for i in (1, 2):
                if value is None:
                    assert lib.db_bind_null(stmt, i) == 0
                else:
                    assert lib.db_bind_text(stmt, i, value, len(value)) == 0
            status = lib.db_execute(stmt)
            batch = C.POINTER(Batch)()
            if status == 0:
                status = lib.db_next(stmt, C.byref(batch))
            if invalid:
                assert status == -5 and lib.db_last_error(db.db).contents.sqlstate == b"22032", db.error()
            else:
                assert status == 1, (status, db.error())
                for i, datatype in enumerate((3, 12)):
                    col = batch.contents.columns[i]
                    assert col.type == datatype
                    if expected is None:
                        assert not col.valid[0]
                    else:
                        cell = col.texts[0]
                        assert col.valid[0] and C.string_at(cell.data, cell.size) == expected
                        if i == 0:
                            assert C.string_at(cell.data, cell.size + 1)[-1] == 0
            lib.db_reset(stmt)
    finally:
        lib.db_finalize(stmt)

    rng = random.Random(120041)
    for n in range(220):
        root = {"g": [rng.randrange(-10**i, 10**i) for i in (2, 10, 20, 40, 100)],
                "s": "".join(rng.choices("é😀𐐀\u2028\u2029\0\t\n\r\\;\"[]{}'", k=rng.randrange(16))),
                "v": rng.choice([None, True, False, rng.random(), 1e-310])}
        if n % 5 == 0:
            root = rng.choice(list(root.values()))
        expected = json.dumps(root, ensure_ascii=bool(n % 2), indent=n % 4, allow_nan=False)
        padded = quote("\r\n" + expected + "\t")
        row = db.run(f"SELECT JSON_SERIALIZE({padded}),HEX(JSON_SERIALIZE({padded} RETURNING BLOB))")[0]
        assert row[0] == expected and bytes.fromhex(row[1]) == expected.encode()
        assert json.loads(row[0], parse_float=Decimal) == json.loads(expected, parse_float=Decimal)
    assert lib.db_close(db.db) == 0
    return 440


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

    raw = r'{ "amount":1.2300e+800, "value":["\u0000","😀"], "amount":2 }'
    command = """CREATE TABLE serialized_rows (
      id INT PRIMARY KEY, payload TEXT,
      document TEXT GENERATED ALWAYS AS (JSON_SERIALIZE(payload RETURNING TEXT)) STORED,
      octets BLOB GENERATED ALWAYS AS (JSON_SERIALIZE(payload FORMAT JSON RETURNING BLOB)) STORED,
      initial BLOB DEFAULT JSON_SERIALIZE('{"fallback":true}' RETURNING BLOB),
      CHECK (HEX(document)=HEX(octets)));
"""
    command += f"INSERT INTO serialized_rows(id,payload) VALUES(1,{quote('  ' + raw + '   ')}),(2,NULL),(3,'null');"
    query = "SELECT id,HEX(document),HEX(octets),HEX(initial) FROM serialized_rows ORDER BY id;"
    with tempfile.TemporaryDirectory(prefix="dsadb-json-serialize-") as directory:
        path = Path(directory)
        live = ("--database", str(path / "serialize.db"))
        restored = ("--database", str(path / "restored.db"))
        snapshot = str(path / "serialize.snap")
        run(live, command)
        raw_dump = run((*live, "--dump"))
        assert b"JSON_SERIALIZE(payload FORMAT JSON RETURNING BLOB)" in raw_dump and b"\0" not in raw_dump
        run(restored, raw_dump)
        run(("--save", snapshot), raw_dump)
        for args in (live, restored, ("--paged", *restored), ("--load", snapshot), ("--paged", "--load", snapshot)):
            lines = run(args, query).decode().splitlines()[1:]
            columns = [line.split("\t") for line in lines]
            assert [col[0] for col in columns] == ["1", "2", "3"], (args, columns)
            for col, expected in zip(columns, [raw, None, "null"]):
                if expected is None:
                    assert col[1:3] == ["NULL", "NULL"]
                else:
                    assert bytes.fromhex(col[1]) == bytes.fromhex(col[2]) == expected.encode()
                assert bytes.fromhex(col[3]) == b'{"fallback":true}'
        assert run((*restored, "--dump")) == raw_dump
        run(restored, "INSERT INTO serialized_rows(id,payload) VALUES(4,'[2,]');", "22032")
        run(restored, "INSERT INTO serialized_rows(id,payload) VALUES(4,'[true]');")
        assert run(restored, query).decode().splitlines()[-1].startswith("4\t")


if __name__ == "__main__":
    comparisons = api(sys.argv[1])
    persistence(str(Path(sys.argv[2]).resolve()))
    print(f"JSON_SERIALIZE: {comparisons} TEXT/BLOB Python comparisons, API bytes/errors and 5 CLI reopen modes passed")
