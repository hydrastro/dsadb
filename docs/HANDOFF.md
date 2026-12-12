# Continuing from 0.99.8

Most of 0.99.9 is parse-time rewriting in sql.c, read again by a
sub-parser (`q = *p` with `q.sql` set to generated text) into the same
statement. Parameters must keep their textual order: a rewrite that
would read a `?` twice or out of order refuses it (0A000), or, for
UPDATE ... FROM, marks the second copy of a subquery `clone_of` the
first with `parameters = 0`, as row subqueries already did.

- DISTINCT ON: `distinct_on_list` keeps the list's text; `select_rows`
  hands it to `query_tail` when an ORDER BY of this statement follows
  (`p->tail_stmt`, set by `read_query`), else applies it at once;
  `distinct_on_qualify` writes `ROW_NUMBER() OVER (PARTITION BY ... ORDER
  BY ...) = 1` into `s->qualify`, mapping positions and output names to
  the select item's text (`db_projection_t.text_start/end`,
  `db_order_t.text_start/end`).
- UPDATE ... FROM, DELETE ... USING, MySQL's UPDATE t JOIN u ...:
  `joined_scan` finds the spans, `joined_items` turns MySQL's joins into
  FROM items and an ON condition, `joined_rows` writes the standard
  statement and parses it with `modify_rows`, then sets the EXISTS
  query's `clone_of`. `assignment_column` lets a SET target name its
  table, alias or MERGE target (`p->merge_target`).
- `check_execution` (db.c) settles a correlated derived column typed
  DB_UNKNOWN at prepare (a parameter in its select list) at the first
  run and retypes the reading programs.
- `compat_call` (sql.c): other engines' functions as templates where
  "$k" is the k-th argument, used once (`macro_substitute`); DATE_FORMAT
  and STR_TO_DATE turn a literal MySQL format into a format model
  (`mysql_format`). SHA1 and CRC32 are digest.c ops.
- The lexer reads E'...' (`p->escapes`, decoded by `escaped_text`),
  $tag$...$tag$ (`p->dollar`) and `$n` as a name, which
  `function_parameter` (plan.c) maps to the n-th parameter.
  `postgres_function` rewrites PostgreSQL's CREATE FUNCTION (AS body,
  LANGUAGE, IMMUTABLE/STABLE/VOLATILE, STRICT, ...) into the standard form
  before `create_function` reads it.
- SET search_path/timezone/other settings, table options
  (`table_option`), UNLOGGED and WITH ... [NOT] MATERIALIZED are parse
  only; ignored settings are ST_MAINTENANCE with `cursor_flags` 3.
- Set-returning select items: `srf_projection` replaces the item by the
  column v of a LATERAL item "dsadb srf" that `srf_from` adds to FROM
  (GENERATE_SERIES inside a derived table, STRING_TO_TABLE as UNNEST of
  STRING_TO_ARRAY).
- vector.c: the vector ops (after OP_ARRAY_ASSIGN), typed by
  `db_vector_type`, run by `db_vector_function`, which reads arrays of
  DOUBLEs in place (`plain_doubles`, `double_at`). `vector_literal`
  (sql.c) folds a '[...]' operand of an operator into an array literal
  at prepare. `db_collection_assignable` lets TEXT assign to arrays of
  numbers (`db_collection_assign` parses it with `db_vector_text`).
  VECTOR(n) is a column type in `scalar_target_type`; index methods
  other than HASH and BTREE build the ordinary index.

# Continuing from 0.99.7

CONNECT BY is a parse-time rewrite (sql.c, "CONNECT BY" section):
`select_rows` runs `hierarchy_scan` ahead of the select list, which
finds the clauses at depth 0 and records each PRIOR c, CONNECT_BY_ROOT c
and SYS_CONNECT_BY_PATH (x, s) outside START WITH/CONNECT BY as a
`hier_item_t` by text offset. `prefix` turns an item into a column
reference ("dsadb item <i>"); `hierarchy_from` replaces the FROM item by
a derived table whose generated query is WITH RECURSIVE "dsadb
hierarchy" with SEARCH DEPTH FIRST (sibling keys from ORDER SIBLINGS BY,
or the PRIOR columns) and CYCLE on the PRIOR columns; its columns are the
item's, level, connect_by_isleaf, connect_by_iscycle, the items and, without
NOCYCLE, "dsadb loop", which materialize_source turns into the 22000 loop
error (`db_derived_t.loop_column`). `db_table_t.star_columns` keeps * to
the item's columns. START WITH and CONNECT BY are skipped after WHERE;
`query_tail` skips ORDER SIBLINGS BY (`p->hier_tail`). SEARCH BY columns
take DESC (bytes inverted in `hex_key`) and NULLS FIRST/LAST.

Joins: `bind_joins` (plan.c) binds every join's table first when WHERE
may hold join keys, then `join_where_keys` moves each WHERE conjunct
`col = col` or `col = expr` (expr of one other item, `expr_source`) into
the later item's comma, CROSS or INNER join as its ON (unless a RIGHT or
FULL join follows); ON conditions then bind with `s->join_scope` limiting
the items they see. `column_source` resolves a name as bind_column does,
without binding it.

Enumerated types are domains over VARCHAR(63) whose stored text says
`ENUM ('a', ...)` (`enum_clause`, sql.c), which implies a CHECK the text
does not store (`db_domain_def_t.enum_check`). A column of the type binds
with `expr->labels` (`db_enum_labels`, domain.c, cached on the domain's
table entry, and the statement depends on the domain); `emit` follows
its OP_COLUMN with OP_ENUM, which puts the label's position in zone
(DB_ENUM_TAG), and `db_compare_mixed` compares two tagged values by
position. Comparisons, BETWEEN, IN, GREATEST, LEAST and NULLIF with an
operand of the type put OP_ENUM over the others (`operand_labels`,
`emit_enum_comparison`), so a string that is no label is 22P02 (a
literal one as the statement is prepared). Derived tables keep a
column's labels (`result_column`, `tag_derived`); spilled rows keep any
string's zone; byte-wise fast paths leave tagged strings to the
interpreter.

Correlated scalar and EXISTS subqueries keep results by outer values in
`d->memo` (db.c `memo_find`/`memo_keep`) within one execution of a query
(`db_clear_sources` clears it), only for INTEGER, BIGINT, DATE, BOOLEAN,
NULL or plain-text outer values, when `deterministic_query` holds for the
subquery and the query calls no routines, and stops after 512 misses
with fewer hits. Automatic indexes take up to three further correlated
equalities (`auto_extra`), radix-sorted when all INTEGER.

Filtered scans: `db_test_leading` (value.c) finds a comparison or
BETWEEN of a column with INTEGER parameters or literals that a row must
pass for a predicate to pass it: the whole predicate (fast_simple 1 or 4;
`decides` is then set), a conjunct of a fast AND chain without
fast_eager, or one of the prefilter's. It fills `db_leading_t` with the
passing range (`low`, `span`, unsigned) or the outcome table `pass`.
`leading_next` (select.c) walks slots to the next row the comparison
passes or cannot decide (a cell of another type), a chunk of 4096 at a
time between interrupt checks. `s->leading_state` (reset with
`plain_scan`) decides it once per execution: `left_next` uses it for the
WHERE of a plain single-table scan (setting `where_checked` when it
decides), `joined_next` for a single left filter, and the global
aggregate and COUNT(*) loops for their WHERE.

WHERE with subqueries: `prepare` binds the conjuncts without one as
`predicate->prefilter`, which `db_test_program` tests first (`db_test`
inlines it as fast_simple 6 when it is a fast_simple 1 shape). `emit`
puts the subquery-free operand of an AND or OR first when the other has
a subquery and marks the connective (index 1): `eval_node` then stops
once the first operand decides. Unmarked connectives still evaluate
every operand, as the INTEGER evaluator does, so errors stay the same
on both paths (tests/evaluation.py).

# Continuing from 0.99.6

Collations (F690) ride on the values: a TEXT value whose `zone` is
`DB_COLLATE_TAG | collation` (`DB_COLLATE_EXPLICIT` set for COLLATE
written in the query) compares under that collation in
`db_compare_values`, which picks an explicit tag, else the left
operand's, else the right's (`db_collate_pick`); `tuple_hash` hashes
tagged strings with `db_collate_hash`, so every tuple map (grouping,
DISTINCT, set operations, hash joins) follows. string.c has the rules
(`collate_reader`, `db_collate_compare`, `db_collate_fold` for LIKE);
collate.c has the names, CREATE/DROP COLLATION (the hidden table
".collations" maps a name to one of the five built-ins) and the
information_schema enumeration. Tags are set by OP_COLLATE: an explicit
one from the parser, and an implicit one that plan.c's `emit` adds after
an OP_COLUMN of a collated column (`db_expr_t.collation`, set when a
name binds). Programs whose result keeps an argument's tag call
`result_collation` (value.c). Stored cells never carry tags
(`db_copy_cell` clears them); materialized subqueries get their
columns' tags back (`tag_derived`), set operations tag each row from
their arms' projections (`db_set_t.collations`), spilled rows write the
tag, and UNIQUE maps tag keys with their columns' collations
(`db_unique_tag`). Places that read raw cells tag them: hash join keys
(`db_join_key_t.collation`), foreign-key lookups (`tag_parent_keys`,
reference.c), automatic indexes of correlated subqueries (sorted under
the collation the probe needs, `auto_wanted`), and ANY/ALL over a
subquery (`sort_subquery` re-sorts when the operand's collation differs).
Secondary indexes hold raw values: plan_index skips an index with a
collated column, `db_index_key_usable` refuses tagged keys, a UNIQUE
probe whose key has another collation scans, and the radix sort and
fast filter terms leave tagged strings to the interpreter. Snapshots
keep a table's collated columns in bit 30 of its constraint word, and
change-log column definitions with flag 128 and a collation byte.

The compatibility batch is mostly sql.c rewriting into existing ops
(`foreign_call`, `cast_target`, `top_clause`, `maintenance_statement`),
with new ops OP_TO_HEX (format.c), OP_ADD_MONTHS, OP_MONTHS_BETWEEN and
OP_DATEDIFF (temporal.c), and OP_STRING_TO_ARRAY, OP_ARRAY_TO_STRING and
OP_ARRAY_POSITION (collection.c). GENERATE_SERIES of dates and
timestamps types its column from the compiled first argument and steps
with `db_series_step` (db_apply OP_ADD).

# Continuing from 0.99.5

Format models are src/format.c (`db_format_function`, ops OP_TO_CHAR,
OP_TO_DATE, OP_TO_TIMESTAMP, OP_TO_NUMBER after the digest ops);
temporal.c exports `db_encode_date`/`db_decode_date` for it. A UUID
default is a DB_TEXT column with `clock_default` set
(`db_uuid_default`); `db_computed_default` (db.c) fills it wherever a
default is computed, and catalog.c's rebuild gives each existing row
its own when ADD COLUMN or SET DEFAULT adds one.

Register programs (value.c, `reg_compile`/`db_reg_run`): an operand is
`base[mode] + offset` (registers, row, the code array for literals,
parameters), so reading one is the same whatever its kind; leaves other
than columns, parameters and literals become RC_LEAF loads where they
occur. `db_reg_run` writes the value itself and returns DB_DONE to hand
the program back to the interpreter. `b->rtype` records each register's
type when known, so a CASE/COALESCE whose values all have the result's
type emits no RC_CHECK. `reg_select_case`/`reg_select_coalesce` rewrite
a CASE or COALESCE whose later tests and values need no ops into
RC_SEQ..RC_SSAME/RC_IFNULL selects (ELSE first, then the WHENs from the
last), which run every test and pick without a jump; any code between
the jumps keeps the jumping form. tests/expressions.py is the check.
`db_eval` itself only handles lone leaves; `db_eval_compound` the rest.

Hash grouping (`hybrid_build`, select.c) looks a key up before emplacing
it while fewer than half the rows so far made a new group (DSA's emplace
stages a copy of the key on every call); `tuple_equal` compares INTEGER
cells directly.

The benchmark (bench/complete.py) measures each read case in
`--rounds` turns per engine, alternating, and the write workloads plan
by plan with the engines taking turns, so noise on this kind of shared
machine falls on all engines; compare runs by their medians, and use
callgrind instruction counts per row (a C harness that runs a query N
and 0 times) to judge an optimization.

# Continuing from 0.99.4

PIVOT and UNPIVOT (sql.c, before `from_clause`): `pivot_follows` looks
past the first FROM items for the keyword (stopping at commas and
clauses); `pivot_source` compiles those items as "SELECT * FROM items"
for their columns, then writes the query the clause stands for into a
`text_buffer_t` (`pivot_query`: GROUP BY the unnamed columns and one
`agg(...) FILTER (WHERE for = value)` per value and aggregate;
`unpivot_query`: a CROSS JOIN LATERAL (VALUES ...) with the item
literals) and compiles it with a sub-parser as a derived source. A
single base table without parameters is read as written and the column
query is dropped; otherwise it stays a named source ("pivot input",
reachable through `q.scope`). `bare_alias` refuses PIVOT, UNPIVOT, FOR
and LOCK IN as aliases; `system_time_next` makes FROM items take FOR
only for FOR SYSTEM_TIME (queries end with FOR UPDATE etc.).

Materialized views (src/matview.c) and comments (src/comment.c) keep
their data in hidden tables (".matviews", ".comments", reachable only
with `internal_auth`, as authorization.c's ".roles"), so transactions,
snapshots, live logs and readers handle them already. Both run as
statement kinds ST_MATVIEW and ST_COMMENT through the implicit
transaction block in db.c's execute; their SQL is built with the shared
`db_sql_text_t` helpers and run by `db_sql_run` (internal or as the
session). `db_matview_guard` (called after every parse) refuses changes
to a view's table unless `db->matview_writes` is set (REFRESH, DROP
MATERIALIZED VIEW, DROP SCHEMA). `db_comment_need`/`db_comment_follow`
run beside `grants_follow`. information_schema.comments is INFO_COMMENTS.

The INTEGER primary key's index is a `db_keymap_t` (src/keymap.c), not
a bare `ds_rh_map_t`: up to DB_KEY_RUNS runs (arrays of positions for
keys first..first+count-1, DB_NONE for a hole) and a Robin Hood map for
the rest. A key lives in one place; a run's hole may cover a key the map
holds, so lookups fall back to the map. Every `t->index` access goes
through db_keymap_*; `db_keymap_restore` is for undo (no new or longer
run, so no allocation); `reserve_keys` reserves only the map's share.
Keys outside 0..2^31-1 always go to the map.

SHOW, DESCRIBE (`show_statement`) and the compatibility statements are
rewrites in sql.c: SHOW builds an information_schema query and parses it
in the statement's place; USE is SET SCHEMA; CREATE/DROP DATABASE are
the schema statements; INSERT IGNORE sets `skip_conflict`; REPLACE
builds the upsert list (`replace_rows`); ON DUPLICATE KEY UPDATE parses
with `p->duplicate_key` (VALUES(c) is excluded.c). LOCK is ST_LOCK, a
control statement. DEFAULT for an INTEGER primary key binds as a NULL
literal with zone DB_DEFAULT_KEY that insert_rows numbers
(`stmt->default_key`).

# Continuing from 0.99.2

SQL/CLI: src/sqlcli.c and include/sqlcli.h, built as libdsadb-cli.a and
tested by tests/sqlcli.c (in `make test` and scripts/sanitize.sh). To add
a routine: declare it in sqlcli.h with Part 3's name and codes (ISO data
type codes such as SQL_BIGINT 25 and SQL_VARBINARY 61, not ODBC's),
implement it over db.h, list it in `supported_functions`, and test it.
Missing: descriptor handles (SQLGetDescField and the like), SQLPutData
and SQL_NEED_DATA, scrollable cursors, output parameters, SQLStatistics
and SQLForeignKeys.

Table functions (T326): `function_source` (sql.c) reads a call in FROM;
`table_body` compiles the stored body's query as a derived source whose
statement has the function's parameters (as a scalar function's body
does) and whose table has the RETURNS TABLE columns. `d->call` holds the
parameter types and domains; `d->call_args` is a one-row query of the
arguments, read as UNNEST reads its operands, and its outer references
are the FROM item's lateral (or enclosing) references. At run time
`correlate` forwards to call_args and clears the body when the values
change; `materialize_source` calls `bind_table_call` (evaluate the
arguments, assign them to the parameters) and `derived_row` assigns each
row to the declared columns. `check_execution` skips both sources'
column type check.

