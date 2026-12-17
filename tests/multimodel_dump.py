"""One committed graph/JSON/TTL workload survives CLI logical export and import."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

import dsadb
from multimodel_labeled import (
    CITIES,
    NEXT_LIVES,
    PEOPLE,
    RESIDENCE,
    VISITS,
    exercise,
    expect_error,
    expected,
    failed_batch,
    observe,
)


RAW_DUPLICATE = r'{"outer":{"a":1,"\u0061":2}}'
RAW_OUTER = r'{"a":1,"\u0061":2}'
RAW_ACCEPTED = '{"outer":{"z":3}}'


def executable(cli, *args, data=b""):
    proc = subprocess.run([cli, *map(str, args)], input=data, capture_output=True,
                          timeout=30, check=False)
    assert proc.returncode == 0, (args, proc.returncode, proc.stderr)
    return proc.stdout


def modify_policy(db):
    for sql in ("CREATE ROLE json_reader",
                "GRANT SELECT ON people TO json_reader",
                "GRANT SELECT ON cities TO json_reader",
                "GRANT SELECT ON lives TO json_reader",
                "ALTER TABLE people ENABLE ROW LEVEL SECURITY",
                """CREATE POLICY people_doc ON people
                   USING (payload IS JSON OBJECT WITH UNIQUE KEYS)"""):
        db.execute(sql)


def observe_policy(db):
    # The policy uses the checked JSON predicate to hide person 1 after
    # decoding the duplicate key. The query also checks physical rows.
    db.execute("SET SESSION AUTHORIZATION json_reader")
    try:
        assert db.execute("SELECT id FROM people ORDER BY id") == [(2,)]
        assert db.execute(RESIDENCE) == expected(NEXT_LIVES, PEOPLE - {1}, CITIES)
        expect_error(db, VISITS, "42501")
    finally:
        db.execute("SET SESSION AUTHORIZATION DEFAULT")


def observe_payload(db):
    assert db.execute("SELECT id,payload FROM people ORDER BY id") == [
        (1, RAW_DUPLICATE), (2, RAW_ACCEPTED)]
    assert db.execute("""SELECT id, JSON_QUERY(payload, '$.outer')
                         FROM people ORDER BY id""") == [
        (1, RAW_OUTER), (2, '{"z":3}')]


def observe_expiry_rows(db):
    for table, active, permanent in (("warrants", 125, 200), ("balance", 275, 400)):
        assert db.execute(f"SELECT k,v,CAST(deadline AS VARCHAR(40)) FROM {table} ORDER BY k") == [
            (1, active, "2040-02-29 12:00:10"), (2, permanent, None)]
        for cutoff, wanted in (("2040-02-29 12:00:09.999999", [(active,), (permanent,)]),
                               ("2040-02-29 12:00:10", [(permanent,)])):
            assert db.execute(f"""SELECT v FROM {table} WHERE deadline IS NULL
                                   OR deadline > CAST(? AS TIMESTAMP(6)) ORDER BY k""", (cutoff,)) == wanted


def observe_key_maps(db):
    a = db.kv("warrants", "k", "v", expiry="deadline")
    b = db.kv("balance", "k", "v", expiry="deadline")
    db.set_clock("2040-02-29 12:00:09.999999")
    assert a.get(1) == 125 and b.get(1) == 275
    assert a.deadline(1) == b.deadline(1) == "2040-02-29 12:00:10"
    db.set_clock("2040-02-29 12:00:10")
    assert a.get(1) is dsadb.MISSING and b.get(1) is dsadb.MISSING
    assert a.get(2) == 200 and b.get(2) == 400
    db.set_clock("2040-02-29 12:00:00")


def verify_restore(live, row_security=True):
    with dsadb.connect(live=str(live)) as db:
        db.integrity_check()
        observe(db, changed=True)
        observe_payload(db)
        observe_expiry_rows(db)
        expect_error(db, "DROP TABLE cities CASCADE", "2BP01")
        if row_security:
            observe_policy(db)
            try:
                db.kv("warrants", "k", "v", expiry="deadline")
            except dsadb.Error as error:
                assert "use SQL for databases with row security" in str(error), error
            else:
                raise AssertionError("map view silently accepted a policy-enabled store")
        else:
            # KV handles deliberately reject any store with row security
            # metadata. Use the paired pre-policy export for native checks.
            observe_key_maps(db)
            failed_batch(db)
            observe(db, changed=True)
            observe_key_maps(db)


def main(cli):
    with TemporaryDirectory(prefix="dsadb-multimodel-dump-") as directory:
        work = Path(directory)
        original = work / "original"
        snapshot = work / "pinned.snap"
        pre_policy = work / "before-policy.snap"
        with dsadb.connect(live=str(original)) as db:
            exercise(db)
            db.save_indexed(str(pre_policy))
            modify_policy(db)
            observe_policy(db)
            observe_payload(db)
            db.save_indexed(str(snapshot))

        sources = (("live", ("--database", original)),
                   ("loaded", ("--load", snapshot)),
                   ("paged", ("--paged", "--load", snapshot)))
        for label, args in sources:
            dump = executable(cli, *args, "--dump")
            assert dump.startswith(b"-- dsadb") and dump.count(b"CREATE PROPERTY GRAPH") == 1
            restored = work / f"restored-{label}"
            executable(cli, "--database", restored, data=dump)
            verify_restore(restored)

        # The physical checkpoint must continue to export its own
        # committed state even after the source WAL has moved on.
        with dsadb.connect(live=str(original)) as db:
            db.execute("DROP PROPERTY GRAPH town")
            expect_error(db, RESIDENCE, "42704")
        dump = executable(cli, "--paged", "--load", snapshot, "--dump")
        final = work / "restored-pinned"
        executable(cli, "--database", final, data=dump)
        verify_restore(final)

        paired = work / "restored-pre-policy"
        dump = executable(cli, "--paged", "--load", pre_policy, "--dump")
        executable(cli, "--database", paired, data=dump)
        verify_restore(paired, row_security=False)
    print("Logical restore preserves labeled graph, JSON, RLS and TTL state from five sources")


if __name__ == "__main__":
    main(sys.argv[1])
