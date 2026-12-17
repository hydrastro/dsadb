#!/usr/bin/env python3
"""Exercise persisted JSON behavior through dsadb's logical SQL export.

Usage: python3 tests/sql_json_dump.py /path/to/dsadb
All databases, snapshots, and exported SQL are disposable test fixtures.
"""
from decimal import Decimal
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile


def quoted(text):
    return "'" + text.replace("'", "''") + "'"


def scalar(text):
    return "NULL" if text is None else quoted(text)


def run(binary, args=(), sql=None, state=None, raw=False):
    data = b"" if sql is None else sql if isinstance(sql, bytes) else sql.encode()
    result = subprocess.run([binary, *args], input=data, capture_output=True, timeout=30)
    if state:
        assert result.returncode == 1 and state.encode() in result.stderr, (args, state, result)
    else:
        assert result.returncode == 0, (args, result.stderr, result.stdout[-1500:])
    return result.stdout if raw else result.stdout.decode()


def body_rows(binary, args, query):
    lines = run(binary, args, query).splitlines()
    return [line.split("\t") for line in lines[1:]]


def unhex(value):
    return None if value == "NULL" else bytes.fromhex(value).decode()


ROWS = """SELECT id, HEX(doc), HEX(fragment), HEX(decoded), valid
    FROM docqa.events ORDER BY id;"""
PERMISSIVE = """SELECT id, HEX(doc), doc IS JSON, doc IS JSON WITH UNIQUE KEYS,
    HEX(JSON_QUERY(doc,'$."é"')), HEX(JSON_QUERY(doc,'$'))
    FROM docqa.permissive ORDER BY id;"""
PLAN = "EXPLAIN SELECT id FROM docqa.events WHERE JSON_VALUE(doc, '$.key' RETURNING TEXT)='Ω';"
DEFAULT_DOC = '{"key":"default","value":{"ok":true}}'
# Leading and interior NULs, apostrophe, escaped slash, UTF-8 and a digit
# after NUL: all are separate bytes in DSADB's counted character strings.
DEFAULT_TEXT = "\0x'\\😀\0" + "7"
DECODED = "é'\\; --\n\t\0" + "9𐐀"
FRAGMENT = r'{ "amount" : 922337203685477580812345, "exponent": -0.000e+4000, "grin":"\uD83D\uDE00"}'
COMPLEX = '{"key":"Ω","value": ' + FRAGMENT + ',"decoded":' + json.dumps(DECODED) + '}'
NULL_DOC = '{"key":"json-null","value":null}'
MISSING_DOC = '{"key":"will-replace","other":"missing"}'
# Use an explicit source token for duplicate keys: constructing a Python
# dict here would erase the first occurrence and weaken the oracle.
DUPLICATE_DOC = r"""{"é":1,"e\u0301":2,"\u00E9":3,"q":"backslash\\ and apostrophe'"}"""
def make_events():
    rng = random.Random(60823)
    records = [(1, DEFAULT_DOC, '{"ok":true}', DEFAULT_TEXT),
               (2, COMPLEX, FRAGMENT, DECODED),
               (3, NULL_DOC, "null", DEFAULT_TEXT),
               (4, MISSING_DOC, "{}", DEFAULT_TEXT),
               (5, None, None, DEFAULT_TEXT)]
    for i in range(6, 43):
        body = {"number": rng.randrange(-10**30, 10**30), "string": "é😀'\\\n\0", "array": [i, None, False]}
        fragment = json.dumps(body, ensure_ascii=bool(rng.randrange(2)), separators=(",", ":"))
        records.append((i, '{"key":"case' + str(i) + '","value":' + fragment + '}', fragment, DEFAULT_TEXT))
    return records


