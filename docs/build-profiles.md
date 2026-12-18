# Build profiles

A build can leave subsystems out. `OMIT` lists them:

```sh
make OMIT="gql vector kv"                      # everything else stays in
make BUILD_DIR=build-small OMIT="gql native_graph period spatial fts vector kv"
make test-profile                              # the smallest profile and its smoke test
```

| Name | What leaves the build |
|---|---|
| `gql` | `MATCH ... RETURN` statements ([GQL](gql.md)); `GRAPH_TABLE` stays |
| `native_graph` | the breadth-first search over a compressed sparse row behind `MATCH ANY`; the recursive plan runs instead |
| `period` | period indexes (the interval tree); valid-time filters scan |
| `spatial` | the `ST_` functions and spatial indexes |
| `fts` | `to_tsvector`, `@@`, ranking and text indexes |
| `vector` | the `vector` type, its distances and the k-nearest-neighbor indexes |
| `kv` | the `db_kv_*` key-value API of the C library |

An unknown name stops the build with the list of valid ones.

## What a left-out subsystem does

The engine does not change shape. Each left-out file compiles into stubs:

- a call that needs the subsystem fails with SQLSTATE `0A000`
  (feature not supported), and the message names the `OMIT` item:
  `vector support is not in this build (OMIT=vector)`;
- index maintenance becomes a no-op and the planner sees no index, so a
  query that a left-out index would have served scans instead and returns
  the same rows;
- searches that have a general plan (`MATCH ANY` without `native_graph`,
  valid-time filters without `period`) keep working through that plan.

Settings stay listed in `SHOW ALL` either way, so a configuration file
works with every profile; `native_graph_search = on` simply has nothing
to turn on.

## Size

With every item left out, the stripped shell goes from 3.45 MB to
3.12 MB and the library's code shrinks by about 7%. Most of the code is
the SQL engine, the storage and the server, which every profile keeps.
The point of a profile is a smaller surface to audit and to ship, not a
much smaller file.

## Testing a profile

`make test-profile` builds the smallest profile into
`build/profile-min` and runs `tests/build_profile.sh` on its shell: the
core engine answers, and every left-out feature fails with `0A000`.
The same script fails on a full build, which is how it checks itself.
