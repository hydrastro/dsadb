# Reading a live store while it changes

One [paged writer](paged-writer.md) and multiple independent paged readers
can share an indexed live directory on a local Linux filesystem. Each reader
sees exactly the commits visible at open, including when it first reads a
page much later. Close and reopen for a newer view. A reader can survive
the writer closing, crashing or being replaced by another paged writer.
A reader runs queries and the session's own statements: cursors,
prepared statements, `SET` and `RESET` of settings (`SET
paged_secondary = on`, say), time zones and search paths.

This is the storage part of S11. It supports overlapping handles in one
process and across processes. Calls on any one handle still require external
serialization. The resident database, server and maintenance tools keep
exclusive access. The wire server still runs on one core.

## Try it in Python

Use the compiled module from the same build for every handle. This example
keeps one reader across a commit and opens another after it.

```python
import dsadb
import tempfile

with tempfile.TemporaryDirectory() as path:
    with dsadb.connect(live=path) as init:
        init.execute("CREATE TABLE t(id INT PRIMARY KEY, n INT)")
        init.execute("INSERT INTO t VALUES (1,0)")
        init.vacuum_indexed()
    with dsadb.connect(live=path, paged_write=True) as w:
        w.execute("SET checkpoint_pages=3, paged_wal_pages=256")
        with dsadb.connect(live=path, reader=True) as first:
            w.execute("UPDATE t SET n=1 WHERE id=1")
            with dsadb.connect(live=path, reader=True) as second:
                assert first.execute("SELECT n FROM t") == [(0,)]
                assert second.execute("SELECT n FROM t") == [(1,)]
                print(first.live_view_stats, second.live_view_stats)
            assert w.live_view_stats["deferred"] == 1
        w.execute("CHECKPOINT")
        assert w.live_view_stats["wal_pages"] == 2
```

For C, use `db_open_live_reader`, `db_open_paged_writer` and `db_close`.
Always check open, commit and close status. For the CLI, start from the
[example account table](paged-writer.md#try-it) and run these in two shells
with the same value of `dir`.

```sh
nix run . -- --database "$dir" --paged --scan-stats
```

Keep the reader open. Query the same key before and after the writer runs.

```sh
nix run . -- --database "$dir" --paged-write --scan-stats \
  --set paged_wal_pages=256 -e 'UPDATE account SET balance=17 WHERE k=7'
```

## Four locks and their lifetimes

The protocol uses nonblocking advisory `flock` on existing file descriptors.
It works with older binaries that take the exclusive directory lock. The
data file and the WAL are those of the store's current generation of
files: `dsadb.pages` and `dsadb.wal` until an
[online compaction](paged-writer.md#online-compaction) makes the next
(`dsadb.pages.1` and `dsadb.wal.1`, named by `dsadb.generation`), which a
binary from before online compactions does not open.

| Object | Paged reader | Paged writer |
| --- | --- | --- |
| Store directory | Shared until close | Shared until close |
| `dsadb.ready` directory | None | Exclusive until close |
| Data file | Shared until close | Exclusive during checkpoint |
| WAL | Shared during capture | Exclusive during append and publication |

The reader locks the data file before capturing the WAL. DSA recovers a
private page-to-frame map and the handle syncs the log before releasing
the WAL lock. SQL replay, reads and joins can continue while new commits
append frames. Even an update to a partially filled logical page writes
a new frame. Earlier views can still resolve the old frame. A checkpoint
must hold the data file exclusively before overwriting home pages or
reusing the log. On failure the writer rebuilds its WAL map under that
lock or stops serving queries if recovery fails.

Even a reader opened at an empty WAL prevents checkpoint. Close idle
readers promptly, or compact: a reader of an earlier generation holds only
its own files, which no checkpoint touches, and keeps their space until it
closes. Keep the directory and all members in place. Readers
need permission to open the existing store files read/write for recovery.
Use fresh handles in child processes. Inherited descriptors can keep
locks alive until closed or replaced by exec.

## Checkpoint pressure and retries

`checkpoint_pages` is a soft trigger. A commit remains successful when an
automatic checkpoint must wait for readers. The next eligible commit tries
again. An explicit `CHECKPOINT` returns `DB_BUSY` while a reader is open.
Close all readers and run it to return allocated log space to the filesystem.

`SET paged_wal_pages=256` sets a per-writer limit of 256 logical 4 KiB
WAL pages, including two metadata pages. Zero (the default) disables it.
A small commit needs at least two more pages. Allow enough space for
the largest transaction. The limit also caps new preallocation. Lowering
it leaves existing reservations in place until an explicit checkpoint.
It does not cap the data file, transaction scratch space, or replay
metadata. Use [online compaction](paged-writer.md#online-compaction) (VACUUM
on the writer) to shorten the committed change history.

When an append would exceed the limit, the writer discards the incomplete
group, tries to checkpoint the previously committed prefix if present,
then retries once. This can trigger a checkpoint even with
`checkpoint_pages=0`.

| Result | Application response |
| --- | --- |
| `DB_BUSY` on open | Release a competing exclusive handle or retry a short capture conflict with bounded backoff. |
| `DB_BUSY` on commit | A capture overlapped append, or a pinned reader blocked log recycling. Close stale readers and retry the explicit commit. For autocommit, retry the statement. |
| `DB_LIMIT` mentioning `paged_wal_pages` | The transaction does not fit in a fresh log. Roll back or reduce it with a savepoint. Raise the limit before a larger transaction. |
| `DB_IO_UNCERTAIN` | Close, reopen and inspect the committed state before deciding whether to repeat any write. |

## Observe the live view

`db_live_view_stats(db, &stats)` fills a `db_live_view_stats_t` and returns
one for paged live handles. Other handles return zero. Python exposes
`db.live_view_stats` as a dictionary or `None`. Use `--scan-stats` on the CLI.

| C and Python | CLI | Meaning |
| --- | --- | --- |
| `reader` | `view_reader` | True for a pinned read handle |
| `serial` | `view_serial` | Committed stream position in this view |
| `epoch` | `wal_epoch` | DSA WAL generation |
| `wal_pages` | `wal_pages` | Logical log length as observed by this handle |
| `mapped_pages` | `mapped_pages` | Distinct pages mapped to WAL frames |
| `checkpoints` | `view_checkpoints` | Successful checkpoints on this handle |
| `deferred` | `deferred_checkpoints` | Checkpoint attempts blocked on the data lock |

Counters are local to the handle. Multiple attempts can be blocked by
the same reader. A serial only identifies a position within its store
history. See [identity](identity.md) before comparing different stores.

## Reproduce the measurements

```sh
nix run .#benchmark-live-views
nix run .#benchmark-live-views -- --readers 1 4 8 --commits 256 --repeat 5
make test-live-views
make bench-live-views
```

The benchmark uses a fresh indexed store per run, includes a writer-only
baseline and randomizes case order within each repetition. Reader checks
run between timed autocommit updates. The oldest view stays open from
the beginning. Each repetition checks the newest view, drains the log,
reopens the resident store and verifies totals and integrity. The offline
HTML report embeds the manifest, summary and per-commit samples. It
measures retention cost. The separate tests exercise actual process
overlap, writer exit, reader exit, retry and injected checkpoint failure.
