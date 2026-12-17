#!/usr/bin/env python3
"""Independent JSON_ARRAY primitive, error, resource and restore checks."""
import ctypes as C
from decimal import Decimal
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from sql_json import Batch, Engine, check, quote


def select_text(db, expr):
    rows = db.run("SELECT " + expr)
    assert type(rows) is list and len(rows) == 1 and type(rows[0][0]) is str, (expr, rows)
    return rows[0][0]


def verify_items(raw, values):
    parsed = json.loads(raw, parse_float=Decimal, parse_int=Decimal)
    assert type(parsed) is list and len(parsed) == len(values), (raw, values)
    for actual, expected in zip(parsed, values):
        if type(expected) is float:
            assert type(actual) is Decimal and float(actual) == expected, (actual, expected)
        elif type(expected) in (int, Decimal):
            assert type(actual) is Decimal and actual == expected, (actual, expected)
        else:
            assert type(actual) is type(expected) and actual == expected, (actual, expected)


def api(library):
    db = Engine(library)
    check(db, """SELECT JSON_ARRAY(),JSON_ARRAY(NULL),JSON_ARRAY(NULL NULL ON NULL),
      JSON_ARRAY(NULL ABSENT ON NULL),JSON_ARRAY(RETURNING TEXT FORMAT JSON),
      JSON_ARRAY(NULL,1,NULL,FALSE NULL ON NULL RETURNING TEXT FORMAT JSON),
      JSON_ARRAY(NULL,1,NULL,FALSE),JSON_ARRAY(JSON_ARRAY(1)),
      JSON_ARRAY('[1]', '{}', 'true','null')""",
      [("[]", "[]", "[null]", "[]", "[]", "[null,1,null,false]", "[1,false]",
        '["[1]"]', '["[1]","{}","true","null"]')])
    check(db, """SELECT CASE WHEN TRUE THEN JSON_ARRAY() ELSE JSON_ARRAY(0) END,
      JSON_ARRAY() IS JSON ARRAY, '{ "a": [] }' IS JSON OBJECT,
      JSON_EXISTS(JSON_ARRAY(TRUE,NULL,3 NULL ON NULL),'$[1]'),
      JSON_QUERY(JSON_ARRAY(TRUE,NULL,3 NULL ON NULL),'$[1]'),
      JSON_VALUE(JSON_ARRAY(TRUE,NULL,3 NULL ON NULL),'$[2]' RETURNING INTEGER)""",
      [("[]", True, True, True, "null", 3)])
    check(db, "SELECT MIN(JSON_ARRAY(NULL)),MIN(JSON_ARRAY(NULL NULL ON NULL))", [("[]", "[null]")])
    check(db, """SELECT JSON_ARRAY(-2147483648,2147483647,-9223372036854775808,9223372036854775807,
      CAST('123456789012345678901234567890123456.78' AS DECIMAL(38,2)),CAST('0.0100' AS DECIMAL(38,4)))""",
      [("[-2147483648,2147483647,-9223372036854775808,9223372036854775807,"
        "123456789012345678901234567890123456.78,0.0100]",)])
    for value in (5e-324, -5e-324, 1.7976931348623157e308, -2.2250738585072014e-308, -0.0, 0.1):
        verify_items(select_text(db, f"JSON_ARRAY(CAST({quote(repr(value))} AS DOUBLE PRECISION))"), [value])
    for sql in ("SELECT JSON_ARRAY(ARRAY[1,2])", "SELECT JSON_ARRAY(DATE '2024-02-29')",
                "SELECT JSON_ARRAY(X'01')", "SELECT JSON_ARRAY(SELECT 1)", "SELECT JSON_ARRAY(1,)",
                "SELECT JSON_ARRAY(1 NULL ON NULL ABSENT ON NULL)", "SELECT JSON_ARRAY(1 RETURNING JSON)",
                "SELECT JSON_ARRAY(1 FORMAT JSON)"):
        result = db.run(sql)
        assert result[0] == "error", (sql, result)
    check(db, "SELECT is_supported FROM information_schema.sql_features WHERE feature_id IN ('T811','T821') ORDER BY 1", [("NO",), ("NO",)])

    lib, stmt = db.lib, C.c_void_p()
    lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.db_bind_text.restype = C.c_int
    assert lib.db_prepare(db.db, b"SELECT JSON_ARRAY(? NULL ON NULL)", C.byref(stmt)) == 0
    controls = "".join(chr(i) for i in range(32)) + '"\\é😀𐐀\u2028\u2029'
    try:
        cases = ((controls.encode(), False), (b'"\xff"', True),
                 (b"\xed\xa0\x80", True), ("✓".encode(), False))
        for value, bad in cases:
            assert lib.db_bind_text(stmt, 1, value, len(value)) == 0
            status = lib.db_execute(stmt)
            batch = C.POINTER(Batch)()
            if status == 0:
                status = lib.db_next(stmt, C.byref(batch))
            if bad:
                err = lib.db_last_error(db.db).contents
                sqlstate = err.sqlstate
                assert status == -5 and sqlstate == b"22021", (status, sqlstate, db.error())
            else:
                assert status == 1
                cell = batch.contents.columns[0].texts[0]
                out = C.string_at(cell.data, cell.size).decode()
                verify_items(out, [value.decode()])
                assert "\0" not in out
                if value == controls.encode():
                    assert "\\u0000" in out and '\\"' in out and "\\\\" in out
            lib.db_reset(stmt)
    finally:
        lib.db_finalize(stmt)

    rng = random.Random(43092)
    comparisons = 0
    for _ in range(240):
        items = []
        values = []
        for i in range(rng.randrange(12)):
            kind = rng.randrange(6)
            if kind == 0:
                val, sql = None, "NULL"
            elif kind == 1:
                val = bool(rng.randrange(2))
                sql = "TRUE" if val else "FALSE"
            elif kind == 2:
                val = rng.randrange(-(2**63), 2**63)
                sql = f"CAST({quote(str(val))} AS BIGINT)"
            elif kind == 3:
                val = Decimal(rng.randrange(-10**28, 10**28)).scaleb(-rng.randrange(10))
                sql = f"CAST({quote(format(val, 'f'))} AS DECIMAL(38,9))"
            elif kind == 4:
                val = float(f"{rng.randrange(-999999,1000000)}e{rng.randrange(-290,291)}")
                sql = f"CAST({quote(repr(val))} AS DOUBLE PRECISION)"
            else:
                val = "".join(rng.choice("é😀𐐀\u2028\u2029\0\t\n\r\\;\"[]{}'") for _ in range(rng.randrange(18)))
                sql = "JSON_VALUE(" + quote(json.dumps(val, ensure_ascii=bool(i % 2))) + ",'$')"
            values.append(val)
            items.append(sql)
        for option in ("", " ABSENT ON NULL", " NULL ON NULL"):
            if not items and option:
                continue
            raw = select_text(db, "JSON_ARRAY(" + ",".join(items) + option + ")")
            verify_items(raw, values if option.startswith(" NULL") else [v for v in values if v is not None])
            comparisons += 1
    assert lib.db_close(db.db) == 0
    return comparisons


