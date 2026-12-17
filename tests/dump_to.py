"""Named and stdout logical backups match; restore every supported source mode."""
import os
import re
from pathlib import Path
import stat
import subprocess
import sys
import tempfile


cli = Path(sys.argv[1]).resolve()


def run(root, *args, data=b"", fail=False):
    p = subprocess.run([cli, *args], input=data, capture_output=True, cwd=root, timeout=30)
    assert (p.returncode != 0) == fail, (args, p.returncode, p.stdout, p.stderr)
    return p


def check_clean(root):
    assert not list(root.glob(".dsadb-dump-*"))


def tests(root):
    live, snap, indexed = root / "live", root / "data.snap", root / "indexed.snap"
    seed = ("CREATE TABLE sample(k INT PRIMARY KEY, txt TEXT, due TIMESTAMP(6)); "
            "INSERT INTO sample SELECT value, CASE WHEN value%13=0 THEN NULL "
            "ELSE 'quoted '' text' END, TIMESTAMP '2040-01-02 00:00:00' "
            "FROM generate_series(1,600);")
    run(root, "--database", live, "-e", seed)
    run(root, "--database", live, "--save", snap)
    run(root, "--database", live, "--save-indexed", indexed)
    run(root, "--database", live, "--vacuum-indexed")
    modes = [
        ("--database", live),
        ("--paged", "--database", live),
        ("--load", snap),
        ("--paged", "--load", snap),
        ("--paged", "--load", indexed),
    ]
    baseline = None
    for i, args in enumerate(modes):
        # Relative and absolute names use the same parent-descriptor path.
        destination = root / f"backup {i}.sql"
        named = destination.name if i % 2 else destination
        stdout = run(root, *args, "--dump").stdout
        assert run(root, *args, "--dump-to", named).stdout == b""
        named_bytes = destination.read_bytes()
        assert named_bytes == stdout
        assert stat.S_IMODE(destination.stat().st_mode) & 0o077 == 0
        if baseline is None:
            baseline = stdout
        else:
            assert stdout == baseline, args
        restored = root / f"restored-{i}"
        run(root, "--database", restored, data=named_bytes)
        q = "SELECT COUNT(*), SUM(k), COUNT(txt), MIN(due), MAX(due) FROM sample;"
        data = run(root, "--database", restored, "-e", q).stdout
        assert data.splitlines()[-1].split(b"\t") == [
            b"600", b"180300", b"554", b"2040-01-02 00:00:00", b"2040-01-02 00:00:00"
        ]
        run(root, "--database", restored, "--integrity-check")
        check_clean(root)

    # Complete version already there, regular file, symlink (dangling),
    # and directory all survive, with no side publication on failure.
    kept = root / "backup 0.sql"
    inode = kept.stat().st_ino
    p = run(root, "--database", live, "--dump-to", kept, fail=True)
    assert b"will not replace" in p.stderr and kept.read_bytes() == baseline
    assert kept.stat().st_ino == inode
    stranger = root / "other.sql"
    stranger.write_bytes(b"keep existing contents\n")
    run(root, "--load", snap, "--dump-to", stranger, fail=True)
    assert stranger.read_bytes() == b"keep existing contents\n"
    dangling = root / "dangling"
    dangling.symlink_to("never-created")
    run(root, "--load", snap, "--dump-to", dangling, fail=True)
    assert os.readlink(dangling) == "never-created" and not (root/"never-created").exists()
    taken = root/"taken"
    taken.mkdir()
    run(root, "--load", snap, "--dump-to", taken, fail=True)
    assert taken.is_dir() and not list(taken.iterdir())
    run(root, "--load", snap, "--dump-to", root/"missing"/"backup.sql", fail=True)
    run(root, "--load", snap, "--dump-to", str(taken)+"/", fail=True)
    bad = root / "not-created.sql"
    run(root, "--load", snap, "--dump-to", bad, "--dump", fail=True)
    run(root, "--load", snap, "--dump-to", bad, "--save", bad, fail=True)
    run(root, "--load", snap, "--dump-to", bad, "-e", "BEGIN; DELETE FROM sample;", fail=True)
    run(root, "--paged-write", "--database", live, "--dump-to", bad, fail=True)
    assert not bad.exists()
    if Path("/dev/full").exists():
        with open("/dev/full", "wb") as full:
            p = subprocess.run([cli, "--load", snap, "--dump-to", bad, "-e", "SELECT 1"],
                               stdout=full, stderr=subprocess.PIPE, cwd=root, timeout=30)
        assert p.returncode and b"output error" in p.stderr and not bad.exists()
    check_clean(root)


def streaming(root):
    live, path, restored = root/"wide", root/"wide.sql", root/"wide-restored"
    payload = "W" * 256
    seed = ("CREATE TABLE t(k INT PRIMARY KEY,v TEXT); INSERT INTO t "
            f"SELECT value,'{payload}' FROM generate_series(1,10000)")
    run(root, "--database", live, "--vacuum-indexed", "-e", seed)
    budget = 524288
    p = run(root, "--database", live, "--paged", "--memory-limit", str(budget),
            "--memory-stats", "--dump-to", path)
    assert path.stat().st_size > budget * 4
    stats = re.search(rb"memory_peak=(\d+) memory_limit=(\d+)", p.stderr)
    assert stats and int(stats[1]) <= int(stats[2]) == budget, p.stderr
    run(root, "--database", restored, data=path.read_bytes())
    p = run(root, "--database", restored, "-e", "SELECT COUNT(*),SUM(k),MIN(CHAR_LENGTH(v)) FROM t")
    assert p.stdout.endswith(b"10000\t50005000\t256\n"), p.stdout
    check_clean(root)
    print(f"Streamed {path.stat().st_size} dump bytes at {int(stats[1])} peak engine bytes")


with tempfile.TemporaryDirectory(prefix="dsadb-dump-file-") as work:
    tests(Path(work))
    streaming(Path(work))
print("Named logical dump: resident, snapshot, paged, restore and no-clobber checks passed")
