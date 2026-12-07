# 0.3.1 — prepared-read buffer reuse

This update starts from the user-supplied `dsa-db-0.3.0.zip`, verified against
its SHA-256 manifest. SQL features, transactions, storage formats, and pinned
dependencies are preserved.

Previously, every `db_execute()` freed and allocated the result vectors even
when a prepared SELECT retained the same projection types and batch size.
The engine now restarts the cursor while keeping reusable vector capacity.
Binding-dependent type changes rebuild the affected data arrays. Allocation
failure releases the partial batch and permits a later retry.

`db_reset()` still frees the buffers and releases the read guard.
`db_finalize()` still frees all statement resources. Borrowed results expire
at the same API boundaries. Cached capacity remains charged to the database's
memory budget. After `DB_DONE`, bind and execute again directly to reuse it.

New tests verify 1,000 lookups without allocation after warmup, explicit reset
returning memory, restarting an active cursor, INTEGER/NULL/TEXT/BOOLEAN type
transitions, embedded-NUL text, allocation failure and retry, and cleanup.
This removes a concrete source of overhead; no throughput improvement or
comparison with another database is claimed.

## Updating

Extract into a new source directory, or apply the separate patch from the
root of an unmodified 0.3.0 checkout. Keep database and snapshot files outside
the source replacement. Existing 0.3.0 storage formats remain unchanged.
The supplied `flake.lock` is unchanged; the package version is now 0.3.1.

```sh
nix flake check
nix run -- --database demo.db -e "SELECT name,balance FROM accounts WHERE id=1;"
```

Current validation is in `docs/validation.txt`. The original supplied release
record is retained in `docs/validation-0.3.0.txt` as historical evidence.
Nix checks were not rerun on this update host because Nix is unavailable.