def seed(records):
    default_expr = quoted(json.dumps(DEFAULT_TEXT, ensure_ascii=False))
    contents = f"""CREATE SCHEMA docqa;
CREATE TABLE docqa.events(
    id INTEGER PRIMARY KEY,
    doc TEXT DEFAULT JSON_QUERY('{{"d":{DEFAULT_DOC}}}', '$.d' ERROR ON EMPTY),
    fragment TEXT GENERATED ALWAYS AS (JSON_QUERY(doc,'$.value' EMPTY OBJECT ON EMPTY)) STORED,
    decoded TEXT DEFAULT JSON_VALUE({default_expr}, '$'),
    valid BOOLEAN GENERATED ALWAYS AS (doc IS JSON OBJECT WITH UNIQUE KEYS) STORED,
    CHECK (doc IS JSON OBJECT WITH UNIQUE KEYS));
CREATE UNIQUE INDEX events_code ON docqa.events(JSON_VALUE(doc, '$.key' RETURNING TEXT));
CREATE TABLE docqa.permissive(
    id INTEGER PRIMARY KEY,
    doc TEXT CHECK (doc IS JSON VALUE WITHOUT UNIQUE KEYS));
CREATE VIEW docqa.existing AS SELECT id FROM docqa.events WHERE JSON_EXISTS(doc,'$.value');
INSERT INTO docqa.events(id) VALUES(1);
"""
    for key, doc, _, text in records[1:]:
        cols = "id,doc,decoded" if key == 2 else "id,doc"
        vals = f"{key},{scalar(doc)}"
        if key == 2:
            vals += ",JSON_VALUE(" + quoted(doc) + ",'$.decoded' ERROR ON EMPTY)"
        contents += f"INSERT INTO docqa.events({cols}) VALUES({vals});\n"
    contents += "INSERT INTO docqa.permissive VALUES (1," + quoted(DUPLICATE_DOC) + "),(2,'null'),(3,NULL);\n"
    return contents


def independent(records):
    want = []
    for key, raw, fragment, decoded in records:
        if raw is not None:
            oracle = json.loads(raw, parse_float=Decimal, parse_int=Decimal)
            assert type(oracle) is dict
            assert json.loads(fragment, parse_float=Decimal, parse_int=Decimal) == oracle.get("value", {})
            assert decoded == oracle.get("decoded", DEFAULT_TEXT)
        want.append((key, raw, fragment, decoded, None if raw is None else "TRUE"))
    return want


def verify(binary, args, expected):
    got = [(int(key), unhex(doc), unhex(fragment), unhex(decoded), None if flag == "NULL" else flag)
           for key, doc, fragment, decoded, flag in body_rows(binary, args, ROWS)]
    assert got == expected, (args, got, expected)
    permissive = [
        (int(key), unhex(doc), valid, unique, unhex(match), unhex(root))
        for key, doc, valid, unique, match, root in body_rows(binary, args, PERMISSIVE)
    ]
    assert permissive == [(1, DUPLICATE_DOC, "TRUE", "FALSE", "3", DUPLICATE_DOC),
                          (2, "null", "TRUE", "TRUE", None, "null"),
                          (3, None, "NULL", "NULL", None, None)], (args, permissive)
    pairs = json.loads(DUPLICATE_DOC, object_pairs_hook=list)
    assert [value for key, value in pairs if key == "é"] == [1, 3]
    assert json.loads(DUPLICATE_DOC)["é"] == json.loads(permissive[0][4])
    ids = [[str(key)] for key, raw, _, _, _ in expected if raw and "value" in json.loads(raw)]
    assert body_rows(binary, args, "SELECT id FROM docqa.existing ORDER BY id;") == ids


def restore(binary, args, export, mode=b""):
    # The dump is an ordinary SQL script. For a live database, use a fresh
    # staging destination and verify it before any external promotion.
    return run(binary, args, mode + export)


