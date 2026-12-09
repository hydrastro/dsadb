# Resident primary-key range counts

The same Python driver queried two release builds of DSADB on one x86_64
Linux host. Both used the same compiler, the default Makefile optimization
flags and the pinned DSA library. The dataset had 10,000 rows. Each query
counted at most 64 contiguous primary keys. After 50 warm-up queries, each
repeat measured 500 queries and verified the answers against the generated
data. The four invocations ran in 0.26, 0.27, 0.27, 0.26 order, with three
repeats per invocation. Both versions produced matching checksums.

| Release | Median repeat p50 | Median repeat p95 |
| --- | ---: | ---: |
| 0.26.0 | 1,075.49 µs | 1,342.83 µs |
| 0.27.0 | 5.91 µs | 6.58 µs |

The original plan inspected all 10,000 rows per query. The updated plan
probes the existing hash index and computes COUNT from the matching slots.
Latency includes the Python adapter, execution and result fetching. These
numbers describe warm, single-client range counts on this host.

To collect the two embedded engines on NixOS from the repository root, run

```sh
nix run .#benchmark-embedded -- --workload range_count --rows 10000 --queries 500 --warmup 50 --repeat 3
```

Open [the latency plot](p50.svg) or inspect the two JSONL files for every repeat.