def allocation(library):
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
    state = {"armed": False, "failures": 0}
    addresses = set()

    @allocate
    def alloc(size, _):
        if state["armed"] and size > 600000:
            state["failures"] += 1
            return None
        address = libc.malloc(size)
        if address:
            addresses.add(address)
        return address

    @release
    def free(address, _):
        if address:
            addresses.discard(address)
            libc.free(address)

    cfg = Config()
    lib.db_config_init_sized.argtypes = [C.POINTER(Config), C.c_size_t]
    lib.db_config_init_sized.restype = None
    lib.db_config_init_sized(C.byref(cfg), C.sizeof(cfg))
    cfg.allocate, cfg.release = alloc, free
    assert lib.db_open(C.byref(cfg), C.byref(db.db)) == 0
    lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
    lib.db_bind_text.restype = C.c_int
    statement = C.c_void_p()
    arg = b"\0" * 100000
    assert lib.db_prepare(db.db, b"SELECT JSON_ARRAY(?)", C.byref(statement)) == 0
    try:
        assert lib.db_bind_text(statement, 1, arg, len(arg)) == 0
        batch = C.POINTER(Batch)()
        state["armed"] = True
        status = lib.db_execute(statement)
        if status == 0:
            status = lib.db_next(statement, C.byref(batch))
        state["armed"] = False
        assert status == -2 and state["failures"] > 0, (status, state, db.error())
        lib.db_reset(statement)
        assert lib.db_execute(statement) == 0
        assert lib.db_next(statement, C.byref(batch)) == 1
        value = batch.contents.columns[0].texts[0]
        assert value.size == 600004
        verify_items(C.string_at(value.data, value.size).decode(), [arg.decode()])
    finally:
        lib.db_finalize(statement)
    assert lib.db_close(db.db) == 0
    assert not addresses


