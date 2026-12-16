# Identity across writes, rewrites and forks

The planner intersects row slots only while it has a pinned read view.
A [live index](live-index.md) scopes slot references to one physical
generation and records the compacted segment boundary. The primary
database format and public ID width are unchanged.

| Identifier | What remains stable | Counterexample or limit | Fixture |
| --- | --- | --- | --- |
| Row slot | The current physical layout and protected cursor lifetime | VACUUM packs holes. The R-tree must discard moved slots. | `tests/hybrid.py` indexes, churn |
| Primary key | A unique user key at a given moment | A single UPDATE can swap two keys between physical rows. | `tests/identity.py` test_identity_boundaries |
| Table name | Resolves an object in a particular catalog and schema | RENAME preserves rows. DROP followed by CREATE can reuse the name and first ID. | Same fixture |
| ROW_ID() | Surviving rows across key changes, column addition, rename, VACUUM, checkpoint and reopen | An aborted insert can release its ID. TRUNCATE normally continues the counter. RESTART IDENTITY resets it. Two restores can allocate the same ID to different rows. | `tests/identity.py` test_persistence, test_identity_boundaries |
| ROW_ID() space | Values 1 through 4,294,967,295 within one table incarnation | At the limit an insert fails. A portable snapshot retains the high-water mark including after deletion. | `tests/identity.py` test_format, test_persistence |
| pg_stat_database.xact_commit | A monitoring counter during an open handle | It can increase after a read and starts over after reopen. | `tests/replication.py` history_boundaries |
| db_stream_serial | A position in one store history. A checkpoint and a rolled-back insert preserve it. | Two histories can occupy the same position while holding different data. | Same fixture |
| db_identity | The history copied by a base backup and retained across compaction | Promotion renews it. db_history_find identifies the last shared serial on a recorded ancestor. Old ancestor records have limited retention. | Same fixture calls db_identity_renew directly. The wire promotion tests are separate. |
| db_store_instance | Physical lineage of append-only pages | A base backup owns its own instance. A physical rewrite can change the instance without changing the history. | Same fixture |

The next storage design needs a durable table incarnation, an identity
generation for explicit resets, a logical row ID and a version tied to the
correct history. Map those references to local slots at read time. Do not
persist a naked slot, a catalog name, a physical instance or a statistics
counter as a cross-restart reference. Portable snapshot imports and
independent branches need explicit identity semantics before external
references can survive them.

Run `python3 tests/identity.py build/dsadb` and
`python3 tests/replication.py build/libdsadb.so` after building the CLI
and shared library. The latter uses the embedded replication API and a
temporary archive, without a running server.