Overloading (T341): overloads are catalog entries keyed name#2 ...
name#32 (`db_overload_key`, `db_routine_name_length`), probed only once
`db->overloads` is set (by CREATE of an overload, or a snapshot with
one). db.c's `overload_key` picks CREATE's key, `drop_overload` DROP's;
sql.c's `function_call` compiles each fitting overload with
`routine_call` and chains them (`call->overload`, `first_overload`);
scalar.c's `db_overload` picks one when the call is typed and points the
instruction at it. routine.c's `db_call_prepare` picks a procedure by
argument count and rewrites `call_name`.

Modules (P001): `create_module` (sql.c) splits the module into its
routines with `routine_end` and keeps them as `schema_elements`
("CREATE PROCEDURE ..."), which db.c's create path runs as CREATE SCHEMA
runs its elements, with `db->defining_module` set so `routine_text`
stores "/*MODULE key*/ " after FUNCTION or PROCEDURE (read back by
`db_routine_module`). `db_drop_module` drops the marked routines with
`db->dropping_module` set, then the entry; the DROP and OR REPLACE paths
refuse a marked routine otherwise. A new kind of catalog entry needs its
`db_is_*` added wherever the others are listed (grep db_is_schema).

Result sets (T471): a PSM cursor node's `with_return`; routine.c's
`run_block` turns such a cursor, open as its block ends, into a
`db_result_set_t` (`keep_result`: the rows from `next` on, with the
names and types `open_cursor` took from its query), and `db_call` hands
them to the CALL statement (`hand_results`: by `serial`, the order they
opened, at most `result_sets`). db.c: `stmt->result_sets`,
`result_index` (0 is the statement's own result, the OUT row),
`result_row`; `current_result`, `result_batch` (vectors of the set's
types), `db_next_result`; `reset_statement` frees them. A CALL inside a
routine discards them (`run_call` reads only the OUT row).

Set operation inputs are parsed with `p->correlate` set: their outer
references become `d->arm_refs`, bound in the compound's statement by
`bind_arm_refs` (plan.c, through `bind_enclosing`, which also resolves a
function's parameters and a routine's variables) and evaluated before
each input runs (`db_correlate_arm`, from set.c's input_next and the
recursive CTE's run_arm). `retype_compound` types the inputs once the
compound's own outer references have types.

# Continuing from 0.99.1

Latency: each fast path keeps the general path as its fallback and is
compared against it, or against SQLite, by tests/fast_paths.py; extend
that file with each new path. To measure: `make python`, then
`bench/complete.py --rows 10000 --engines dsadb sqlite` (or a case at a
time with callgrind on a small C harness). Shapes are decided once and
cached: `program->fast_state`/`fast_simple` (value.c, reset by
db_check_program), `aggregate->fast` (select.c), `derived->int_keys` and
`int_bits` (db.c, freed by clear_source). Keep new per-program fields
small: tests/paged.py runs joins under a 128 KiB budget, and larger
programs push them onto a slower plan. Weakest cases now: recursive
CTEs, 64-key range counts over the hash primary key (each key probed),
and expressions with more than one operation in a filter.

# Continuing from 0.99.0

Conformance views: `features[]` in information_schema.c is the
supported-features table (feature rows first, then their subfeatures,
contiguous); update it with each feature, and add a probe for it to
tests/conformance.py. `conformance_view` fills sql_features, sql_parts,
sql_implementation_info and sql_sizing (INFO_SQL_FEATURES ..
INFO_SQL_SIZING, after the privilege views' range).

# Continuing from 0.98.0

SQL/PSM functions: function_signature sets `compound` when no RETURN
follows the characteristics; such a function is stored like any other
("FUNCTION ..."), checked at CREATE by db_procedure_check, and its call
sites are OP_CALL with `call->psm` (no inlined body; `call->result`
types it). db_call_function converts the arguments and calls
`db_function_run` (routine.c), which reuses `call->cache` (a run_t with
compiled nodes) or builds one; `run_reset` clears it between calls and
`db_function_cache_free` runs from db_reset through `stmt->psm_calls`.
RETURN is PSM_RETURN: it stores `x->result` and unwinds with RETURNING.

# Continuing from 0.97.0

Procedures: catalog entries whose view_text starts with "PROCEDURE "
(`db_is_procedure`; `db_is_function` is true for both kinds, so every
"not a table" check covers them — function_call and the DROP checks tell
them apart). sql.c parses the stored text with `db_routine_parse` into
`db_psm_t` nodes (`psm_statement` and friends; spans into the text, a
`db_psm_var_t` scope chain per node, FOR loops as marker variables whose
columns are filled when the loop is compiled). routine.c runs them: a
`run_t` per CALL with a frame (`db->frame`, read by OP_VARIABLE through
`db_variable`), `prepare_node` compiling each node's SQL with
`db_prepare_scoped` in the procedure's schema scope (so requirements are
the definer's), `raise` choosing handlers, `read_rows` for FOR and
cursors. Selectors of IF, CASE, WHILE and REPEAT are one compiled
`SELECT CASE WHEN ... THEN n ... ELSE 0 END`. CALL is ST_CALL:
`db_call_prepare` (from db_compile) compiles its arguments and makes one
OP_VARIABLE projection per OUT parameter, read from the callee's frame
by `db_return_row`; db_execute wraps `db_call` in begin/end_implicit.
Not done: functions with compound bodies (OP_CALL would run the
interpreter), dynamic result sets, caching a parsed routine across calls.

# Continuing from 0.96.0

Authorization is authorization.c. State is three hidden tables
(`.roles`, `.members`, `.grants`, made by `ensure_tables`); a key that
starts with `.` is refused by `qualified_name` unless
`db->internal_auth`, which `internal()` sets while it runs its own SQL.
`load` reads them into `db->auth` (roles, members, grants vectors) when
`db->auth_serial` moved; `db_auth_changed` moves it on every change to
the tables, on SET ROLE / SET SESSION AUTHORIZATION, and in
`db_undo_to`. The cache owns the strings that `ids_t` sets point to, so
after any `load` that may reload, recompute the sets (`grant_ids`).
Identifier sets: `session_ids` (user, PUBLIC, current role and what it
contains) for statements, `applicable_ids(c, id)` (id, PUBLIC and roles
granted to either, transitively) for definers, grantors and SET ROLE.
`holds` is the one question; the owner `dsadb` and the object's
owner (`owner_of`: the schema's AUTHORIZATION, `dsadb` for public) hold
everything. Statements record requirements while compiling: sql.c for
USAGE on domains, EXECUTE, REFERENCES, TRIGGER and TRUNCATE's DELETE;
plan.c for SELECT on columns (`require_column`, called where OP_COLUMN
is bound; RETURNING binds with `binding_returning`), INSERT/UPDATE/
DELETE (`require_change`, views also as `db_require_as` on the base),
sequences and joins. A requirement recorded while `db->scope_set` is the
scope schema owner's. db.c's `authorize` checks schema ownership for DDL
and then `db_check_privileges`, cached in `stmt->auth_checked`.
`grants_need`/`grants_follow` keep grants with their objects inside the
statement's transaction. Revocation: `supported` computes the grants
and memberships reachable from owners (a fixpoint), `abandoned` refuses
or deletes the rest. Not done: abandoning views/routines, schema
privileges beyond ownership, a C API that pins the session user.

# Continuing from 0.95.0

Collections: types are `DB_ARRAY + element` and `DB_MULTISET + element`
(`db_is_array`, `db_is_multiset`, `db_element_type`; element 0 means not
yet known, as in `ARRAY[]`). `db_is_string` includes them, so payload
ownership, spills and hashing follow strings; anything that needs the
elements goes through collection.c: `db_collection_unpack` / `_pack`
(multisets are sorted when packed), `_compare` (ORDER BY, keys),
`_equal` (three-valued), `_hash`, `_assign` (store assignment, with the
column's `cardinality`), `_cast`, `_function` (every OP_ARRAY ..
OP_ARRAY_ASSIGN), and the collector used by the aggregates
(ordered.c, `finish_collection`). ARRAY_AGG's extra input is the
constant 1 so a NULL element survives where FILTER's NULL does not.
UNNEST is `unnest_source` in sql.c: it rewrites itself into a derived
table and parses that with a sub-parser (`unnesting` makes `c[[n]]`
OP_ELEMENT_OR_NULL), mapping offsets back with `unnest_offsets`. Derived
tables read enclosing queries: the first FROM item's outer references are
`stmt->left_refs`/`left_programs` (bound by `bind_left_refs`, evaluated by
`enclosed_source` before materializing), a later one's are lateral
references with `join.enclosing` set, so `bind_enclosing` sends them
past the FROM clause. Not done: collections of collections, row types,
UNNEST typing a bare parameter, collation of string elements.

# Continuing from 0.94.0

Schemas: keys are `schema.name` (public objects keep bare keys) and a
schema is the entry `schema.` (`db_is_schema`, view_text "SCHEMA
owner"). schema.c has the helpers: `db_bare_name`, `db_schema_length`,
`db_schema_exists`, `db_name_schema` (the scope's schema or the
session's), `db_scope_enter`/`db_scope_leave` (a stored definition's
schema while it is read), `db_note_name` (bumps `resolution_serial` when
a schema key enters or leaves the catalog), `db_set_schema`. In sql.c,
`qualified_name` reads `[catalog.][schema.]name`, `resolve_name` finds an
unqualified name (default schema, then public), `relation_name` is the
two for references, `object_name(p, defines)` gives a CREATE its key and,
for stored definitions, enters the new object's scope until `db_parse`
restores it. `schema_reference` handles `s.t.c`, `s.t.*` and `s.f(...)`.
`db_parse_expression` and `db_domain_parse` take the owner's key. DROP
SCHEMA is `db_drop_schema` (db.c), which drops the objects by generated
DROP statements in rounds; CREATE SCHEMA's elements run through
`db_create_schema_elements` in an implicit transaction. Not done: SQL
paths (PATH), GRANT, a schema per user, ALTER ... SET SCHEMA.

# Continuing from 0.93.0

Session state: `db->next_access_mode` (SET TRANSACTION outside a
transaction; BEGIN and the write check in `db_execute` read it, and an
autocommit statement of kind < ST_BEGIN, OPEN or MOVE clears it),
`db->session_user` and `db->session_role` (ST_SET_AUTHORIZATION, handled
in `db_control`; `cursor_flags` 1 means SET ROLE). `temporary_only` in
db.c decides which writes a READ ONLY transaction still allows: CREATE
TEMPORARY, DML on a temporary table, DROP of one. Triggers and foreign
keys never join temporary and permanent tables, which keeps that sound.

# Continuing from 0.92.0

Cursors live in `db->cursors` (db.c, "Cursors" section): DECLARE stores
the query and its column names; OPEN runs `CREATE LOCAL TEMPORARY TABLE
"dsadb cursor <name>" (...) AS query WITH DATA`; `prepare_fetch` (from
`prepare_dynamic`) builds `SELECT "1" AS name, ... WHERE ROW_ID() BETWEEN ?
AND ?`; `db_execute` calls `bind_cursor` first for FETCH and WHERE CURRENT
OF statements. `fetch_range` is the standard's position arithmetic.
Hidden parameters are excluded from `db_parameter_count` and refused by
`bind_value`. Cursors are not available on a paged reader (OPEN creates a
table). Not done: sensitive cursors, FETCH ... INTO host variables, PSM.

# Continuing from 0.91.0

Time zones: `db_has_zone`, `db_zoneless`, `db_zone_local` (instant to the
local datetime of its zone), `db_zone_from_local` (local datetime read in
a zone), `db_zone_shift` (same instant, other zone) and `db_clock_value`
in temporal.c. Every path that turns one temporal type into another
(CAST in scalar.c, `db_copy_cell`) converts through `db->session_zone`
when the zone-ness differs. Code that tests `type == DB_TIME` or
`DB_TIMESTAMP` for layout (snapshot cells, precision, key bytes, interval
arithmetic) now tests `db_zoneless(type)`. Mixed comparisons are refused
in the type checker (`db_comparable_types`), so runtime comparisons
never see one zoned and one local operand. CURRENT_TIMESTAMP is still
zoneless; making it zoned needs implicit conversion in comparisons and
joins first.

# Continuing from 0.90.0

Binary strings: `DB_BINARY` shares TEXT's representation (u.basic.text,
u.basic.integer 0). Code that owns, copies, spills, stores or hashes a
string tests `db_is_string(type)`; code with character semantics still
tests DB_TEXT, so binary values are refused there by the type checker
("incompatible scalar expression types"). Column limits reuse
`char_limit` (octets) and `fixed_char` (BINARY(n)). Function typing:
scalar.c checks binary operands first for ||, CONCAT, OVERLAY, HEX,
SUBSTRING, LEFT, RIGHT and the length/trim/position group; runtime
branches on `args[0].type == DB_BINARY` (octets, no UTF-8 checks).
db_string_function takes the result type from `ins->result_type`.

Dynamic SQL: `prepare_dynamic` (db.c) runs before parsing and handles
EXECUTE by preparing the named or immediate text in place; USING values
come from preparing `VALUES (<span>)`. `dynamic_bound` hides the bound
parameters from the API. PREPARE and DEALLOCATE are control statements
(`db_prepared_statement`); names live in `db->prepared`.

Not yet done: schemas, cursors (DECLARE/OPEN/FETCH, WHERE CURRENT OF),
PSM, arrays, time zones, collations, privileges, octet LIKE for BLOBs.

# Continuing from 0.89.0

Temporary tables: `db_table_t.temporary` (1 GLOBAL, 2 LOCAL, 3 TEMP) and
`on_commit_delete`. Persistence skips them through `persistent_tables`
(snapshot encode, live compact), `db_persistent_change` (a commit with no
persistent change writes no live record) and `db_live_sequence`.
`db_clear_table` (transaction.c) empties a DELETE ROWS table after COMMIT
(collected from the journal) and after an autocommit write
(`write_changes`). `db->defining` is set while a view, trigger or
assertion is parsed or validated; `bind_table` then refuses temporary
tables. `db_prepare` saves and restores it around nested prepares.

Column changes (catalog.c): `db_alter_columns` action 5 is `change_type`
(new rows whose cell is converted, the old version kept in the change for
undo; `db_finish_columns` frees the retired version's cells of the column
either way) and action 6 `drop_expression` (the `db_generated_t` and its
position kept in the change). `cascade_column` (db.c) journals the drops
CASCADE needs before `write_changes`; `drop_dependents` handles views and
triggers for DROP COLUMN as for DROP TABLE (`dependent` treats
ST_DROP_COLUMN entries like ST_DROP). NOT ENFORCED checks keep the marker
`DB_NOT_ENFORCED` in their text; `base_checks` skips them.

Paged reader: `db_disk_probe` (snapshot.c) keeps a probe statement with a
pinned block per join; `probe_membership` stores sorted probe values for
IN lists, `block_wanted` and `block_window` use them; `left_copy` holds a
resident copy of a paged table for automatic indexes (`auto_input`).

Not yet done: schemas, binary strings, SQL-level PREPARE/EXECUTE and
cursors, PSM, arrays, time zones, collations, privileges; DROP DOMAIN and
DROP SEQUENCE CASCADE; SET DATA TYPE on key columns; NOT ENFORCED foreign
keys.

# Continuing from 0.88.0

The complete benchmark is `bench/complete.py`: engines are classes with
`execute`, `executemany`, `set_timeout`; cases are `Case(section, name,
sql, params)` in `READ_CASES` (SQL per engine family is a dict when
spellings differ); `time_case` keeps the warm-up's and the first timed
runs' results for verification against the first engine that answered.
`complete.sh` wraps it with `servers.sh` (mode `complete`); the flake app
`benchmark-complete` supplies servers, drivers and the native harness.

Ordered key view (`keyorder.c`): `db_note_key` (numeric.c) now takes the
handle and calls `db_key_order_note` when a view exists. Every path that
puts a key into the primary-key map goes through `db_note_key`, except
TRUNCATE's rollback, which drops the view (`db_finish_truncate`).
`change_key` (mutation.c) skips the note when the row's key did not
change. Readers call `db_key_order_ready`, then map positions to slots
through the hash map, skipping missing keys. `probe_key_range` (db.c)
uses `slice_key_range` for long or one-sided ranges (plan_key_range's
`one_sided` pass runs after secondary indexes are planned);
`start_key_cursor` drives `key_cursor_next` (select.c) for
`key_order_plan` statements with a top-N, and `materialize` stops once
the heap is full. The view is a cache: an allocation failure drops it.

Expressions: `db_eval` tries `eval_integer` first (`int_state` caches
eligibility per program; `integer_range` runs postfix ranges,
`integer_node` the operand tree of lazy programs, using the `first` and
`plain` fields db_check_program now fills in `db_operand_links_t`).
Computed join keys: `plan_computed_key` (plan.c) compiles the
expression, registers a key with a placeholder slot, and
`place_computed_keys` renumbers placeholders past `input_width` once all
joins are bound; `compute_keys` (select.c) fills them when a join stage
starts a prefix.

Not yet done: an automatic index for correlated subqueries over paged
tables, block-cache use by paged join probes and IN lists, TEXT in the
INTEGER evaluator, schemas, temporary tables.

# Continuing from 0.87.0

SQLSTATE: `db_fail` (memory.c) calls `db_classify_error` (sqlstate.c),
which picks the first rule whose status matches and whose fragment the
message contains (case-insensitively), else the status's default class.
Messages are therefore part of the contract: a reworded message may change
its code; `tests/sqlstate.py` pins the important ones. `db_fail_state`
sets an explicit code.

Grouping: `db_hybrid_grouping` (select.c) decides; `hybrid_build` fills
`s->hybrid_map` (keys' text in `hybrid_text`, TEXT extrema owned through
`db_fold_value` while `hashing_groups` is set, which also rewinds the text
arena per row) and, once the estimated size passes `sort_memory`, opens
the group sort (`open_group_sort`) and appends rows (`group_record`);
`hybrid_next` walks the map and then `next_group`; `fetch_hybrid_groups`
streams, `hybrid_groups` materializes for ORDER BY, DISTINCT and windows;
`hybrid_close` (from `db_close_groups`) frees the map. DISTINCT:
`filter_distinct` and `db_close_distinct_filter`; `materialize` skips
`db_sort_finish` when the filter held every row (`unsorted`).

Not yet done: hash DISTINCT aggregates within the budget, subquery
flattening (COUNT over a DISTINCT derived table materializes it), paged
top-N, schemas, temporary tables.

# Continuing from 0.86.0

Syntax work, mostly in sql.c. `case_expr` starts every simple CASE as
`OP_SIMPLE_CASE` and switches to `OP_EXTENDED_CASE` (`extend_case`) at the
first predicate operand (`partial_predicate`) or comma list; WHEN
operands are parsed by `when_operand`, which hands an `OP_CASE_VALUE`
node to `expression_with` as the predicate's first operand. `emit`
(plan.c) stores in each `OP_CASE_VALUE` the distance back to its CASE's
operand (`s->case_operand`), `bind_group_output` recomputes it,
`free_case_value` (window.c) keeps such predicates out of phase one, and
`extended_case` (value.c) keeps operands on `s->case_values`.

Row values: `row_compare` handles `IS [NOT] NULL`, row subqueries
(`SOURCE_SCALAR` with `row_width`, compared by `db_row_test` in
`db_subquery`) and `= ANY`/`<> ALL` subqueries. Multiple assignment uses
`assignment_targets`, `assigned_value`, `assignment_end` and `row_field`
in UPDATE (`modify_rows`), MERGE (`merge_action`) and ON CONFLICT
(`conflict_update`); `row_field` rewinds the parser to the subquery and
marks copies `clone_of` the first. `hypothetical_aggregate` parses RANK
and kin with arguments; `bind_ordered` compiles the direct arguments
(`o->direct`); `finish_hypothetical` (ordered.c) scans the sorted run.
`recursive_view` builds and parses the WITH RECURSIVE text of a recursive
view. USING aliases resolve in `db_using_lookup` (join_columns.c) and
`expand_star`. `db_similar_substring` (similar.c) runs compiled patterns
(`similar_open`, `similar_run` with per-prefix results).

Not yet done: a hash GROUP BY and DISTINCT, schemas, temporary tables,
time-aware foreign keys, and FOR SYSTEM_TIME over tables with application
periods (the application period's name is lost in the history view).

# Continuing from 0.85.0

Latency work. `db_test` (value.c) recognizes, on a program's first use,
a conjunction of up to `DB_FAST_TERMS` comparisons whose operands are
columns, parameters, outer references or literals, and evaluates it on
INTEGER operands directly; any other operand type falls back to
`db_eval` for that row. `predicate()` (select.c), `db_mutate` and
`instead_collect` call it. The direct aggregate loop in `global_group`
mirrors `left_next`'s candidate selection, or reads `db_disk_next` for a
paged table. `radix_run` (spill.c) sorts runs whose keys (DISTINCT's
tie-breaking columns included) are at most eight INTEGERs with stable
`ds_radix_sort_keyed` passes; other runs use `db_sort_records`, a
pointer merge sort; both permute the records once. `ds_vec_sort` swapped
elements byte by byte.

Paged readers cache decoded blocks (`db_disk_block_t`, snapshot.c): each
table's `blocks` array points at a block or at `oversized_block`; the
database keeps an LRU list (`block_newest`, `block_oldest`) and
`block_bytes`. `block_wanted` decides per range; a scan pins the block it
reads (`scan->block`, `at`, `stop`) and returns rows borrowed from it.
`db_alloc` calls `db_release_blocks` before refusing an allocation, and
the paged join's materialization check does too. Range estimates
(`disk_range_t.estimate`) bound decoded sizes from encoded bytes.
Cursors that take ownership of decoded rows set `page_own`.

The Python module (bindings/python) is the only non-C89 code; it links
the static library. Not yet done: a hash GROUP BY and DISTINCT (grouping
still sorts), vectorized scans of cached blocks, and WAL commits that
avoid growing the log file (commit latency is two page writes and an
fsync in DSA's WAL store).

# Continuing from 0.84.0

DROP behaviors run in `execute_changes` (db.c) inside an implicit
transaction: `cascade_before` drops other tables' foreign keys
(`db_drop_foreign_key`, constraint.c) and assertions before the table,
so the log replays in order; after the drop and `carry_triggers`,
`drop_dependents` repeatedly looks for a catalog entry that `dependent`
finds broken: it mentions a dropped name (`db_text_mentions`) and no
longer prepares (views) or validates (triggers). MERGE's DEFAULT is a
flag per value (`db_merge_clause_t.defaults`) read by `merge_row`.

Not yet done: CASCADE for functions, domains and sequences, and
dependencies of functions on tables.

# Continuing from 0.83.0

System versioning lives mostly in versioning.c. A table is versioned when
it has generated columns whose texts are `ROW START` and `ROW END`
(`db_versioned`); `parse_checks` (plan.c) turns them into an OP_ROW_START
leaf (the transaction's time, `db->version_time`, read by
`db_version_time` from db_generate) and a literal of the column type's
highest value. `db_execute` forgets the transaction's time when no
transaction is open and it is not nested. `write_changes`, MERGE and
`db_upsert` call `db_version_history` after the constraint checks: it
turns the UPDATE and DELETE journal entries of versioned tables into rows
of `name$history`, published by `db_publish_rows`. CREATE, DROP and
RENAME carry the history (`create_history`, `follow_history` in db.c),
and `versioning_rules` guards the history and the table's columns.
`FOR SYSTEM_TIME` is `system_time_source` (sql.c): a derived table
`SELECT * FROM t UNION ALL SELECT * FROM "t$history"` whose bounds are
compiled in the outer statement (`system_time_bounds`, plan.c) and
applied when it is materialized (`keep_versions`, db.c).

Not yet done: implicit (hidden) row start and end columns, ALTER TABLE
ADD/DROP SYSTEM VERSIONING, column changes of versioned tables, history
indexes (FOR SYSTEM_TIME reads every version), and DEFAULT in MERGE
values.

# Continuing from 0.82.0

FOR PORTION OF is parsed by `portion_clause` (sql.c) into `portion_name`
and `portion_bounds`; `portion_period` and `portion_bound` (plan.c) check
the period, the SET targets and the bounds, and DELETE compiles the
table's CHECKs and generated columns for the leftovers. `db_mutate`
evaluates the bounds once (`portion_bounds` in mutation.c), skips rows
whose period does not overlap them and narrows updated rows in
`updated_row`. `write_changes` journals such statements and calls
`portion_leftovers` (db.c) after the change and before foreign keys and
WITHOUT OVERLAPS checks; the leftovers are published by `merge_inserts`
as one INSERT entry, which AFTER triggers and the WAL see like any other.
Correlation names set `target_alias`, used as the statement's alias and
by `view_rewrite`.

Not yet done: FOR PORTION OF in MERGE, temporal foreign keys, system
versioning.

# Continuing from 0.81.0

Periods live on the table (`period_name`, `period_start`, `period_end`,
set by `period_definition` in sql.c and copied by `journal_create`).
`parse_checks` (plan.c) adds `"start" < "end"` as `period_check`, which
`compile_checks` pushes with `view_option = 2` for its message. Period
predicates are OP_PERIOD_PREDICATE nodes over four operands, each pair a
period (two OP_COLUMN nodes with `period_part` 1 and 2, bound by
`find_period`), an OP_PERIOD constructor, or a point; `period_predicate`
in scalar.c evaluates them. A name that may be a point or a period
(`x CONTAINS y`) is resolved at bind time (PERIOD_MAYBE_POINT).
WITHOUT OVERLAPS keys are `db_unique_t` with `overlaps` and no map
entries (`unique_key` returns 0 for them); `db_overlaps_check` checks
given rows (or all, for ADD CONSTRAINT and replay) and `db_check_overlaps`
collects a statement's written rows from its journal entries.

Not yet done: FOR PORTION OF in UPDATE and DELETE, temporal foreign keys
(`PERIOD` in REFERENCES), SYSTEM_TIME periods and system versioning, and
an index for WITHOUT OVERLAPS checks (each check scans the table).

# Continuing from 0.80.0

A primary key that is not one INTEGER column is a `db_unique_t` with
`primary` set (`db_unique_primary`, `db_has_primary` in unique.c);
`t->primary` remains the integer key and `t->primary_name` its declared
name. CREATE TABLE resolves `PRIMARY KEY (columns)` at the end of the
column list (`create_table` in sql.c); ALTER TABLE ADD PRIMARY KEY is
`add_unique` (constraint.c), which records the columns it made NOT NULL in
the entry's `assigned` bits for undo. `conflict_target` (plan.c) resolves
ON CONFLICT columns to `conflict_unique` (0 for the integer key), and
`upsert_one` (mutation.c) looks keys up with `db_unique_find`.

Not yet done: DEFERRABLE keys, and converting a key to or from the INTEGER
fast path.

# Continuing from 0.79.0

Delta tables are parsed by `delta_source` (sql.c) into a derived source
whose query is the data change itself, compiled with `RETURNING *` and
`delta` set (DELTA_OLD, DELTA_NEW, DELTA_FINAL); OLD TABLE of UPDATE
returns the before rows (`db_return_row` in mutation.c), MERGE returns
rows while it stages its actions (`execute_merge`). Placement is enforced
by `query_depth == 0`: from_clause is reached at depth 0 only through
select_rows. The outer statement gets `has_delta`; `db_execute_at`
dispatches it to `execute_delta` (db.c), which runs the query in an
implicit transaction, keeps every row with `db_buffer_batch` in
`returned`, and serves them through `fetch_returned` (`buffered`).
FINAL TABLE keeps the returned rows' identifiers (`final_ids`) and
`db_check_final` compares them with the table after the change.

Not yet done: delta tables in WITH and set operations (and so the
PostgreSQL-style data-modifying CTEs), MERGE ... RETURNING as a statement,
and streaming the result instead of buffering it.

# Continuing from 0.78.0

`like_clause` (sql.c) copies a source's columns into the CREATE TABLE
statement when it is parsed (text defaults into the statement's arena;
domain-inherited defaults are dropped so the copy borrows its own). The
lookahead takes `LIKE name` as the clause unless the name is INTEGER, so
`like INTEGER` still declares a column named like. COMMIT and ROLLBACK
AND CHAIN restart the transaction in `chain` (transaction.c), bumping
`transaction_serial` so SET CONSTRAINTS modes reset.

Not yet done: INCLUDING IDENTITY and INDEXES, DROP ... CASCADE,
SET SESSION AUTHORIZATION and a configurable user name.

# Continuing from 0.77.0

Normalization is `db_normalize` at the end of src/string.c (OP_NORMALIZE
and OP_IS_NORMALIZED, the form in the instruction's value); the tables
come from scripts/unicode_norm.py, which must be rerun with the same
Python as scripts/unicode_tables.py so both stay at one Unicode version.
Not yet done: NORMALIZE's result-length argument, and normalization of
VARCHAR results (the result is TEXT).

# Continuing from 0.76.0

Assertions live in src/assertion.c. `create_assertion` (sql.c) stores the
text; `create_function` (db.c) evaluates it after creating the entry.
`execute_write` wraps `execute_changes` (the former body) to check
immediate assertions at trigger depth 0, and `end_implicit` and COMMIT
check deferred ones; `db_set_constraints` (reference.c) handles their
modes (`mode_serial`/`mode_deferred` on the entry, as for foreign keys).
Relevance is textual (`reads`: the assertion's words, then views and
functions it names, to depth 16).

Not yet done: assertions checked incrementally (each check reruns the
whole condition), dependency tracking more precise than names, and
refusing nondeterministic conditions.

# Continuing from 0.75.0

The MATCH predicate is parsed by `match_predicate` in sql.c, after a row
constructor or, at comparison precedence, after a value
(`match_predicate_follows` needs `(`, UNIQUE, SIMPLE, PARTIAL or FULL
next, so `match` can still be an alias). It builds an ANY subquery with
`row_width` set (1 for a value) and `match_type`/`match_unique` on the
derived source; `db_subquery` sends it to `row_match` in db.c, which uses
the hash index that row membership builds. Predicate subqueries name
their columns by position (`positional_names`).

# Continuing from 0.74.0

Domains: parsing is in sql.c (`domain_body`, `domain_check`,
`db_domain_parse`, `db_domain_text`, `create_domain`, `alter_domain`,
`domain_type` for column, CAST and parameter types, `inherit_default`);
ALTER DOMAIN parses the stored definition, changes it and compiles as
CREATE OR REPLACE of the domain (`domain_validate` asks execution to
check stored values). Execution reuses `create_function` in db.c (replace,
then `db_domain_refresh` and `db_domain_validate`). src/domain.c holds the
borrowed-default logic; `db_undo_to` refreshes when it undoes a change of
a domain entry, and loading refreshes after a snapshot or log segment.
`db_table_destroy` and the column change code must not free a borrowed
default (`domain_default`). plan.c compiles rules statements
(`db_domain_rules`, `domain_checks` in `base_checks`); `db_check_row`
checks domain columns first. Columns copy their domain name in
`db_make_table`; transition tables and MATCH_RECOGNIZE outputs clear it.

Not yet done: DROP DOMAIN CASCADE (the standard turns the domain's
constraints into table constraints), renaming a domain (columns hold its
name), domains over domains, NOT VALID, collations, domain-typed columns
from CREATE TABLE AS, and generated or identity columns of a domain.

# Continuing from 0.73.0

MATCH_RECOGNIZE lives in src/match.c (pattern parser, compiler, matcher,
output) and sql.c (clause parser and expression rewrite). `from_clause`
calls `match_follows` (a token lookahead, guarded by a case-insensitive
search for the keyword) and `match_source`, which parses the first FROM
item into a nested `SELECT *` statement (the derived source's query, so
parameters, clocks and finalization work as for derived tables) and then
`match_clause`. MEASURES are skipped and parsed last, because they name
variables PATTERN declares; PATTERN's parenthesized text goes to
`db_pattern_parse`. Expressions are parsed into `m->ctx`, a statement
whose table is the input's schema, with `p->pattern` enabling FIRST, LAST,
PREV, NEXT, CLASSIFIER, MATCH_NUMBER, RUNNING and FINAL; `pattern_rewrite`
turns column references, navigations and aggregates into OP_MR_*
operators holding a `db_pattern_ref_t` (mask, first or last, offset,
physical step, final, column). Navigations over expressions are guarded
by OP_MR_EXISTS inside a CASE. At execution, `db_match_materialize` reads
the input, sorts it (merge sort), finds matches per partition with the
backtracking VM (`find_match`, registers for empty-iteration checks,
choice points on an explicit stack) and writes output rows into the
derived table; `ctx->match_state` gives the operators the partition, the
mapping (`classes`) and the RUNNING limit. Aggregate arguments evaluate
with their own stack (`scratch`).

Not yet done: MATCH_RECOGNIZE in a later FROM item or after a join,
`PREV` with a non-literal offset, row pattern recognition in windows
(R020), DISTINCT or ordered aggregates in MEASURES, subqueries in DEFINE.

# Continuing from 0.72.0

INSTEAD OF triggers: `trigger_definition` sets `def->instead` (row only,
no transition tables or column list); `db_trigger_validate` requires a
view subject for them and a base table otherwise. `through_view` (sql.c)
asks `db_view_instead` (trigger.c, a catalog scan that parses the view's
triggers) whether the event is taken over; if so the statement keeps the
view name, sets `stmt->instead` to the event and, for UPDATE and DELETE,
reads the view through `left_derived` (so WHERE, SET and RETURNING bind
to the view's columns as for a SELECT); INSERT binds to the view's
catalog entry in db_compile. `execute_write` re-checks the decision
(DB_STATE when triggers changed) and runs `execute_instead` (db.c):
`instead_collect` computes every OLD/NEW pair first, then
`db_trigger_instead` fires the view's triggers per row, in an implicit
transaction with the trigger depth limit. DROP VIEW now goes through
`carry_triggers`.

Not yet done: INSTEAD OF triggers on MERGE or ON CONFLICT, statement-level
BEFORE/AFTER triggers on views, a view's own column defaults for INSERT.

# Continuing from 0.71.0

Updatable views: `through_view` (sql.c) runs when INSERT, UPDATE or DELETE
names a view. `view_shape` re-parses the stored text with `base_columns`
set, so every node it makes is base-marked (`db_expr_t.base`), checks the
simple shape, recurses into a view in FROM and substitutes the inner
view's expressions into column nodes in place (`rebase`, which also drops
qualifiers), and collects each level's condition and the ones the check
option covers (`conds`, `checks`, innermost first). The statement then
targets the base table with `view_columns` (name to base expression),
`view_where` (ANDed into the WHERE by modify_rows) and `view_checks`.
In plan.c, `view_statement` rewrites the statement's own column nodes
(not base-marked) into the view's expressions before anything binds,
`view_targets` maps SET and INSERT targets to base columns, RETURNING *
expands the view's columns, and `compile_checks` adds one
`db_check_program_t` per check with `view_option`, which db_check_row
treats as TRUE-only. The check option is stored as a suffix ` WITH
CASCADED|LOCAL CHECK OPTION` of the view text; `view_source` skips it.

Not yet done: INSTEAD OF triggers, ON CONFLICT and MERGE through views,
subqueries in an updatable view's WHERE, views over joins (key-preserved
tables), `information_schema.columns.is_updatable`.

# Continuing from 0.70.0

OVERLAPS parses in `row_compare` (sql.c) into OP_OVERLAPS with four
operands; `overlaps` (scalar.c) adds interval ends, orders each period and
applies the standard's formula with three-valued helpers. `UNIQUE (query)`
is a SOURCE_UNIQUE subquery: `prepare_subquery` (db.c) sorts the
materialized rows without NULLs (`unique_rows`) and keeps the answer in
`d->exists`.

# Continuing from 0.69.0

Triggers live in src/trigger.c. A trigger is a view-like catalog entry
(`db_is_trigger`: text `TRIGGER ...`, column 0 named after the subject
table). `trigger_definition` (sql.c) parses the text into a
`db_trigger_def_t` of offsets; `db_trigger_rewrite` turns each
`alias.column` of a row variable into `CAST(? AS type)` with a parameter
map. `execute_write` (db.c) is a wrapper: when `db->has_triggers` and the
statement's table has triggers or foreign keys (`db_trigger_relevant`),
it opens an implicit transaction, fires BEFORE STATEMENT triggers, runs
`write_changes` (the former execute_write) with `stmt->triggers` set so
`db_trigger_before_row` runs from insert_rows, updated_row, db_mutate,
upsert_one and merge_row, then `db_trigger_after` walks the journal
entries since the statement's mark. Journal entries carry `assigned`, the
SET columns of an UPDATE, for UPDATE OF. Transition tables are private
tables found through `db->transitions` by `bind_table` and
`read_relation`. `carry_triggers` drops or renames triggers with their
table. Beware: firing appends to the journal, so re-fetch entries.

Not yet done: INSTEAD OF triggers on views, BEFORE triggers on referential
actions, SQL/PSM control flow in actions. (Creation order came in
0.99.3: a `/*n*/` comment after TRIGGER in the stored text.)

# Continuing from 0.68.0

SQL-invoked functions are catalog entries like views: `view_text` holds
`FUNCTION ` and the definition from the parameter list on, and the one
column `result` the return type (`db_is_function`). `function_signature`
(sql.c) parses the stored or new text; `function_body` compiles
`SELECT CAST((body) AS type)` as a nested statement of the caller, with
`pending_function` giving `nested_query` the parameters: the body
statement's `parameters` are the function's, `function_names`,
`function_types` and `function_name` let plan.c's `function_parameter`
turn unbound names into OP_PARAM, and value.c types those by declaration.
Inner queries reach parameters as outer references. `function_call`
builds an OP_CALL whose `value.u.call` (db_call_t) holds the body; each
call site re-reads the definition. `db_call_function` (db.c) assigns the
arguments with `db_copy_cell`, evaluates the body's projection with
`db_eval` (no execution of the body statement), copies text to the
caller and clears the body's text; `db_clear_sources` clears a body's
subqueries with the caller's. `depend` records compiled views and
functions in `stmt->definitions` (plan_refs), and `check_execution` fails
when one is detached. `builtin_function` probes `name()` with a throwaway
parser (`probing`) to refuse built-in names.

Not yet done: SQL/PSM bodies (BEGIN ... END, variables), procedures and
CALL, overloading by parameter types, table functions, dependency checks
on DROP (late binding, as for views), `information_schema` view and
routine usage.

# Continuing from 0.67.0

Intervals live in src/interval.c. Values use u.num: months at scale 0
(DB_INTERVAL_YM) or seconds at scale 6 (DB_INTERVAL_DT), so comparison,
hashing, spill files and AVG reuse the decimal code. Qualifiers exist only
in types: a column's or CAST's `precision` byte holds start*16+end and its
`scale` the seconds precision; `db_interval_assign` truncates or rounds to
them. `db_interval_arithmetic_type` gives result types (value.c calls it
before the temporal rules), `db_interval_arithmetic` evaluates, and
`db_add_months` (temporal.c) clamps days. Result vectors format intervals
as text and `db_vector_cell` parses them back.

Not yet done: interval leading-precision checks, interval_type in
information_schema, ABS of intervals.

# Continuing from 0.66.0

`unicode_case` (string.c) handles UPPER/LOWER/INITCAP for non-ASCII UTF-8.
The function forms of LTRIM/RTRIM/BTRIM set `value.u.basic.integer` to 1
(a set of characters), unlike TRIM(... FROM ...); plan.c compares that
flag when matching expressions.

# Continuing from 0.65.0

TABLESAMPLE is parsed in `from_clause` (`sample_clause`) into OP_SAMPLE
over `ROW_ID(alias)`, ANDed into WHERE (or the ON of a LEFT JOIN);
`sample` in scalar.c decides per row, and `db_execute_at` draws
`stmt->sample_seed` from `db->random` when no REPEATABLE is given. FETCH
PERCENT keeps `stmt->percent`; `db_execute_at` resets `limit` and
`percent_limit` (select.c) sets it after materialization from the sort's
row count. CORRESPONDING gives a set node `left_map`/`right_map`; `operand`
(set.c) permutes child rows and `set_column_name` names the outputs.

# Continuing from 0.64.0

SEARCH and CYCLE: `derived_source` (sql.c) looks past the recursive body for
the clauses, then `search_projections` appends the parent's sequence, mark
and path to every arm (`CAST(NULL AS ...)` in arms without the recursive
reference, `alias.column` in the others; `recursion.alias` is set by
`from_clause`). `bind_search_cycle` records their positions in
`db_derived_t.search`. `materialize_recursive` (db.c) rewrites them per row
(`search_row`, `key_bytes`, `hex_key`) and keeps marked rows out of the
working table.

# Continuing from 0.63.0

Regular expressions live in src/regex.c: a parser into `rx_node_t`
trees, code generation (`gen`) into `rx_inst_t` programs, a Pike VM
(`pike`, `add_thread`) and a backtracking executor (`backtrack`) used only
when the pattern has back-references; MARK/CHECK registers stop empty loop
iterations there. Character classes are sorted code point ranges with an
ASCII bitmap; case-insensitive sets are closed over the simple case
mappings before any complement. The SQL functions are OP_LIKE_REGEX to
OP_TRANSLATE_REGEX with fixed operand layouts filled by the parser
(`regex_call`, `regexp_alias` in sql.c); `value.u.basic.integer` carries
USING OCTETS (bit 0) and "occurrence 0 means all" (bit 1). `db->regex_cache`
keeps up to 16 compiled patterns with their thread buffers. Unicode tables
are generated: `python3 scripts/unicode_tables.py > src/unicode_data.c`.

Not yet done: Unicode block escapes, a DFA for long subjects, Unicode case
mapping for UPPER/LOWER (still ASCII; the tables are now there).

# Continuing from 0.62.0

Deferrable foreign keys carry `deferrable`, `initially_deferred` and the
per-transaction `mode_serial`/`mode_deferred` set by SET CONSTRAINTS
(`db->transaction_serial` counts BEGINs). `db_foreign_key_deferred` decides;
`final_checks` takes a `check_scope_t` (immediate ones at a statement's end,
deferred ones, or one of them). COMMIT (`db_control`) calls
`db_check_deferred` over the journal from 0 and rolls back on failure.

# Continuing from 0.61.0

Row-valued IN subqueries set `d->row_width` (parser field
`pending_row_width` passes it to `subquery`); the subquery node's operands
are the row's columns, then outer references. `prepare_subquery` builds a
transient `db_index_t` over the materialized rows (freed by
`clear_source`) and counts rows with a NULL in `d->nulls`;
`row_membership` (db.c) evaluates. `renamed_relation` (sql.c) parses
`SELECT * FROM "name"` with a sub-parser for FROM column alias lists.
`db->read_only` marks a READ ONLY transaction; ST_SET_TRANSACTION is a
control statement.

# Continuing from 0.60.0

Secondary indexes are `db_index_t` in `table->indexes` (src/index.c): a
Swiss map from the key's `db_tuple_hash` to the newest slot, and `next`/
`prev` arrays indexed by slot. The UNIQUE map functions (`db_unique_reserve`,
`_publish`, `_insert`, `_remove`, `_repoint`, `_swap_empty`, `_restore`) call
the index ones, so callers guard on `uniques || indexes`. `db_unique_remove`
and `_repoint` take slot positions now. CREATE/DROP INDEX are
ST_CREATE_INDEX/ST_DROP_INDEX statements whose journal entries are
ST_ADD_CONSTRAINT/ST_DROP_CONSTRAINT with `constraint` DB_CONSTRAINT_INDEX
(or UNIQUE with `u->index` set). `plan_index` (plan.c) picks
`s->unique_probe` or `s->index_probe` and `s->index_keys`; `probe_index`
(db.c) fills `s->index_slots` and sets `range_active` with `probe_exact`
off. `child_candidates` (reference.c) uses them for foreign keys. Log
records for plain indexes on tables created in the same transaction are
skipped (`folded` in snapshot.c).

Not yet done: ordered (B-tree) indexes for ranges and ORDER BY, index
nested-loop joins, IN lists through secondary indexes.

# Continuing from 0.59.0

ALTER TABLE ... ADD/DROP CONSTRAINT are ST_ADD_CONSTRAINT and
ST_DROP_CONSTRAINT (src/constraint.c). `compile_constraint` (plan.c) binds
the table, validates a CHECK with `check_program`, resolves columns and
names the constraint against the table's names (`alter_name_taken`).
Execution validates the existing rows: CHECK through the table's prepared
UPDATE (`db_rules_statement`), UNIQUE through `db_unique_fill`, FOREIGN KEY
through `db_validate_foreign_key`. The journal entry's `constraint` field
says which kind; `items` holds the added or removed object, `first` the
removed one's place. Undo pops an added constraint or re-inserts a removed
one; `db_finish_constraint` frees removed ones at COMMIT. Log records are
tags 13 and 14; `parent_name_at` and `parent_columns_at` (snapshot.c) give
the parent's name and column positions as of the record's statement.

# Continuing from 0.58.0

Foreign keys live in src/reference.c. The child table owns a vector of
`db_foreign_key_t *` (`table->foreign_keys`): child and parent column
positions, the parent table pointer (bound by name only while loading:
`parent_name` until `db_resolve_references`), actions and MATCH FULL.
`db->foreign_keys` counts them so tables without any skip all work.
CREATE TABLE resolves child columns and names at plan time
(`create_foreign_keys`, plan.c) and binds parents in `journal_create`
(`db_attach_foreign_keys`).

Enforcement is `db_enforce_references(db, mark)`, called by
`execute_write` (which journals INSERT/UPDATE/DELETE even in autocommit
when `db_references_involved`), `db_upsert` and `execute_merge` before
the transaction finishes. Phase one runs actions and RESTRICT over the
journal entries from `mark`, a generation at a time; actions push their
own UPDATE/DELETE entries (`act_on_child`), applied with
`db_apply_edits`, and rows they change pass through a cached prepared
`UPDATE t SET c = DEFAULT` statement for CHECK and generated programs.
Phase two (`final_checks`) checks INSERT/UPDATE child rows and NO ACTION
parent keys. DROP TABLE/TRUNCATE refusals are in catalog.c; DROP COLUMN
calls `db_foreign_key_shift` (and its undo shifts back).

Not yet done: DEFERRABLE constraints, an index on referencing columns
(child lookups scan), DROP TABLE ... CASCADE.

# Continuing from 0.57.0

Generated columns are a table vector of `db_generated_t` (column, source
text). `parse_checks`/`compile_checks` (src/plan.c) parse and compile them
after the CHECK sources, into `stmt->generated`; `db_generate`
(src/mutation.c) evaluates them into an owned row and is called by
`insert_rows`, `updated_row`, `upsert_one` and `merge_row` before the CHECK
pass. `check_identity_writes` refuses non-DEFAULT writes. CREATE TABLE
validates the expressions against a shape table whose `generated` vector
marks the generated columns.

# Continuing from 0.56.0

Sequences live in src/sequence.c. A standalone sequence is a catalog
`db_table_t` with no columns whose `sequence` points at a `db_sequence_t`;
an identity column's generator hangs off its table (`identity`,
`identity_column`, `identity_always`). Values are BIGINT `db_value_t`s and
all arithmetic goes through `db_apply`. NEXTVAL is OP_NEXTVAL (a
zero-operand scalar whose instruction value names the relation; DEFAULT
for an identity column binds to the same op). `reserve` writes a WAL
segment of its own (tag 12) when a value passes the logged reservation,
unless the transaction has a pending schema change to the owner
(`pending_schema` in live.c), in which case the commit record carries the
state. Images always record the reservation, never less; `db_close` logs
exact states. ALTER SEQUENCE and identity alterations are ST_ALTER_SEQUENCE
journal entries with the prior state in `change->saved` and the prior
ALWAYS flag in `restart_identity`.

Not yet done: generated columns (`GENERATED ALWAYS AS (expr)`), ADD COLUMN
... AS IDENTITY, DROP IDENTITY, sequence OWNED BY.

# Continuing from 0.55.0

Ordered aggregates (src/ordered.c) keep a `db_ordered_t` on the aggregate:
key programs, the extra input (LISTAGG separator or percentile fraction)
and a lazily opened sort run of (keys..., ordinal, value, extra). The
parser stores the aggregate's sort keys in `expr->value.u.order` and
chains value and extra as operands. With any ordered aggregate
(`has_ordered`) grouping never uses the hash path: rows go through
`open_groups`, whose records carry each ordered aggregate's keys and extra
at `extra_offset`, or through `global_group`; `db_ordered_finish` runs
where `db_distinct_finish` does. Output paths hold result text as for
transient rows.

A LATERAL join keeps `lateral_refs` (the column operands built by
`outer_operands`), compiled by `bind_lateral` against the prefix only.
`joined_next` calls `db_lateral_source` when the join level is entered
for a new prefix (`lateral_stale`); it reuses `correlate` and
`materialize_source`. LATERAL statements count as having transient rows.
`retype_correlated` (db.c) retypes a correlated query's programs when its
outer reference types change and fills in result columns that were
UNKNOWN.

# Continuing from 0.54.0

Numeric literals with separators or radix prefixes are rewritten by the
lexer into `parser_t.literal` (`literal_text` returns the text to parse).
Continued and U& strings are decoded by `token_text` and
`string_literal`; read string tokens through them, never by slicing
`p->sql`. The binary set functions parse their two arguments into an
`OP_PAIR` node whose value type is the internal `DB_PAIR` (two doubles in
`u.pair`); the aggregate machinery, windows and the spill format carry it
like any other value, and `db_covariance_add` folds it into the extended
`db_average_t`. CREATE OR REPLACE VIEW journals an ST_DROP before the
ST_CREATE in `create_from_query`; `parser_t.replacing` rejects
self-references during view expansion.

# Continuing from 0.53.0

MERGE (ST_MERGE) parses into the statement plus a child SELECT in
`insert_source`: the USING source, a LEFT JOIN of the target with the ON
condition, projection 0 = `ROW_ID(target alias)` and then, in text order,
each WHEN condition and SET/VALUES expression (`db_merge_clause_t` records
the projection ranges). `compile_merge` (src/plan.c) resolves target
columns and compiles the target's CHECK programs; `execute_merge`
(src/db.c) streams the query, picks the first TRUE clause per row and
stages edits, then applies deletes, updates (both through
`db_apply_edits`) and inserts (`merge_inserts`, the insert path without
upserts) as up to three journal entries, undoing to the starting mark on
any error. WHEN NOT MATCHED BY SOURCE and MERGE ... RETURNING are not
implemented.

# Continuing from 0.52.0

UNIQUE lives in src/unique.c. A table owns `uniques`, a vector of
separately allocated `db_unique_t` (the Swiss map's hash function keeps a
pointer to `count`, so addresses must not move). Map keys are copies of the
row's cells and borrow TEXT from the row, so every path removes a row's keys
while the row is still alive: `db_apply_edits` removes all old versions
before inserting new ones (statement-level semantics) and restores them on
a conflict; `insert_rows` runs `db_unique_check` on the staged rows,
reserves capacity and publishes after the rows vector is final;
`append_stored_row` covers snapshot loading and WAL replay. TRUNCATE swaps
in empty maps and keeps the old ones in `db_table_contents_t`. DROP COLUMN
shifts constrained positions (`db_unique_shift`) and its undo shifts them
back. Upsert conflict targets are still limited to the primary key.

Next: ON CONFLICT targets on UNIQUE columns, CREATE INDEX for lookups.

# Continuing from 0.51.0

`db_alter_columns` (src/catalog.c) runs ADD, DROP and ALTER COLUMN for
statements and WAL replay alike. ADD and DROP build complete new column
and row vectors (`rebuild`) and swap them in; `db_column_change_t` keeps
the other version. Cells are copied shallowly, so ownership follows the
version in the table: commit frees the retired row containers plus the
dropped cells, undo frees the rebuilt containers plus the added cells. The
`layout_epoch` counter gives tables a new `version` on every apply and
undo; `check_execution` compares the versions recorded at compile time. A
column change is refused when another journal entry of the transaction
touches the table, because WAL records encode rows with the table's
current layout at commit. Snapshots need no change: they write the current
layout.

# Continuing from 0.50.0

A view is a `db_table_t` with `view_text` and no rows. CREATE VIEW reuses
the CREATE TABLE AS path with `no_data`: the query compiles into
`insert_source` to fix names and types, and `create_from_query` copies the
text onto the new table. `read_relation` (src/sql.c) checks the catalog
after the WITH scope; `view_source` parses the stored text with a fresh
parser into a derived source of the reading statement, then compares the
derived columns with the stored ones. `bind_table` refuses views, which
covers INSERT, UPDATE, DELETE and TRUNCATE; `execute_write` checks DROP
and ALTER. Snapshot and WAL images write a view as a table record whose
width byte is zero (`write_view`/`read_view`).

Next: push predicates into views and derived tables, and CREATE OR REPLACE.

# Continuing from 0.49.0

Grouping sets never reach the executor as such. `read_query` calls
`has_grouping_sets`, a lookahead over the block, and `grouping_query`
parses the block once per set as children of a UNION ALL compound
(`p->grouping` holds the arm number; arm zero records the set count). In
an arm, `grouping_spec` registers each distinct grouping expression as a key
(`same_tree` compares syntax trees) and marks the keys outside the arm's
set `nulled`: they keep their program, so `bind_group_output` still
matches select-list expressions, but `group_value` stores NULL for them.
When every key is nulled, `null_keys` routes the arm through
`global_group`. `grouping_masks` turns each GROUPING call into a constant
after grouping is bound. Clone arms (`clone_of`) report no parameters;
`bind_value` copies each value into them. Functional dependencies on a
nulled key are refused.

Next: hash all sets in one pass instead of one scan per arm.

# Continuing from 0.48.0

`db_note_key` (src/numeric.c) raises `key_high` at the four places a key
enters a table's primary index: INSERT publication, edit application and
undo, upsert insertion and row decoding. `bind_targets` sets `auto_key` when
an INSERT omits the primary key; `insert_rows` then calls `db_next_key` for
each staged row before CHECK and duplicate detection. Keys are compared as
eight-byte two's complement values and converted to BIGINT text by repeated
division, so 32-bit `long` platforms work. Generated keys never go below 1.

The C API suite passed 1,370,609 checks.

# Continuing from 0.47.0

Correlation is resolved without the outer statement being compiled first.
`subquery()` in src/sql.c sets `correlated_scope` on the child it creates;
when that child's `bind_column` fails, `outer_reference` (src/plan.c)
records the name in `outer_refs` and turns the node into an `OP_OUTER`
leaf. After the child compiles, `outer_operands` appends one fresh
`OP_COLUMN` node per reference to the `OP_SUBQUERY` node, after the compared
operand of IN/ANY/ALL; `d->correlated` counts them. The enclosing statement
binds these like any column, so a reference it cannot bind either is passed
one level further out. `db_scalar_type` hands the operand types to the
child (`db_correlate_types`), which retypes before it next runs.
`db_subquery` compares the new values with the owned copies in
`outer_refs`, clears the materialized rows when they differ and lets
`prepare_subquery` run the child again.

`plan_auto_index` picks a left-table equality with an outer value (or an
expression of outer values, parameters and literals, compiled into
`auto_program`). `probe_auto_index` builds `auto_slots` on first use and
hands the scan a slice through `probe_slots`/`range_active`; the residual
WHERE still runs. `db_clear_sources` drops the index when the enclosing
statement releases its sources. Computed primary-key lookups use
`lookup_program` and are kept off the point-projection fast path.

Next: LATERAL derived tables, correlation inside set-operation arms, a
memo cache for repeated outer values, then UNIQUE constraints and
persistent secondary indexes on the DSA B+ tree.

The C API suite passed 1,368,721 checks under ASan, UBSan and
LeakSanitizer; tests/correlated.py compared 104 queries with SQLite.


RETURNING lives on the write statement itself: `stmt->returning`, the
ordinary `projections` vector and `returned`, a vector of owned rows. The
projections compile after the VALUES and SET programs because the writers
index `stmt->programs` from zero (`insert_rows`, `updated_row`).
`binding_row` lets these programs, and CHECK programs, read the written row
in an INSERT. `db_return_row` evaluates one row and copies TEXT; callers
set `left_id` first so `ROW_ID()` reports the row's identifier. INSERT
collects after staging and before reserving, UPDATE and DELETE after the
scan and before `db_apply_edits`, and upserts after each row (its journal
entry is then undone on failure). `batch_create` runs before the write so a
committed change never reports an allocation failure. The cursor holds no
read guard, so writes may proceed while returned rows are fetched.

A table owns `checks` (name and source text). CREATE TABLE validates and
names them in `create_checks` (src/plan.c) against a temporary table shape,
then discards the programs. INSERT and UPDATE statements reparse the
sources with `db_parse_expression` before the evaluation stack is sized and
compile them into `stmt->checks`. In snapshots, flag 128 on the first
column announces a CHECK section after the defaults. The engine has no
correlated subqueries yet; that is the most visible SQL gap after this
release, followed by UNIQUE constraints and secondary indexes.

The C API suite passed 1,351,270 checks under ASan, UBSan and
LeakSanitizer. tests/returning.py compared 1,500 random statements with
SQLite.

# Continuing from 0.45.0

DB_DOUBLE is public type 9; the internal DB_UNKNOWN marker moved to 31 so
type codes stay dense. A DOUBLE value lives in `u.real` and is always finite
(`db_double_value` rejects NaN and infinities and folds negative zero).
`db_is_numeric` includes DOUBLE while `db_is_wide` still means the base-100
BIGINT/DECIMAL representation, so code that unpacks digits must keep
checking `db_is_wide`. Unification ranks DOUBLE above DECIMAL and `db_widen`
never narrows a DOUBLE. `db_numeric_assign` handles every numeric
conversion, including DOUBLE to exact targets through a decimal rendering
with two guard digits. Hashing a DOUBLE uses the digits of an equal exact
value where one exists, so mixed DOUBLE/DECIMAL hash joins agree with
comparisons. db_average_t carries a DOUBLE sum and Welford state; every kind
from AGG_VAR_POP up uses that state (DB_AVERAGE_STATE).

The C API suite passed 1,333,529 checks under ASan, UBSan and LeakSanitizer.
tests/doubles.py compared 21 query groups with SQLite. No comma-decimal
locale is installed here, so the locale test was skipped at runtime.

# Continuing from 0.44.0

A recursive definition's working table is created while its body is parsed:
the parser builds the table from the first union arm, then puts the
definition in scope for the later arms (`recursion_t` in src/sql.c). If no
later arm refers to it, the table is discarded and the body is typed as an
ordinary compound. `materialize_recursive` in src/db.c runs the arms
directly instead of the compound statement: the table's rows vector borrows
the previous round's new rows, `result` owns every accepted row and replaces
the vector at the end. Setting `ready` first makes every consumer, including
subqueries in the arms, read the working table. Rows are widened to the
first arm's types as they are copied. The compiler can rewrite a top-level
UNION as UNION ALL plus DISTINCT, so the recursion check reads `distinct`.

The C API suite passed 1,332,231 checks, including 417 allocation failures
inside recursive queries, under ASan, UBSan and LeakSanitizer (most checks
count frees while a runaway recursion reaches the budget). tests/recursive.py
compared 144 queries with SQLite. Nix could not reach its binary cache.

Next steps: lazy evaluation so an outer LIMIT can stop a recursion,
SEARCH/CYCLE clauses, and spilling the working table under a small budget.

# Continuing from 0.43.0

`src/window.c` owns window binding and execution. A window query evaluates
its ordinary outputs, hidden sort keys and every window operand per input
row (phase one) and buffers that tuple with owned TEXT. Phase two sorts row
positions once per distinct PARTITION BY/ORDER BY list, fills one result
slot per distinct call, then evaluates window-dependent outputs in place,
QUALIFY and the usual DISTINCT/ORDER BY/LIMIT sink. Leaf ops OP_WINDOW,
OP_SLOT and OP_OUTPUT read the buffered tuple. Window slots are numbered
relative to the window section and relocated after hidden ORDER BY keys
are known. `s->windowed` disables every optimization that stops a source
early or borrows its order: row-ID order streaming, grouped streaming,
OFFSET skipping and the EXISTS shortcut.

The C API suite passed 220,976 checks, including 441 allocation failures
inside window queries, under ASan, UBSan and LeakSanitizer. tests/windows.py
compared 839 window queries with SQLite in each sort mode, plus QUALIFY and
IGNORE NULLS against equivalent SQLite queries. Nix was unavailable.

Next steps for windows: spill the window buffer through the existing run
files when it exceeds the budget, removable SUM/AVG state for sliding
frames, interval-typed RANGE offsets once INTERVAL exists, and DOUBLE
results for PERCENT_RANK and CUME_DIST once an approximate type exists.

# Continuing from 0.42.0

Compound queries have one statement per input. The parent handles final
ordering and pagination. src/set.c owns the execution tree and copies text
only when hash keys must outlive an input batch. A final UNION can share
one external DISTINCT sort across consecutive unions. INTERSECT and EXCEPT
still keep their right-side counts in memory.

The C API suite passed 179,162 checks, including allocation injection.
Paged SQL passed for snapshots and live readers. A UNION ALL limited to
three rows decoded three rows and skipped an erroring second input.
Nix was unavailable.

# Continuing from 0.41.0

The new lookup uses the existing DSA primary-key map for resident tables.
Paged probes collect candidate blocks and still apply the predicate. A
prepared query chooses again after rebinding. Keep negative membership,
right-preserving joins and disjunctions out of this optimization. Allocation
injection now continues past optional allocations that fall back to scans.

The local C89 build with the pinned DSA passed `make test test-differential`,
including 171,778 C API checks and 3,376 SQLite comparisons. ASan and UBSan
also passed the C suite with leak detection disabled because LeakSanitizer
cannot run in this environment. The benchmark ran directly through Python.
Nix and external server benchmarks were not run.

For a 100,000-row ordered snapshot with keys 1 through 100,000, the query
below returned the same five keys before and after the planner change.

```sql
SELECT k FROM t
WHERE k IN (SELECT value FROM generate_series(20000,100000,20000))
ORDER BY k;
```

Across 11 alternating runs after warmup, median fetch time went from
27,344 to 350 microseconds. Pager reads went from 439 to 9 and decoded
rows from 100,000 to 1,184. This is a local selective-read measurement.
It excludes database open, preparation and execution setup. Use the Nix
benchmark with the previous executable as --baseline to repeat locally.

# Continuing from 0.40.0

The C API suite passed 171,575 checks. Paged tests confirmed one decoded
row for a simple EXISTS and three decoded rows across 1,000 IN probes.
The subquery cache uses the nested source lifetime. Keep computed expression
subqueries lazy for CASE and COALESCE. CREATE AS now builds its destination
privately so late catalog reads see the original schema. Nix was unavailable.

# Continuing from 0.39.0

A statement owns its nested queries through the sources list. FROM and
JOIN references borrow private tables. Only the declaring statement
clears shared results. Parameter positions count preceding local bindings
with nested ranges spliced into SQL order. A derived output needs a stable
type at prepare time. Use CAST for ambiguous parameter outputs.

The C API suite passed 169,737 checks normally and under ASan/UBSan.
LeakSanitizer could not run here. Fault injection covers nested query
preparation, execution, retry and cleanup. The paged SQL suite passed,
including a shared CTE that decodes five rows across two references.
Nix was unavailable. Nested results currently materialize in memory.
EXPLAIN ANALYZE fetch timing excludes execution setup, including materialization.

# Continuing from 0.38.0

CREATE TABLE AS shares the query parser and row staging path with INSERT.
Schema-only copies check source types without opening a cursor. Inferred
decimal columns use a second pass over staged cells to normalize scale.
Large copies must fit the connection memory budget.

The C API suite passed 165,162 checks, including allocation failure injection,
prepared retries and savepoints. The paged SQL suite passed, including
WAL replay, schema edits and checkpoint reopen. Nix was unavailable.

# Continuing from 0.37.0

The C API suite passed 162,326 checks. The paged SQL suite passed for both
live readers and snapshots at 128 KiB. Group dependencies use the existing
group tuple. The planner can derive candidate keys from HAVING when each
group corresponds to one left row. Full Nix and archive checks were skipped.

# Continuing from 0.36.0

A 10,000-row paged snapshot grouped by ROW_ID, ordered by that ID descending
and limited to five results returned the same five IDs and sums in both
releases. The 0.35.0 CLI decoded 10,000 rows, read 47 pages and sorted
10,000 group inputs. The 0.36.0 CLI decoded five rows, read one page and
used no group or output sort. Counters exclude snapshot open.

The C API suite passed 162,259 checks. The paged tests passed on live and
snapshot readers with a 128 KiB connection budget. The allocation-failure
suite derives its case count from allocations actually made by the plan.
The full Nix build and archive verification were skipped for this release.

# Continuing from 0.35.0

The C API suite passed 196,628 checks, and paged SQL passed for snapshots
and live directories at 128 KiB. Embedded scaling runs covered DSADB and
SQLite reads, live updates, rollbacks and mixed operations. Reports were
generated for one and two workers, including the single-writer DSADB cases.
The private-server Nix run, Docker build and archive verification were skipped.

# Continuing from 0.34.0

A three-table cross join with 1,000 left rows and two 50-row inputs returned
80 on both 0.33.1 and 0.34.0. Across the two join stages, candidate visits
fell from 2,550,000 to 2,500. See test_join_input_filters in tests/test_db.c.

The C API suite passed 196,555 checks, both paged SQL readers passed with a
128 KiB budget, and DSADB and SQLite agreed on the filtered_join workload.
The four-engine Nix run and archive verification were skipped for this handoff.

# Continuing from 0.28.0

The C API suite passed 196,292 checks. The paged SQL suite passed for both
live directories and snapshots with a 128 KiB connection budget. A CLI
timeout smoke test interrupted a long aggregate. Full Nix, release and
archive checks were skipped for this handoff.

Use `EXPLAIN ANALYZE` to distinguish rows decoded from rows counted through
live block metadata. For joins use `--join-stats` to identify repeated
right-side scans. A streaming join can rescan its right input for each left
row and a RIGHT or FULL join still needs space for its match bitmap.
Cooperative deadlines depend on execution reaching a progress checkpoint.

# Continuing from 0.27.0

Start with `tests/paged.py` for resident versus paged joins and
`test_page_cursors` in `tests/test_db.c` for allocation failure and retry.
Right inputs own their projected rows for an execution. A bounded
primary-key probe may evict its last block, so operators holding text across
input advances must own it. The statement tracks this with `transient_rows`.
Right/full joins keep one match bitmap for the lifetime of an execution.
A large non-key right input can exceed the connection limit. Partitioned,
spillable hash joins would address that case.

`nix run .#benchmark-quick` runs the four SQL adapters. Review
`index.html`, `adapters/status.tsv` and the driver logs in the printed
result directory. Range measurements for the uploaded and updated engines
are under `bench/reference/range-0.27.0/`.

# Continuing from 0.22.0

Run `nix run . -- --paged --database demo.db --scan-stats --memory-stats -e 'SELECT name, balance FROM accounts WHERE id=1;'`.
Use `--paged --load accounts.snap` for an immutable export. Both reader
handles support single-table SQL. The live reader holds the normal exclusive
lock and uses WAL recovery. Writes and joins require the resident open.

Open validates the row encoding and builds sparse bookmarks every 256 base
rows or at an insert boundary. Updated and deleted slots have a sparse overlay.
Each cursor uses two DSA pager frames. ROW_ID predicates narrow the block range.
Catalog entries, bookmarks and sparse edits remain resident. Opening still scans
the history. Primary-key uniqueness is checked by the full resident loader.
Next work is page-backed joins and persistent indexes. Run tests/paged.py to
repeat the 128 KiB live and snapshot checks.

# Continuing from 0.21.0

Group and DISTINCT runs now own their TEXT and serialize its bytes. The
executor reuses the group input expression arena and copies text that crosses
a group, heap or batch boundary. Tests cover binary, empty, nullable and
computed strings, multi-pass merges and top-N replacement. The CLI reports
the connection heap high-water mark with `--memory-stats`. Use a separate
budget with `--memory-limit BYTES` to test the next page-backed scan.
The existing storage codec and the pinned DSA pager supply the next row source.

# Continuing from 0.20.0

## Start here

The uploaded working tree identified itself as 0.19.1. It already contained
series generators, prepared-query optimizations and four-engine read
benchmarks. Its staged changes are preserved in an import commit, and the
release archive includes the supplied completed benchmark runs. The DBMS
and native C benchmark target strict C89. Use the existing Nix flake and
the author's pinned hydrastro/dsa dependency.

The owner permits breaking pre-release formats and interfaces. When a new
storage layout simplifies the design, version it explicitly and regenerate
fixtures and demos from SQL. Prioritize transaction semantics, crash recovery
and testable behavior of the current format. Legacy readers and migration
tools are optional.

## This iteration

- `src/catalog.c` owns DROP, table/column renames and TRUNCATE storage swaps.
  A journal reference protects dropped tables. Original names remain alive
  through WAL encoding. Use the captured statement-time names for new WAL
  operations. Write rollback must work under allocation failure.
- `src/information_schema.c` creates a private relation per bound metadata
  source. Rows are materialized from the current catalog at execute. Inputs
  and results can therefore use normal joins, sorting, prepared statements
  and read guards. The views currently expose user tables and primary keys.
- Prepared SELECT/DML remains bound to its original object across a rename.
  A committed drop invalidates the plan even after name reuse. Expanded
  wildcard labels are owned by the statement. A TRUNCATE restart deliberately
  permits row-ID reuse. Future persistent indexes and versioned references
  must account for that reset.
- `tests/catalog.py` checks DDL across reopen, savepoint undo, catalog joins,
  exact metadata, and 32 randomized SQLite schema histories. `tests/test_db.c`
  checks prepared lifetimes and allocation-free DDL undo. The 660 simulated
  crash cases also check the old or new schema and its row IDs.

## Release checks

The x86_64-linux Nix engine check passed against the pinned DSA revision.
The C API suite reported 123,699 assertions. Other checks included 3,376
SQLite comparisons, 1,200 exact numeric oracle cases, 114 live storage
fault scenarios and 660 DSA simulated crash scenarios. ASan/UBSan passed
with leak detection disabled. A separate Valgrind C API run found zero
errors and zero outstanding blocks. The aarch64-linux build remains unverified.

Both native C read adapters produced matching results across all 12
workload/repeat pairs using the host SQLite 3.46.1 runtime. The host smoke
build used local SQLite ABI declarations because the development header was
unavailable. The durable adapters verified rows after reopening DSADB and
SQLite at batch sizes 1, 10 and 100. PostgreSQL and MariaDB durable runs
still need execution on a host with both servers. Their recorded 0.19.1
read runs are included in the archive. The offline Nix store lacked a source
dependency for the benchmark packages.

## Next engine milestone

Give live SQL scans a page-backed source. The snapshot visitor already
decodes one row at a time, but normal reads still use resident slot arrays
and primary-key maps. First replace group spill records' borrowed TEXT
pointers with owned bytes or validated stable references. Cover wide TEXT,
computed strings and NULLs across run merges under a tight memory budget.
Then drive a projected and filtered SQL scan through a bounded frame cache.
An acceptance test should query more live data than the configured heap,
verify the rows independently and report peak memory. Persistent secondary
indexes can then resolve row IDs without retaining every row in memory.

## How to interpret the benchmarks

Run the native C comparison for embedded API cost. The Python adapter suite
measures the cost an application sees, including per-call ctypes overhead
and PostgreSQL/MariaDB socket round trips. In the uploaded completed
`20261208T192612Z-all-7aK0PycC` run, DSADB point p50 was 0.510 microseconds
through native C and 15.644 microseconds through the Python adapter. SQLite
was 0.811 and 5.249 microseconds respectively. Those figures are historical
measurements from the supplied machine and harness. The native and Python
workloads use different traces, so subtracting their timings does not isolate
FFI cost.

Use `nix run .#benchmark-durable` for single-client persistent writes.
Compare equal commit batch sizes and the same storage volume. Report
end-to-end transaction p95 alongside COMMIT p95 and rows/s. Record the
checkpoint policy, filesystem and device. Closing and reopening verifies
the results. The fault suite independently exercises crash outcomes.
Run server concurrency separately. A live DSADB handle currently takes an
exclusive lock, and active read cursors block writes. See
[the benchmark guide](../bench/README.md) for commands, settings and outputs.

# Previous release 0.16.0

Run the new row-ID and bitmask example with
`nix run . -- --sort-memory 1 < examples/row-ids.sql`.

## Storage and execution

A table's DSA row vector now contains slots with a cell-array pointer and
an immutable unsigned ID. Live slots remain in ascending ID order. Undo
releases IDs allocated by rolled-back inserts. VACUUM moves whole slots
and fixes primary-key positions. Table images store a high-water mark and
individual IDs when deletion creates gaps. Normal WAL inserts derive IDs in
replay order. The format details are in [snapshot-format.md](snapshot-format.md).

The SQL planner seeks a stable ID or bounds a range by binary search.
Unqualified ROW_ID() requires one table. A join can use ROW_ID(alias)
and null-extends the absent input's ID. One row-ID sort key on a
single-table, ungrouped, non-DISTINCT SELECT uses slot order. EXPLAIN
shows its direction. Compare effects across point seeks, range reads,
GROUP BY, outer joins and prepared parameter rebinding in the new tests.

The public C visitor reads pages from immutable exported snapshots. It
decodes a row, calls the client and releases the row before advancing.
It checks page integrity, row-ID order and schema/cell encoding. Primary-key
uniqueness is checked by the full loader. A callback can cancel a scan.
The live SQL engine still uses resident rows and primary-key maps.

## Verification

The x86_64-linux strict C89 and Nix flake checks passed against the locked
DSA. The C suite reported 115,703 checks. Additional suites passed 3,376
SQLite comparisons, 1,200 exact numeric oracle cases and 660 DSA simulated
crashes. The crash test also checks the next ID after recovery from a
transaction that inserted and deleted the highest ID.

A visitor regression scans 4,095 rows under a 64 KiB engine heap cap, with
binary text, exact decimals and a nullable timestamp. Full load of the
same snapshot exceeds that cap. The Python oracle checks 32-bit and 64-bit
bitwise results, filtered and spilled DISTINCT aggregates, legacy and
malformed ID images, and exhaustion at 4,294,967,295. ASan/UBSan ran with
instrumented DSA and leak detection disabled. A separate Valgrind run of
the C API suite reported zero errors and zero outstanding blocks. The
aarch64-linux target remains unverified for this release.

## Next storage milestone

Give live SQL scans a page-backed row source. Replace borrowed TEXT pointers
in group spill records with owned bytes or validated durable references
before permitting eviction during a query. Use stable IDs as secondary
index payloads once live record lookup can locate rows across eviction.

## Previous release 0.15.0

The latest example groups events by ISO week and sums elapsed microseconds.

    nix run . -- --sort-memory 1 < examples/event-report.sql

Temporal values store a day ordinal, seconds within the day and fractional
microseconds. `src/temporal.c` owns the calendar and clock rules. Query
operators share the existing sort and DSA hash paths. DATE and TIMESTAMP
use the same hash domain for midnight comparisons. The public batch formats
values at its boundary. Snapshot and WAL codecs use integer fields.

Execution captures a UTC instant for statements that need a clock. An
INSERT SELECT shares that instant with its source. Clock defaults are
schema metadata, and the WAL records the resulting values of each write.

The static library, shared library and CLI built against the pinned DSA.
Runtime tests and Nix checks were skipped for this release. The next
storage milestone is stable row identifiers and page-backed scans before
persistent secondary indexes.

## Previous release 0.14.0

This release integrates the join checkpoint at d7d9256 and the numeric
branch at 671283f. The build uses the existing Nix flake and pinned DSA.
The new example exercises defaults, mixed numeric joins and grouped
decimal averages in a single import and report.

    nix run . -- --join-stats --sort-memory 1 < examples/invoice-report.sql

Column defaults use the typed cell codec in snapshot.c. CREATE owns the
catalog values. Prepared writes borrow them under their table reference.
AVG allocates its widened sum and count inline in each group's state. Its
offset from the result slot survives hash-map relocation and sorted-group
reuse. DISTINCT uses the same value sorter as COUNT.

The Linux Make build completed. The runtime suites and Nix checks were
not run for this release. Historical results below describe earlier
revisions. Next storage work is stable row identifiers and page-backed
scans, followed by secondary indexes.

## Where to continue

- src/select.c owns the sorted group iterator, its one-row lookahead and its
  read guard. Unordered GROUP BY streams when sort memory is positive and
  SELECT DISTINCT is absent. Ordered or DISTINCT output consumes the same
  iterator into the output operator. Aggregate input sorting scans the
  source in full before any group is returned.
- src/distinct.c owns each aggregate's argument runs. COUNT deduplicates on
  value. SUM sorts (value, ordinal), keeps the earliest ordinal, then adds
  in ordinal order. Small sums reuse their in-memory vector. Large sums use
  a second sorter. FILTER runs before argument evaluation. Non-NULL
  arguments contribute to the diagnostic input count. Replay contributes
  run and pass counts. A zero sort target uses the earlier hash execution.
- For live page-backed scans, build on the 0.16.0 stable IDs.
  The existing group-input temp codec borrows process-local text references
  under a read guard. Replace those with owned text or validated page/slot
  references before introducing eviction or concurrent writers.
- Each active sorter has its own run target. Many simultaneous DISTINCT
  aggregates can still consume the connection's memory or file-descriptor
  budget. A shared per-query run budget and bounded scheduling across
  aggregates would extend this work.

## Reproducing the tests

```sh
nix flake check --no-write-lock-file -L
nix develop -c make test test-differential
# For a sibling checkout of the locked DSA
make -C ../dsa
make -j4 DSA_DIR=../dsa test test-differential
DSA_DIR=../dsa ./scripts/sanitize.sh
```

tests/test_db.c covers the 128 KiB budget, 2,500 groups, restart after
cancellation and SUM overflow order. tests/sort_io.c sweeps temp-file
failures and retries the same prepared query. tests/differential.py compares
global and grouped DISTINCT results against SQLite across four run targets.
See [validation](validation-0.12.0.txt) for the executed checks.

## Historical implementation notes

## SQL and execution in 0.9.0

RIGHT and FULL joins use a match bitmap and drain the unmatched right rows
of each stage into the remaining joins. WHERE follows all ON matching.
Conditional programs build operand links after group-key rewrites and parameter
binding. The common eager path still evaluates its compact postfix program.
INSERT SELECT owns a prepared source with the same DSA allocation context
as its target. It copies results before publishing rows and uses the existing
INSERT journal, including for self-inserts and conflict skips.
See the README for SQL semantics and validation-0.9.0.txt for executed checks.

## External grouping from 0.8.0

Nonzero sort targets select SORT GROUP instead of HASH GROUP. Group keys
and aggregate argument values are evaluated once during the input scan.
FILTER precedes evaluation; rejected arguments are represented by NULL.
The input sorter uses DSA vectors and the existing four-tape merge
algorithm. A source ordinal preserves scan order within each group,
including checked SUM overflow semantics. Only one aggregate state tuple
and its distinct sets need to be active at a time. Zero selects the
previous hash grouping operator.

Group input text refers to existing immutable row or parameter text held
by the parent cursor's read guard. The private anonymous grouping tapes
encode these process-local references, not portable text records. They
are never reopened, shared, recovered, or used for persisted data. This
avoids dangling text in output and unbounded copying; it also means these
tapes must be trusted, and should be redesigned to use validated stable
record identifiers before introducing page eviction, concurrent writers
or untrusted temporary storage. The normal output sort still serializes
text by value. Snapshot and WAL formats remain unchanged.

In 0.8.0 the largest aggregate-local DISTINCT set and unordered group output
still occupied RAM. The 0.12.0 changes above address both limits.

## Roadmap toward a complete modern embedded relational DBMS

1. Execution memory: stable spill references, a shared run budget and memory accounting for all
   operators; cancellation during blocking operators.
2. Storage: DSA page-backed records with buffer-pool pinning and
   eviction, persistent ordered secondary/composite indexes, free-space
   management and storage format migration tests.
3. Transaction isolation: concurrent readers, snapshot isolation/MVCC,
   transaction visibility, conflict handling, checkpoint horizons and
   multi-process locking; crash consistency on every transition.
4. SQL completeness: approximate numerics, intervals, time zones,
   constraints and foreign keys, ALTER/DROP, subqueries and CTEs,
   set operations, windows and schema evolution.
5. Optimizer: catalog statistics, selectivity, cost-based join ordering,
   range and index scans, predicate pushdown, EXPLAIN ANALYZE.
6. Production hardening: fuzzing, corrupted-page validation, reproducible
   benchmarks, resource and cancellation controls, backup/restore,
   NixOS cross-architecture CI and compatibility testing.
7. Optional server layer: protocol, authentication and authorization,
   isolated sessions and observability. Keep the embedded engine
   independently usable.

These are future milestones, not features claimed by this release.