def persistence(binary):
    def run(args, sql=b""):
        if isinstance(sql, str):
            sql = sql.encode()
        result = subprocess.run([binary, *args], input=sql, check=False, capture_output=True, timeout=30)
        assert result.returncode == 0, (args, result.stderr)
        return result.stdout

    text = "é😀\0'\\\n"
    command = """CREATE TABLE example (
      id INT PRIMARY KEY, label TEXT, flag BOOLEAN, amount DECIMAL(25,2),
      result TEXT GENERATED ALWAYS AS (JSON_ARRAY(label, flag, amount NULL ON NULL)) STORED,
      defaults TEXT DEFAULT JSON_ARRAY('default', NULL, FALSE NULL ON NULL),
      CHECK (result IS JSON ARRAY), CHECK (defaults IS JSON ARRAY));
"""
    command += f"INSERT INTO example(id,label,flag,amount) VALUES(1,JSON_VALUE({quote(json.dumps(text))},'$'),TRUE,9007199254740993.25),(2,NULL,FALSE,NULL);"
    sql = "SELECT id,HEX(result),HEX(defaults),JSON_VALUE(result,'$[2]' RETURNING DECIMAL(25,2)) FROM example ORDER BY id;"
    with tempfile.TemporaryDirectory(prefix="dsadb-json-array-") as directory:
        path = Path(directory)
        live = ("--database", str(path / "example.db"))
        restored = ("--database", str(path / "restored.db"))
        snapshot = str(path / "example.snap")
        run(live, command)
        raw_dump = run((*live, "--dump"))
        assert b"JSON_ARRAY(label, flag, amount NULL ON NULL)" in raw_dump and b"\0" not in raw_dump
        run(restored, raw_dump)
        run(("--save", snapshot), raw_dump)
        modes = (live, restored, ("--paged", *restored), ("--load", snapshot), ("--paged", "--load", snapshot))
        for args in modes:
            lines = run(args, sql).decode().splitlines()[1:]
            columns = [line.split("\t") for line in lines]
            assert [col[0] for col in columns] == ["1", "2"], (args, columns)
            item = bytes.fromhex(columns[0][1]).decode()
            verify_items(item, [text, True, Decimal("9007199254740993.25")])
            assert columns[0][3] == "9007199254740993.25" and columns[1][3] == "NULL"
            verify_items(bytes.fromhex(columns[1][1]).decode(), [None, False, None])
            for col in columns:
                verify_items(bytes.fromhex(col[2]).decode(), ["default", None, False])
        assert run((*restored, "--dump")) == raw_dump
        run(restored, "INSERT INTO example(id,label,flag,amount) VALUES(3,'again',NULL,0.01);")
        derived = run(restored, "SELECT HEX(result),HEX(defaults) FROM example WHERE id=3;").decode().splitlines()[1]
        a, b = [bytes.fromhex(hex_text).decode() for hex_text in derived.split("\t")]
        verify_items(a, ["again", None, Decimal("0.01")])
        verify_items(b, ["default", None, False])


if __name__ == "__main__":
    comparisons = api(sys.argv[1])
    allocation(sys.argv[1])
    persistence(str(Path(sys.argv[2]).resolve()))
    print(f"JSON_ARRAY: {comparisons} independent oracle comparisons, typed defaults/generated expressions, "
          "logical/live/paged round trips and allocation-failure retry passed")