def after_restore(binary, args):
    assert "SEARCH USING UNIQUE KEY events_code" in run(binary, args, PLAN)
    for bad in ("[0]", r'{"é":1,"\u00e9":2}', '{"a":[0,]}'):
        run(binary, args, "INSERT INTO docqa.events(id,doc) VALUES(700," + quoted(bad) + ");", state="23514")
    run(binary, args, "INSERT INTO docqa.events(id,doc) VALUES(701," + quoted(COMPLEX) + ");", state="23505")
    run(binary, args, "BEGIN; INSERT INTO docqa.events(id,doc) VALUES(702,'{}');"
                     "INSERT INTO docqa.events(id,doc) VALUES(703,'[2]'); COMMIT;", state="23514")
    assert body_rows(binary, args, "SELECT COUNT(*) FROM docqa.events WHERE id >= 700;") == [["0"]]
    moved = '{"key":"updated","value":[6]}'
    run(binary, args, "UPDATE docqa.events SET doc=" + quoted(moved) + " WHERE id=1; INSERT INTO docqa.events(id) VALUES(43);")
    got = body_rows(binary, args, "SELECT id,HEX(doc),HEX(fragment),HEX(decoded),valid"
                    " FROM docqa.events WHERE id IN (1,43) ORDER BY id;")
    assert got == [[str(key)] + [text.encode().hex().upper() for text in row] + ["TRUE"]
                   for key, row in ((1, (moved, "[6]", DEFAULT_TEXT)),
                                    (43, (DEFAULT_DOC, '{"ok":true}', DEFAULT_TEXT)))], got
    assert body_rows(binary, args, "SELECT id FROM docqa.events WHERE JSON_VALUE(doc,'$.key' RETURNING TEXT)='default';") == [["43"]]
    assert body_rows(binary, args, "SELECT id FROM docqa.events WHERE JSON_VALUE(doc,'$.key' RETURNING TEXT)='updated';") == [["1"]]


def main(binary):
    records = make_events()
    expected = independent(records)
    with tempfile.TemporaryDirectory(prefix="dsadb-json-dump-") as work:
        source = str(Path(work) / "source.db")
        target = str(Path(work) / "restored.db")
        snap = str(Path(work) / "restored.snap")
        source_args = ("--database", source)
        target_args = ("--database", target)
        run(binary, source_args, seed(records))
        verify(binary, source_args, expected)
        export = run(binary, (*source_args, "--dump"), raw=True)
        assert b"\0" not in export and b"\\000" in export, "SQL backup contains raw NUL or omitted its escape"
        assert b"DEFAULT E'" in export
        assert b"GENERATED ALWAYS AS" in export
        assert b"events_code" in export
        restore(binary, target_args, export)
        restore(binary, ("--save", snap), export, b"SET standard_conforming_strings=off;\n")
        for args in (target_args, ("--load", snap), ("--paged", "--load", snap)):
            verify(binary, args, expected)
        # The paged live opener does not yet support the expression-index
        # fixture. Exercise the same rows and other definitions in that
        # mode using a dump that omits only that secondary index.
        index_statements = [line for line in export.splitlines(keepends=True)
                            if line.startswith(b'CREATE UNIQUE INDEX "events_code" ')]
        assert len(index_statements) == 1
        reduced = ("--database", str(Path(work) / "restored-paged.db"))
        restore(binary, reduced, export.replace(index_statements[0], b"", 1))
        verify(binary, ("--paged", *reduced), expected)
        assert run(binary, (*target_args, "--dump"), raw=True) == export
        assert run(binary, ("--load", snap, "--dump"), raw=True) == export
        after_restore(binary, target_args)

        needle = quoted(MISSING_DOC).encode()
        assert export.count(needle) == 1, "tamper fixture must identify exactly one tuple"
        for i, bad in enumerate(('{"bad":[0,]}', r'{"é":1,"\u00E9":2}', '[0]')):
            failed = ("--database", str(Path(work) / f"aborted-{i}.db"))
            corrupt = export.replace(needle, quoted(bad).encode(), 1)
            # Failure must leave a previously published snapshot unchanged
            # and must not publish a new snapshot at all.
            before = Path(snap).read_bytes()
            run(binary, ("--save", snap), corrupt, state="23514")
            assert Path(snap).read_bytes() == before
            unpublished = Path(work) / f"unpublished-{i}.snap"
            run(binary, ("--save", str(unpublished)), corrupt, state="23514")
            assert not unpublished.exists()
            run(binary, failed, b"BEGIN;\n" + corrupt + b"\nCOMMIT;\n", state="23514")
            assert body_rows(binary, failed,
                             "SELECT COUNT(*) FROM information_schema.tables WHERE table_schema='docqa';") == [["0"]]
            assert run(binary, (*failed, "--integrity-check")).strip() == "integrity_check: ok"
            restore(binary, failed, export)
            verify(binary, failed, expected)
    print(f"JSON logical dump: {len(records)} independently checked rows, 4 reopened read modes, "
          "exact decoded TEXT/defaults, executable constraints/generated/index, 3 failed restore/retry cases passed")


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))
