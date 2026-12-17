#!/usr/bin/env python3
"""Pair-preserving independent JSON_OBJECT parser, error and backup checks."""
import ctypes as C
from decimal import Decimal
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from sql_json import Batch, Engine, check, error, quote
from sql_json_array import select_text


class ObjectPairs(list):
    """Distinguish JSON objects from arrays and retain duplicate keys."""


def verify_object(raw, pairs):
    parsed = json.loads(raw, parse_float=Decimal, parse_int=Decimal, object_pairs_hook=ObjectPairs)
    assert type(parsed) is ObjectPairs and len(parsed) == len(pairs), (raw, pairs)
    for (key, actual), (expected_key, expected) in zip(parsed, pairs):
        assert key == expected_key, (key, expected_key)
        if type(expected) is float:
            assert type(actual) is Decimal and float(actual) == expected, (actual, expected)
        elif type(expected) in (int, Decimal):
            assert type(actual) is Decimal and actual == expected, (actual, expected)
        else:
            assert type(actual) is type(expected) and actual == expected, (actual, expected)


def sql_string(text, escape=False):
    return "JSON_VALUE(" + quote(json.dumps(text, ensure_ascii=escape)) + ",'$')"


def api(library):
    db = Engine(library)
    check(db, """SELECT JSON_OBJECT(), JSON_OBJECT(RETURNING TEXT FORMAT JSON),
      JSON_OBJECT(KEY 'a' VALUE NULL, 'b' : TRUE, 'c' VALUE 'null'),
      JSON_OBJECT('a' : NULL ABSENT ON NULL WITH UNIQUE),
      JSON_OBJECT('a' : NULL NULL ON NULL WITHOUT UNIQUE KEYS)""",
          [("{}", "{}", '{"a":null,"b":true,"c":"null"}', '{}', '{"a":null}')])
    check(db, """SELECT JSON_OBJECT(CAST(7 AS TEXT) : 1, 'a' : JSON_ARRAY(2)),
      JSON_OBJECT('p' : 1, 'p' : 2) IS JSON OBJECT WITH UNIQUE KEYS,
      JSON_VALUE(JSON_OBJECT('p' : 1, 'p' : 2),'$.p' RETURNING INTEGER),
      JSON_QUERY(JSON_OBJECT('n' : NULL),'$.n'),JSON_EXISTS(JSON_OBJECT('n' : NULL),'$.n'),
      JSON_OBJECT(('a' || 'z') VALUE FALSE)""",
          [('{"7":1,"a":"[2]"}', False, 2, "null", True, '{"az":false}')])
    check(db, "CREATE TABLE keys (key TEXT, value INT)", [])
    check(db, "INSERT INTO keys VALUES ('column',12)", [])
    check(db, """SELECT JSON_OBJECT(key VALUE value),JSON_OBJECT(key:value),
      JSON_OBJECT(key || '!' VALUE value),JSON_OBJECT(KEY key VALUE value),
      JSON_OBJECT(KEY ('key' || key) VALUE value) FROM keys""",
          [('{"column":12}', '{"column":12}', '{"column!":12}',
            '{"column":12}', '{"keycolumn":12}')])
    verify_object(select_text(db, "JSON_OBJECT('' : 1, 'a' : 2, 'A' : 3, 'é': 4, 'é' : 5 WITH UNIQUE KEYS)"),
                  [("", 1), ("a", 2), ("A", 3), ("é", 4), ("é", 5)])
    check(db, "SELECT JSON_OBJECT('n':CAST('123456789012345678901234567890123456.78' AS DECIMAL(38,2)))",
          [('{"n":123456789012345678901234567890123456.78}',)])
    for sql in ("JSON_OBJECT(NULL : 1)", "JSON_OBJECT(NULL : NULL ABSENT ON NULL)",
                "JSON_OBJECT(CAST(NULL AS TEXT) : 1 WITH UNIQUE)"):
        error(db, "SELECT " + sql, "22004")
    for sql in ("JSON_OBJECT('a':1,'a':2 WITH UNIQUE KEYS)",
                "JSON_OBJECT('a':NULL,'a':2 ABSENT ON NULL WITH UNIQUE)",
                "JSON_OBJECT('a':NULL,'a':NULL ABSENT ON NULL WITH UNIQUE)",
                r"""JSON_OBJECT(JSON_VALUE('"\u0000😀"','$'): 1,
                    JSON_VALUE('"\u0000\uD83D\uDE00"','$'): 2 WITH UNIQUE)""",
                "JSON_OBJECT('first':1,'z':2,'first':3 WITH UNIQUE)"):
        error(db, "SELECT " + sql, "22030")
    for sql in ("JSON_OBJECT(1 : 'x')", "JSON_OBJECT('a': ARRAY[1])",
                "JSON_OBJECT('b': X'01')", "JSON_OBJECT('a': 1 RETURNING JSON)",
                "JSON_OBJECT('a': 1,)", "JSON_OBJECT('a',1)", "JSON_OBJECT(KEY 'a':1)",
                "JSON_OBJECT('a':1 WITH UNIQUE WITHOUT UNIQUE)",
                "JSON_OBJECT('a':1 WITH UNIQUE ABSENT ON NULL)"):
        assert db.run("SELECT " + sql)[0] == "error", sql
    check(db, """SELECT is_supported FROM information_schema.sql_features
                 WHERE feature_id IN ('T811','T821') ORDER BY 1""", [("NO",)] * 2)
    check(db, "SELECT is_supported FROM information_schema.sql_features WHERE feature_id='T830' AND is_supported='YES'", [])

    lib, stmt = db.lib, C.c_void_p()
    lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.db_bind_text.restype = C.c_int
    assert lib.db_prepare(db.db, b"SELECT JSON_OBJECT(KEY ? VALUE ?, ? : 3 WITH UNIQUE KEYS)", C.byref(stmt)) == 0
    controls = "".join(chr(i) for i in range(32)) + '"\\é😀𐐀\u2028\u2029'
    try:
        cases = ((controls.encode(), controls.encode(), b"", None),
                 (b"k\0", b"v", b"k\0x", None),
                 (b"k\0", b"v", b"k\0", b"22030"),
                 (b"\xed\xa0\x80", b"valid", b"b", b"22021"),
                 (b"k", b"\xff", b"q", b"22021"),
                 ("✓".encode(), b"use again", b"x", None))
        for key, value, other, state in cases:
            for i, item in enumerate((key, value, other), 1):
                assert lib.db_bind_text(stmt, i, item, len(item)) == 0
            status = lib.db_execute(stmt)
            batch = C.POINTER(Batch)()
            if status == 0:
                status = lib.db_next(stmt, C.byref(batch))
            if state:
                err = lib.db_last_error(db.db).contents
                sqlstate = err.sqlstate
                assert status == -5 and sqlstate == state, (status, sqlstate, db.error())
            else:
                assert status == 1, (status, db.error())
                cell = batch.contents.columns[0].texts[0]
                out = C.string_at(cell.data, cell.size).decode()
                verify_object(out, [(key.decode(), value.decode()), (other.decode(), 3)])
                assert "\0" not in out
                if key == controls.encode():
                    assert "\\u0000" in out
            lib.db_reset(stmt)
    finally:
        lib.db_finalize(stmt)

    rng = random.Random(22602)
    comparisons = 0
    for _ in range(250):
        items = []
        values = []
        for i in range(rng.randrange(12)):
            key = rng.choice(("", "a", "A", "k\0a", "k\0b", "é", "é", "😀", "a.b", "q'\"\\",
                              "".join(rng.choices("é😀𐐀\0\n\\;\"[]{}'", k=rng.randrange(12)))))
            kind = rng.randrange(6)
            if kind == 0:
                val, sql = None, "NULL"
            elif kind == 1:
                val = bool(rng.randrange(2))
                sql = "TRUE" if val else "FALSE"
            elif kind == 2:
                val = rng.randrange(-(2**63), 2**63)
                sql = "CAST(" + quote(str(val)) + " AS BIGINT)"
            elif kind == 3:
                val = Decimal(rng.randrange(-10**26, 10**26)).scaleb(-rng.randrange(10))
                sql = "CAST(" + quote(format(val, "f")) + " AS DECIMAL(38,9))"
            elif kind == 4:
                val = float(f"{rng.randrange(-999999,1000000)}e{rng.randrange(-290,291)}")
                sql = "CAST(" + quote(repr(val)) + " AS DOUBLE PRECISION)"
            else:
                val = "".join(rng.choices("é😀𐐀\0\t\n\r\\;\"[]{}'", k=rng.randrange(18)))
                sql = sql_string(val, bool(i % 2))
            values.append((key, val))
            prefix, delimiter = (("KEY ", " VALUE "), ("", " : "), ("", " VALUE "))[i % 3]
            items.append(prefix + sql_string(key, bool(i % 2)) + delimiter + sql)
        duplicate = len({key for key, _ in values}) != len(values)
        for option in ("", " NULL ON NULL WITH UNIQUE", " ABSENT ON NULL WITHOUT UNIQUE KEYS",
                       " ABSENT ON NULL WITH UNIQUE KEYS"):
            if not items and option:
                continue
            expr = "JSON_OBJECT(" + ",".join(items) + option + ")"
            if " WITH UNIQUE" in option and duplicate:
                error(db, "SELECT " + expr, "22030")
            else:
                verify_object(select_text(db, expr),
                              [pair for pair in values if pair[1] is not None or not option.startswith(" ABSENT")])
            comparisons += 1
    assert lib.db_close(db.db) == 0
    return comparisons


