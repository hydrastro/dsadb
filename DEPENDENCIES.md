# Dependency provenance

| Dependency | Pinned source | Use |
| --- | --- | --- |
| DSA | https://github.com/hydrastro/dsa/tree/89d67ce1417fa0e2f115034e9b329c5fc9841486 | Allocation context/arenas, vectors, Swiss catalog, Robin Hood indexes, pager, POSIX file store, WAL, fault store and CRC-32 |
| nixpkgs | https://github.com/NixOS/nixpkgs/tree/3109eaae18e09d0b8aef23dc2579e7d94b8d4b4e | Nix build and development packages |

The DSA revision is identical in `flake.nix`, `flake.lock` and `scripts/fetch-dsa.sh`.
Sources are fetched rather than copied into this archive. Upstream DSA's
`LICENSE` at that revision is headed **DO WHATEVER LICENSE**, granting use
without restrictions or conditions and disclaiming warranties. Consult the
checked-out license for its full text; it is not an MIT license.

TPCAS `b5a060552bdb7d1bdb255b19e51bf43eb34759cb` was inspected but is not linked
or fetched by this project. SQLite is used through Python only as a testing
oracle. No license choice for the newly authored engine is imposed here;
choose the project license before a public release.
