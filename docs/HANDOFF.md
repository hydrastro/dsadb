# Continuing from 0.7.0

This release descends from the supplied 0.6.0 checkpoint at e8912c9.
The engine, public C API and tests compile in strict C89. The flake pins
hydrastro/dsa at 89d67ce1417fa0e2f115034e9b329c5fc9841486.

## Reproduce

```sh
nix flake check --no-write-lock-file -L
nix run . -- --sort-memory 1 --sort-stats < examples/spill.sql
nix run . -- --database "$PWD/demo.db" -e 'SELECT name,balance FROM accounts WHERE id=1;'
```

The example sends four distinct tuples into row limiting. Three share
the highest quantity. FETCH FIRST ROW WITH TIES returns those three. With
one-row runs the diagnostic reports six inputs, six initial runs, three
merge passes and two duplicates removed.

## Implementation notes

- The compiler binds DISTINCT ordering keys to projected slots. The sorter
  compares ORDER BY keys followed by the whole tuple, so one pass handles
  ordering and duplicate elimination. Peer comparisons for WITH TIES use
  only the explicit order keys.
- Packed in-memory runs use DSA vector sorting. The four anonymous tapes
  use a private, process-local format. A distinct type-tag delimiter ends
  each run. Physical EOF while reading a run is an I/O error. Merge steps
  discard equal records before the next pass. The database and snapshot
  formats are independent of this temporary codec.
- A spilled batch owns the text it returns until the caller advances that
  cursor. WITH TIES owns a separate copy of the boundary keys. Another
  cursor's fetch, reset or finalization cannot invalidate either one.
- The query planner can extract scalar primary-key lookups and join equality
  keys from AND conditions. It prefers a right primary key over a transient
  hash join. The executor checks the whole predicate on each candidate.
- VACUUM writes a replacement live segment through the DSA WAL. Durable
  sync precedes nonallocating row-slot packing and primary-key repair.
  Checkpointing then reclaims old physical pages.

## Remaining work

GROUP BY states and aggregate-local DISTINCT sets still use resident hash
maps. For bounded input grouping, partition or sort the *group key and
aggregate inputs*, respecting FILTER before argument evaluation. Exercise
empty groups, NULLs, multiple distinct arguments and group keys containing
binary text. Group output and temporary input have different text lifetimes.

Base tables and primary-key indexes are resident. On-demand table pages,
persistent secondary indexes and concurrent snapshots are separate storage
milestones. The current WAL and snapshot formats can be read by 0.6.0.
The platform coverage and fault-test results are in [validation.txt](validation.txt).
