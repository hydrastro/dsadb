# Dependency provenance

| Dependency | Pinned source | Use |
| --- | --- | --- |
| DSA | https://github.com/hydrastro/dsa/tree/e1997569bf7670a950acea1415c8b65407bbd77e | Allocation context/arenas, vectors, Swiss catalog, Robin Hood indexes, inverted indexes (text search), pager, POSIX file store, WAL (with its CRC-32C) and fault store; page CRC-32s are the engine's own (`src/crc.c`, identical values) |
| nixpkgs | https://github.com/NixOS/nixpkgs/tree/3109eaae18e09d0b8aef23dc2579e7d94b8d4b4e | Nix build and development packages |

The DSA revision is identical in `flake.nix`, `flake.lock` and `scripts/fetch-dsa.sh`.
Sources are fetched rather than copied into this repository. Upstream DSA's
`LICENSE` at that revision is headed **DO WHATEVER LICENSE**, granting use
without restrictions or conditions and disclaiming warranties. Consult the
checked-out license for its full text; it is not an MIT license.

## Optional test tools

`tests/server.py` uses psycopg 3, psql and pgbench when they are present
(PostgreSQL's client programs); the server follows PostgreSQL's documented
frontend/backend protocol 3.0 and contains no PostgreSQL code.

## PostgreSQL-derived code

`src/tsparser.c` ports PostgreSQL 16's default text search parser
(`src/backend/tsearch/wparser_def.c`: its state tables are copied as they
are) and the zero-width ranges of `src/include/common/unicode_nonspacing_table.h`.
`ts_headline` in `src/fts.c` (the headline word list, TS_execute_locations,
hlCover, mark_hl_words, mark_hl_fragments, generateHeadline and the option
list reader) follows `src/backend/tsearch/wparser_def.c`, `ts_parse.c`,
`src/backend/utils/adt/tsvector_op.c` and
`src/backend/commands/tsearchcmds.c`; websearch_to_tsquery follows
`src/backend/utils/adt/tsquery.c` (gettoken_query_websearch,
parse_or_operator, makepol). `src/jsonpath.c` follows PostgreSQL 16's
jsonpath: its grammar and scanner (`src/backend/utils/adt/jsonpath_gram.y`,
`jsonpath_scan.l`), its evaluation (`jsonpath_exec.c`), its output
(`jsonpath.c`), the scale of a numeric quotient (`numeric.c`,
select_div_scale) and, for `.keyvalue()`'s ids, the layout of binary jsonb
(`jsonb_util.c`). All are adapted to this engine's structures.
Those files are distributed under the PostgreSQL License:

> PostgreSQL Database Management System
> (also known as Postgres, formerly known as Postgres95)
>
> Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
>
> Portions Copyright (c) 1994, The Regents of the University of California
>
> Permission to use, copy, modify, and distribute this software and its
> documentation for any purpose, without fee, and without a written agreement
> is hereby granted, provided that the above copyright notice and this
> paragraph and the following two paragraphs appear in all copies.
>
> IN NO EVENT SHALL THE UNIVERSITY OF CALIFORNIA BE LIABLE TO ANY PARTY FOR
> DIRECT, INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES, INCLUDING
> LOST PROFITS, ARISING OUT OF THE USE OF THIS SOFTWARE AND ITS
> DOCUMENTATION, EVEN IF THE UNIVERSITY OF CALIFORNIA HAS BEEN ADVISED OF THE
> POSSIBILITY OF SUCH DAMAGE.
>
> THE UNIVERSITY OF CALIFORNIA SPECIFICALLY DISCLAIMS ANY WARRANTIES,
> INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY
> AND FITNESS FOR A PARTICULAR PURPOSE.  THE SOFTWARE PROVIDED HEREUNDER IS
> ON AN "AS IS" BASIS, AND THE UNIVERSITY OF CALIFORNIA HAS NO OBLIGATIONS TO
> PROVIDE MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.

PostgreSQL 16 also serves as a testing oracle (tests/fts_postgres16.txt,
tests/fts_parser_postgres16.txt, tests/headline_postgres16.txt,
tests/intervals_postgres16.txt, tests/jsonpath_postgres16.txt,
tests/pg_dump_sample.sql).

The letter and space ranges in `src/tsparser.c` were generated from glibc
2.39's `C.UTF-8` locale (`iswalpha`, `iswspace`), the classification a
PostgreSQL server in a UTF-8 locale applies; glibc derives them from the
Unicode Character Database.

TPCAS `b5a060552bdb7d1bdb255b19e51bf43eb34759cb` was inspected but is not linked
or fetched by this project. SQLite is used through Python only as a testing
oracle.
