Storage policies, and column mirrors that catch up with inserts

A table's column mirror now survives inserts: table.append_serial counts
the write-serial bumps that were pure appends (INSERT's own bumps, the
bulk and fast insert paths; upsert updates bump on their own as edits),
and when every write since the build was one, with the same version and
holes and one new id per new row, the next aggregate reads only the new
rows into arrays that grow by doubling. Any other write rebuilds as
before. A one-row insert before each grouped SUM over 1,000,000 rows:
31.6 ms per pair before, 5.8 ms now, 28.8 ms on rows.

Each table chooses a storage policy: WITH (storage = auto | row |
column), USING heap | columnar, ALTER TABLE SET/RESET (storage) and SET
ACCESS METHOD. row never builds a mirror; column never backs off. The
policy is a row of the hidden table ".table_storage", journaled, logged
and snapshotted like any row, following RENAME and DROP; SHOW CREATE
TABLE and dumps write it. dsadb_storage shows each table's policy and
its mirror's rows, columns, bytes, builds and catch-ups.

tests/storage_policy.py checks the syntax, persistence through live
directories, snapshots and dumps, the policies' behavior, and random
rounds of appends mixed with upserts, REPLACE, same-table triggers,
rollbacks and savepoints, every aggregate with mirrors on and off.