def names_and_allocation(library):
    allocate = C.CFUNCTYPE(C.c_void_p, C.c_size_t, C.c_void_p)
    release = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p)

    class Config(C.Structure):
        _fields_ = [(name, C.c_size_t) for name in (
            "memory_limit", "max_sql_bytes", "max_expression_nodes", "max_expression_depth", "batch_rows"
        )] + [("allocate", allocate), ("release", release), ("allocator_user", C.c_void_p)]

    db = Engine(library)
    lib = db.lib
    assert lib.db_close(db.db) == 0
    libc = C.CDLL(None)
    libc.malloc.argtypes = [C.c_size_t]
    libc.malloc.restype = C.c_void_p
    libc.free.argtypes = [C.c_void_p]
    libc.free.restype = None
    state = {"calls": 0, "fail_at": 0}
    addresses = set()

    @allocate
    def alloc(size, _):
        state["calls"] += 1
        if state["fail_at"] == state["calls"]:
            return None
        address = libc.malloc(size)
        if address:
            addresses.add(address)
        return address

    @release
    def free(address, _):
        if address:
            addresses.remove(address)
            libc.free(address)

    cfg = Config()
    lib.db_config_init_sized.argtypes = [C.POINTER(Config), C.c_size_t]
    lib.db_config_init_sized.restype = None
    lib.db_config_init_sized(C.byref(cfg), C.sizeof(cfg))
    cfg.allocate, cfg.release = alloc, free
    assert lib.db_open(C.byref(cfg), C.byref(db.db)) == 0
    keys = [(f"{i:03d}😀" + "x" * (i % 79), i) for i in range(96)]
    inputs = ",".join(quote(k) + ":" + str(v) for k, v in keys)
    error(db, f"SELECT JSON_OBJECT({inputs},{quote(keys[0][0])}:NULL ABSENT ON NULL WITH UNIQUE KEYS)", "22030")
    sql = f"SELECT JSON_OBJECT({inputs} WITH UNIQUE KEYS)"

    def execute(stmt):
        status = lib.db_execute(stmt)
        batch = C.POINTER(Batch)()
        if status == 0:
            status = lib.db_next(stmt, C.byref(batch))
        if status == 1:
            value = batch.contents.columns[0].texts[0]
            verify_object(C.string_at(value.data, value.size).decode(), keys)
        return status

    steps = 0
    for failure in range(64):
        stmt = C.c_void_p()
        assert lib.db_prepare(db.db, sql.encode(), C.byref(stmt)) == 0
        try:
            state["calls"], state["fail_at"] = 0, failure
            status = execute(stmt)
            state["fail_at"] = 0
            if failure == 0:
                assert status == 1
                attempts = state["calls"]
            else:
                assert status in (-2, 1), (status, db.error())
                steps += status == -2
            lib.db_reset(stmt)
            assert execute(stmt) == 1
        finally:
            lib.db_finalize(stmt)
        if failure >= attempts:
            break
    assert steps >= 3, steps
    assert lib.db_close(db.db) == 0
    assert not addresses
    return steps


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

    label = "é😀\0'\\\n"
    command = """CREATE TABLE example (
      id INT PRIMARY KEY, label TEXT, flag BOOLEAN, amount DECIMAL(25,2),
      result TEXT GENERATED ALWAYS AS (JSON_OBJECT(KEY label VALUE flag, 'amount' : amount WITH UNIQUE KEYS)) STORED,
      defaults TEXT DEFAULT JSON_OBJECT('label' : 'default', 'value' : NULL),
      CHECK (result IS JSON OBJECT WITH UNIQUE KEYS), CHECK (defaults IS JSON OBJECT));
"""
    command += f"INSERT INTO example(id,label,flag,amount) VALUES(1,{sql_string(label)},TRUE,9007199254740993.25),(2,'flag',FALSE,NULL);"
    sql = "SELECT id,HEX(result),HEX(defaults),JSON_VALUE(result,'$.amount' RETURNING DECIMAL(25,2)) FROM example ORDER BY id;"
    with tempfile.TemporaryDirectory(prefix="dsadb-json-object-") as directory:
        path = Path(directory)
        live = ("--database", str(path / "example.db"))
        restored = ("--database", str(path / "restored.db"))
        snapshot = str(path / "example.snap")
        run(live, command)
        raw_dump = run((*live, "--dump"))
        assert b"JSON_OBJECT(KEY label VALUE flag, 'amount' : amount WITH UNIQUE KEYS)" in raw_dump and b"\0" not in raw_dump
        run(restored, raw_dump)
        run(("--save", snapshot), raw_dump)
        modes = (live, restored, ("--paged", *restored), ("--load", snapshot), ("--paged", "--load", snapshot))
        for args in modes:
            lines = run(args, sql).decode().splitlines()[1:]
            columns = [line.split("\t") for line in lines]
            assert [col[0] for col in columns] == ["1", "2"], (args, columns)
            verify_object(bytes.fromhex(columns[0][1]).decode(), [(label, True), ("amount", Decimal("9007199254740993.25"))])
            verify_object(bytes.fromhex(columns[1][1]).decode(), [("flag", False), ("amount", None)])
            assert columns[0][3] == "9007199254740993.25" and columns[1][3] == "NULL"
            for col in columns:
                verify_object(bytes.fromhex(col[2]).decode(), [("label", "default"), ("value", None)])
        assert run((*restored, "--dump")) == raw_dump
        run(restored, "INSERT INTO example(id,label,flag,amount) VALUES(3,'amount',TRUE,0.01);", "22030")
        run(restored, "INSERT INTO example(id,label,flag,amount) VALUES(3,NULL,TRUE,0.01);", "22004")
        run(restored, "INSERT INTO example(id,label,flag,amount) VALUES(3,'again',NULL,0.01);")
        derived = run(restored, "SELECT HEX(result),HEX(defaults) FROM example WHERE id=3;").decode().splitlines()[1]
        a, b = [bytes.fromhex(hex_text).decode() for hex_text in derived.split("\t")]
        verify_object(a, [("again", None), ("amount", Decimal("0.01"))])
        verify_object(b, [("label", "default"), ("value", None)])


if __name__ == "__main__":
    comparisons = api(sys.argv[1])
    steps = names_and_allocation(sys.argv[1])
    persistence(str(Path(sys.argv[2]).resolve()))
    print(f"JSON_OBJECT: {comparisons} pair/duplicate comparisons, {steps} recovered allocation faults and 5 restore modes passed")
