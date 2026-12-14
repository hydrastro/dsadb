# Implementation decisions and next steps

Version 0.12.0 targets C89 throughout the engine and its public API.

## Current execution flow

```mermaid
flowchart TD
  SQL[SQL and parameters] --> Parse[Lexer and syntax tree]
  Parse --> Bind[Names and type checking]
  Bind --> Code[Expression bytecode]
  Code --> Plan{Access path}
  Plan --> Hash[Primary-key lookup]
  Plan --> Scan[Row scan]
  Hash --> Input[Input rows]
  Scan --> Input
  Input --> Join[Optional nested-loop joins]
  Join --> Filter[WHERE]
  Filter --> Group[Optional hash groups and HAVING]
  Group --> Window[Optional window buffer, sorts, frames and QUALIFY]
  Window --> Project[Projection and optional DISTINCT]
  Project --> Order[Optional sort or top-N]
  Order --> Batch[OFFSET, LIMIT and column batches]
```

`db_prepare` parses, resolves names, checks known types, and compiles expression
programs. Parameter-dependent types are checked again at execute. Execution
does not traverse the AST. The rule-based planner recognizes primary-key equality in
WHERE and joins that probe the new right input's integer key. An equality
on another right input column builds a DSA hash map lazily on the first
non-NULL probe (a Swiss table unless `join_map` names another of DSA's
seven; src/map.c dispatches every engine map by its spec). Map entries
point to chains of one-based row slots for duplicate keys. A budget failure during construction releases partial
state and selects a scan for the rest of that execution. The left-deep
join iterator stores a position for each input and resumes across fetches.
Each LEFT JOIN tracks whether ON matched any candidate before considering
NULL extension. The WHERE predicate sees the completed tuple.

Unordered scans stream directly. SELECT DISTINCT uses a hash set for
memory-only execution or small unordered limits. The spillable path shares
one tuple ordering between duplicate elimination and ORDER BY. Grouped queries consume input into per-group states and evaluate
HAVING once per group. Group keys compile to scalar programs.
The planner rewrites matching expression subtrees in grouped output to read
from the key tuple. Aggregate FILTER predicates run before their arguments. Ungrouped aggregate queries start with a single
aggregate state, including on empty input. With a nonzero run target the input sorter clusters group keys and
preserves source order within each group. The result cursor keeps one group
and one input lookahead record. Ordered group output feeds a second sorter.
Aggregate-local DISTINCT uses an argument sort for each distinct aggregate.
COUNT combines equal values during merges. SUM keeps the first ordinal for
each value and restores ordinal order before checked addition. Sorted queries
retain projected cells and any extra sort keys under the cursor's read guard,
so text payloads can be borrowed. With a finite LIMIT the heap evicts the
least desirable retained row. All operator buffers use the database allocator.

| Module | Responsibility |
| --- | --- |
| `include/db.h` | Opaque handles, statuses, configuration, bindings, borrowed result batches |
| `src/memory.c` | Budgeted allocator, DSA context, statement arena chunks, text ownership |
| `src/sql.c` | SQL lexer and parser |
| `src/plan.c` | Name binding, aggregate and expression compilation, access-path choice, EXPLAIN |
| `src/value.c` | Type rules, three-valued logic, overflow checks, bytecode interpreter |
| `src/distinct.c` | Aggregate argument sorting, duplicate removal and SUM replay |
| `src/select.c` | Join iteration, hash aggregation, duplicate elimination, ordering and read batches |
| `src/window.c` | Window function binding, row buffering, partition sorts, frames and QUALIFY |
| `src/db.c` | Catalog, rows/index, schema and INSERT publication, statement/cursor lifecycle |
| `src/snapshot.c` | Versioned page, catalog and row codecs using the DSA pager and CRC |
| `src/snapshot_file.c` | POSIX file adapter, atomic snapshot publication and reopen |
| `src/mutation.c` | Stage row updates/deletes, validate primary-key changes, evaluate CHECK and RETURNING |
| `src/reference.c` | Foreign keys: binding parents, statement-level checks and referential actions over the journal |
| `src/constraint.c` | ALTER TABLE ADD/DROP CONSTRAINT and CREATE/DROP INDEX: validation of existing rows, undo and log replay |
| `src/index.c` | Secondary indexes: hash-chained row slots, maintenance, lookups and integrity checks; ordered views in a sorted array or one of DSA's order-statistic trees (rank and select) |
| `src/map.c` | The engine's hash maps: specs (`kind(name=value, ...)`) and dispatch over DSA's seven backends |
| `src/regex.c` | XQuery regular expressions: parser, Pike VM, backtracking for back-references, the SQL regex functions |
| `src/unicode_data.c` | Generated Unicode general categories and simple case mappings |
| `src/unicode_norm.c` | Generated Unicode normalization tables: combining classes, decompositions, composites |
| `src/interval.c` | INTERVAL types: parsing, formatting, qualifiers, arithmetic and EXTRACT |
| `src/assertion.c` | Assertions: which ones a change must check, evaluation, deferral |
| `src/domain.c` | Domains: inherited defaults, refresh after changes and undo, validation, loading |
| `src/transaction.c` | Journal ownership, rollback and savepoints |
| `src/live.c` | Directory lock, DSA WAL lifecycle, commit, import, compaction, checkpoint, a store cut back for a rewind |
| `src/stream.c` | The change stream: capture, identity and store instance, archive files, base backups and their refresh, recovery, applying records on a standby |
| `src/twophase.c` | Two-phase commit: prepared transactions' files, holds, commit markers, restart restore |
| `src/parallel.c` | Parallel scans: worker threads marking a resident table's WHERE before the scan reads it in order |
| `src/logical.c` | Logical replication: publications and subscriptions, the logical record written at commit, filtering, the first copy, applying by key |
| `src/heap.c` | The buffer pool's file: evicted rows on slotted pages, cached by DSA's pager with a replacement policy, a free space stack, large records in runs of pages |
| `src/evict.c` | Rows that leave memory: handles in their slots, bringing rows back (into the slot, or a reader's holder), the clock per table, safe points, the rows journals and snapshots name, UNIQUE keys' strings kept |
| `src/monitor.c` | Statistics counters (transactions, sessions, WAL, checkpoints, VACUUM and ANALYZE, transaction ids), database size, their resets |
| `src/upstream.c` | A replica's client of its primary: conninfo, authentication (SCRAM), base backup, streaming, timeouts |
| `src/cli.c` | Script splitting and TSV display; no engine semantics |

There is deliberately no artificial manager class hierarchy. Interfaces are
introduced where ownership or behavior changes. Splitting `db.c` into catalog,
storage, and execution modules is appropriate when live tables move to persistent pages;
the public API remains opaque so those internals can evolve.

## Latency paths

Filters run through `db_test`. On first use `fast_examine` matches the
program against fast terms (comparisons, BETWEEN, IS [NOT] NULL, LIKE,
uncorrelated IN, arithmetic of two leaves, SUBSTRING/UPPER/LOWER of
leaves, under AND, OR and NOT) and records the predicate's shape. The
commonest shapes (`fast_simple`) are decided in `db_test` itself from
operands resolved then: 1 column vs parameter or literal, 4 column
BETWEEN two of them, 5 leaf op leaf vs leaf; `db_test_program` takes 2
(LIKE a parsed literal pattern), 3 (IN over a query's INTEGER bits) and
every other fast term, and hands anything else, including every error,
to the interpreter. Only TRUE passes, so NULL rejects. The shape fields
are a few bytes, as every program carries them: memory-budget tests
depend on program size.

INTEGER expressions compile to register programs (`db_reg_run`): each
operand is an offset from one of four bases (registers, row, literals,
parameters), comparisons that decide a WHEN jump themselves, and a CASE
or COALESCE whose later tests and values need no code of their own
becomes branch-free selects. The aggregate loops call them directly. `accumulate` decides each
aggregate's shape once (`aggregate_shape`): COUNT(*), and COUNT, SUM,
MIN and MAX of an INTEGER column, fold inline. `global_group` and
`joined_next` iterate a resident table's slots themselves when the scan
is plain (`plain_scan`), applying the filter per slot, as `left_next`
and `source_next` would. Before that, a plain scan asks `db_test_leading`
once per execution for a comparison of a column with INTEGER constants
that every passing row must pass (the predicate itself, a conjunct of an
AND chain, or one of the prefilter's) and `leading_next` skips, a chunk
of slots at a time, the rows whose INTEGER cell it rejects, with a range
test (`low`, `span`) when the passing values form one interval: the rest
of the predicate runs only for the rows it passes or cannot decide. A
WHERE with subqueries keeps its subquery-free conjuncts as a prefilter
tested first, and AND or OR over a subquery operand evaluates the other
operand first and stops once it decides. The top-N set (`best_*` in select.c) pools
tuples and heaps their slots. Single-row INSERT (`fast_insert`) and
unjournaled UPDATE (`mutate_in_place`) check at run time that nothing
(triggers, checks, indexes, keys, a disk table) needs the general path.

Paged readers keep decoded blocks in an LRU charged to the memory budget;
a cursor pins the block it reads, unpinned blocks are released above a
quarter of the limit and before any allocation would fail. Sorting uses
radix passes for INTEGER keys and otherwise a stable merge sort of
pointers, then permutes the records in place.

## SQL/CLI

src/sqlcli.c is a client of db.h only, in its own library: Part 3's
routine names would otherwise meet an ODBC driver manager's. A statement
handle holds one prepared statement, its parameter and column bindings
(arrays grown on demand), the current batch from db_next and a row
within it, and SQLGetData's column and offset. Parameters are bound to
the engine at SQLExecute, after checking that every one is bound (07002),
by the C type and the declared SQL type. Without autocommit the CLI runs
START TRANSACTION before a statement that does not control transactions
itself, so the engine's own transaction state is the CLI's. Catalog
functions run information_schema queries assembled from pieces (C89
limits a string literal to 509 characters). Diagnostics are per handle,
cleared by each call.

## Collections

An array or multiset value is one byte string, its elements encoded one
after another behind a count, so every part of the engine that stores,
copies, spills, logs or pages a string already handles collections, and
only expression evaluation, comparison and store assignment look inside
(collection.c). Multisets are sorted when built: equality of multisets
is then a merge of two sorted lists, duplicates are runs, and grouping a
multiset needs no canonicalization. The standard's predicates over
collections are three-valued, so equality is computed separately from
the total order that sorting, keys and grouping use. UNNEST is a
rewrite into a derived table over `generate_series`, which inherits
LATERAL, correlation, typing and planning from the derived-table code;
supporting it needed derived tables to read enclosing queries, which the
standard allowed all along.

## Collations

A collation travels with the value rather than the plan: a string's
spare `zone` field (used only by zoned datetimes otherwise) holds a tag
naming the collation and whether COLLATE was written. One comparison
routine then serves every operator, sort, hash and key, and the
standard's derivation rules reduce to "explicit, else left, else right"
at the moment two tagged values meet. Stored cells carry no tags, so a
collation change never rewrites rows and the snapshot format only
records the column's collation; the plan re-tags a collated column
where it reads it (an OP_COLLATE after the OP_COLUMN), and the handful
of paths that read cells without a program (hash join keys, foreign-key
and UNIQUE maps, automatic indexes, materialized subquery rows, set
operation rows) tag them themselves. Secondary indexes stay
byte-ordered and are not used for collated columns, which keeps index
maintenance and the paged format unchanged; UNIQUE maps, which must
decide duplicates under the collation, hash tagged keys. Fast paths that
compare bytes (the radix sort, fast filter terms, INTEGER registers)
check the tag and defer to the interpreter, so text under the default
collation pays nothing.

## Procedures

A procedure is stored as text, like a view or a function, and read again
by every CALL, so it always sees the catalog as it is. Its body becomes a
tree of nodes whose SQL is compiled by the ordinary parser and planner;
the only new piece in them is the variable leaf, which reads a slot of
the running call's frame. Resolving names in the binder rather than by
rewriting text keeps the standard's rule that columns hide variables,
and lets nested queries, index lookups and fast filters treat a variable
like a bound parameter. Control flow is an interpreter over the tree;
conditions of IF, CASE and loops are one compiled CASE expression each,
so their evaluation, laziness and three-valued logic are the engine's.
Queries a loop or cursor reads are materialized when opened, which gives
the insensitive cursor semantics without keeping readers open across the
statements the loop runs. The same materialized rows make the procedure's
result sets: a WITH RETURN cursor still open at its block's end moves, with
its columns' names and types, to the CALL statement, which then serves
them as batches like any query's; nothing reads the tables after the
procedure has returned.

## Roles and privileges

Grants are data, not catalog structure: three hidden tables hold roles,
role authorizations and privilege grants, so the journal makes them
transactional and snapshots, the live log and the paged reader carry
them without a format change. Reading them for every check would be
slow, so a cache keyed by a serial number holds them, and the serial
moves whenever the tables, the session's identity or an undo could
change an answer. Checks happen at execution, not at prepare, because
the same prepared statement may run as different users; each statement
carries the list of privileges its compilation recorded, and a passing
check is remembered until the serial moves, so a hot prepared statement
pays one comparison. Ownership is the schema's: one owner per schema
keeps the rule simple and matches the standard, where privileges are
granted by an owner and lost when the chain of grant options back to it
breaks, which `supported` computes as a fixpoint rather than tracking
dependencies grant by grant. Stored definitions run with their owner's
rights because they are reread with their schema as scope, which is
where the requirement's definer comes from.

## Schemas

A schema object's catalog key is `schema.name`, a public one's its bare
name, and a schema is itself a catalog entry keyed `schema.` whose
view_text marks it, like domains and functions. One map keeps every
lookup, the journal (so DDL in schemas is transactional), snapshots, the
live log and the paged reader unchanged; the price is that a qualified
key fits the 63 bytes every stored name has, and that new names cannot
contain `.`. Name resolution happens while parsing (`relation_name` and
`object_name`), so the rest of the engine only sees keys. Stored
definitions are text read again whenever they are used, so they cannot
remember what their names meant when they were created; instead they
read their names in their own schema first, and do so from their
creation on, which keeps the reading stable. The standard would read a
definition's names in the session's default schema at creation; the two
agree whenever the definition lives in that schema.

## Time zones

A zoned datetime is stored as its UTC instant plus a displacement kept in
the value header's padding, so ordering, hashing, keys and comparisons,
which read the instant, needed no change, and only formatting, EXTRACT
and conversions look at the displacement. Conversions between zoned and
local values need the session's displacement, which the type checker
cannot see; they happen only where a statement converts explicitly or
stores a value, and comparisons between the two kinds are refused rather
than silently converted.

## Binary strings and dynamic SQL

Binary strings reuse the string value layout instead of adding a second
payload, so every path that moves strings (rows, spill files, snapshots,
the live log, result vectors, hash keys) handles them by testing
`db_is_string`; only operations with character meaning are TEXT-only.
That keeps the type distinction in the type checker, where the standard
puts it, and leaves storage formats unchanged: a binary cell is written
exactly like a text cell under a column whose type byte says BINARY.

EXECUTE is resolved when it is prepared: the result is the named
statement itself, compiled from its text, so it runs at full speed and
needs no executor support. The cost is staleness: names can change after
the EXECUTE was prepared, which a connection-wide serial detects.

## Temporary tables and column changes

A temporary table is an ordinary catalog table flagged `temporary`. Its
rows use the same journal, so rollback and savepoints need nothing new;
what differs is persistence and COMMIT. Snapshots and the live log count
and write only persistent tables, and a commit whose journal holds no
persistent change skips the log entirely. ON COMMIT DELETE ROWS is applied
after the journal is released, so the clearing itself is never undone.
Definitions stored in the catalog (views, triggers, assertions) cannot
name a temporary table, because they would outlive it.

SET DATA TYPE rebuilds rows like ADD and DROP COLUMN: the new version is
built completely before the table changes, the change keeps the old one,
and whichever version loses (old at commit, new at rollback) frees its
cells of that column. Key columns are excluded so the primary-key map,
UNIQUE maps and index chains never need rehashing. CHECK constraints and
generated columns are recompiled against the new layout before the
statement succeeds. DROP COLUMN finds dependent views and triggers by
compiling them again after the drop, the same test DROP TABLE uses.

## Primary key order and expression evaluation

Resident tables find rows by primary key through a hash map, which has
no order, and rows live in insertion order. Rather than maintain a second
index on every write, the ordered key view is a cache: a sorted array of
keys built by the first statement that wants key order and extended by
inserts, with out-of-order keys parked until the next reader merges them.
It holds keys, not slots, and the hash map decides membership, so
deletions, rollbacks that pop rows and vacuums that move slots need no
maintenance; only restoring an old key set wholesale (rolling back
TRUNCATE) drops it. Too many pending or stale keys drop or rebuild it. It
is therefore cheap for tables never read in key order and never wrong
for tables that are, and failing to build it only costs the scan it would
have saved. A real ordered index (CREATE INDEX on ranges) remains a
later step.

INTEGER programs: most filters and computed columns over INTEGER columns
are arithmetic, comparisons and logic. Running them on machine integers
avoids copying 32-byte values through the general interpreter's stack.
The general interpreter remains the definition: the fast path declines
any value that is not INTEGER, BOOLEAN or NULL and any result whose
declared type differs, and since evaluation has no side effects a
declined program simply starts over.

Computed join keys reuse the hash and primary-key probes, which read the
probe value from a slot of the joined row: the expression's value goes in
a hidden slot past the visible columns, so probing code is unchanged.

## Hybrid grouping and SQLSTATE

GROUP BY under a sort memory target hashes groups into a map while its
estimated size fits the target. When the map is full it stops taking new
groups: rows of groups already in it still fold there, and rows of other
groups go to the group sort. Groups in the map and groups in the sort are
therefore disjoint, so the output is the map's groups followed by the
sorted groups. The map owns its keys' text and its TEXT extrema, so the
text arena can be rewound for every input row. A sorted DISTINCT uses the
same idea with a set of output rows in front of its sort.

Failures carry an SQLSTATE derived in one place from the status and the
message (sqlstate.c), so the many sites that call `db_fail` need not each
choose a code.

## Extended CASE and row subqueries

A simple CASE whose WHEN operands are predicates is `OP_EXTENDED_CASE`:
its first operand is the CASE operand and each WHEN is a BOOLEAN predicate
in which `OP_CASE_VALUE` stands for that operand. The compiler records the
operand's code position while it emits the CASE and stores, in each
reference, the distance back to it; the type checker reads the operand's
type there, GROUP BY rewriting recomputes the distance when it replaces
key subexpressions by `OP_GROUP`, and window absorption leaves predicates
that read an outer operand in the phase-two program. At run time the CASE
pushes the operand on the statement's `case_values` stack, so nesting and
recursion see their own operand.

A row subquery is a `SOURCE_SCALAR` derived source with a row width: the
compared row and then the correlated values are its operands. A multiple
assignment from a row subquery parses the subquery once per target, each
copy yielding one `field` and binding the first copy's parameters
(`clone_of`, as grouping-set arms do).

## Correlated subqueries

An expression subquery is its own compiled statement. Names it cannot bind
become `OP_OUTER` slots, and the parser adds matching column operands to the
subquery node in the enclosing statement, which evaluates them with the row
it is processing. The subquery re-executes when those values change. An
equality between its first table and an outer value is answered from a
transient sorted index that lives until the enclosing statement finishes.
A set operation's inputs correlate the same way: each input's outer names
are bound in the compound's statement, which computes their values before
the input runs.

## SQL-invoked functions

A function is stored as text, like a view, and compiled at every call
site into a nested statement `SELECT CAST((body) AS type)` whose
parameters are the function's, bound by name and typed as declared.
Calling it assigns the arguments to those parameters and evaluates the
body's expression directly with the nested statement's stack, so a body
without queries costs about as much as the expression itself. Subqueries
in the body are ordinary correlated subqueries of that statement: they
re-execute when a parameter they read changes and are cleared when the
calling statement finishes. Because definitions are compiled into the
statements that use them, a statement records the views and functions it
compiled, and replacing or dropping one detaches the old entry, which the
statement notices before it runs again.

A table function's body is a query compiled the same way into a derived
table of the calling statement, its columns those of RETURNS TABLE. Its
arguments are a one-row query of their own whose outer names become the
FROM item's lateral references; when they change, the arguments are
evaluated, assigned to the parameters, and the body materializes again.

## Domains

A domain is a view-like catalog entry whose text is its definition and
whose one column, `value`, has its type and default. A column of a
domain names it (`db_column_t.domain`). A column without a DEFAULT of its
own borrows the entry's default value (`domain_default`): ALTER DOMAIN
replaces the entry and `db_domain_refresh` points every such column at
the new entry, which needs no memory, so undo can do the same after a
ROLLBACK. Write statements compile each domain column's constraints into
a rules statement (`db_domain_rules`: the CHECK conditions over a
one-cell row) checked before the table's CHECK constraints; CAST to a
domain wraps the cast in OP_DOMAIN with its own rules statement, and
domain parameters of functions are checked when arguments are assigned.
Each rules statement has its own stack and text, so checks may run in the
middle of evaluating another expression.

## Assertions

An assertion is a view-like catalog entry holding its condition and
deferral. `execute_write` runs a data change of the outermost statement
in a transaction of its own when none is open and, when it succeeds,
checks the immediate assertions that read a table the statement's
journal entries wrote (`db_check_assertions`); COMMIT and the end of an
implicit transaction check the deferred ones over the whole journal.
Each check compiles `SELECT (condition)` as an ordinary statement.

## Triggers

A trigger is text, like a view, compiled when it fires. References to the
changed row become typed parameters bound per row, so a trigger's
statements are ordinary prepared statements, and transition tables are
private tables visible by name while they are compiled. BEFORE row
triggers run where rows are built, before generated columns and CHECK.
AFTER triggers run when the statement's changes are complete: row
triggers walk the statement's journal entries, so changes made by MERGE,
upserts and referential actions fire them too. The statement and its
triggers share one journal mark, inside an implicit transaction when
autocommit would otherwise commit each nested statement.

## Updatable views

A data change through a view is rewritten into one on its base table
while the statement is parsed and compiled. The view's text is parsed
again into nodes marked as base-table expressions, nested views are
substituted level by level, and the statement's own names are replaced by
those expressions before binding, so every later stage (index lookups,
CHECK, triggers, RETURNING) sees an ordinary statement on the base table.
The views' conditions join the WHERE, and the conditions a check option
covers become CHECK programs that accept only TRUE.

A view with an INSTEAD OF trigger for the event is not rewritten: the
statement reads the view like a SELECT would (UPDATE and DELETE use it as
their derived table), computes every OLD and NEW row, and then fires the
triggers row by row, as ordinary prepared statements with the rows bound
as parameters.

## Row pattern recognition

MATCH_RECOGNIZE is a derived source whose query reads the input rows;
materializing it sorts them, matches the pattern partition by partition
and writes the output rows into the source's table. The pattern is
compiled into a small backtracking program: variables test their DEFINE
condition with the row tentatively mapped, splits push choice points in
preference order, and registers let an unbounded repetition refuse an
iteration that consumed nothing. DEFINE and MEASURES are ordinary
programs of a private statement whose pattern operators read the match
through the statement's match state, so RUNNING and FINAL differ only in
how far a reference may look.

## Keys

The INTEGER primary key keeps its hash map from key to row slot, which
point reads, joins, generated keys and upserts use directly. Every other
key, a composite or non-integer primary key included, is a UNIQUE map
from the key's cells to the row slot, kept in step with the rows by the
same staging that writes them; the primary key is one of those maps with
a flag, and its columns are NOT NULL, so NULL keys never reach it.

## Periods

A table's application-time period is a name and two column numbers
(`period_name`, `period_start`, `period_end`). Its start < end rule is a
CHECK compiled from text at prepare time, like stored CHECKs. A period
name is resolved only as a period predicate operand: the parser turns it
into the two columns with `period_part` set, and binding maps them to
the table's columns by name, alias and join. A WITHOUT OVERLAPS key is a
UNIQUE entry flagged `overlaps` with no map: a statement that inserts or
updates rows of a table with such keys is journaled, and when it is done
`db_check_overlaps` chains the written rows by key and makes one pass
over the table, so the cost is one scan per statement and key.

A system-versioned table keeps its current rows, so its keys, indexes
and plans are those of any table; the versions UPDATE and DELETE replace
are rows of a hidden history table, written from the statement's journal
once its constraints hold. FOR SYSTEM_TIME reads the table and its
history as one derived table and keeps the versions its bounds select.

UPDATE and DELETE FOR PORTION OF are ordinary changes with a filter on
the period and, for UPDATE, narrowed periods. What lies outside the bounds
is inserted after the change, in the same statement, as one more journal
entry: undo, the WAL, triggers and the later constraint checks treat the
leftovers as inserted rows.

## Writes with RETURNING and CHECK

A write stages its rows first. CHECK programs, compiled from the table's
stored sources when the statement is prepared, run on every proposed row;
RETURNING projections run on every written row and their cells are copied
into rows the statement owns. Only then is the change published, so a
failure in either leaves the table and journal unchanged. The statement
then behaves like a query whose rows are those copies.

## Data change delta tables

A query with `OLD | NEW | FINAL TABLE (data change)` owns the change as a
child statement that returns all its columns, materialized like any
derived table when the query executes, so every other FROM item and
subquery reads the tables afterwards. Because the query must not fail
after its change is kept, the query runs to the end at execution, in a
transaction of its own in autocommit, and its rows are copied into the
statement; any error undoes to the mark taken before the change, and the
caller fetches the copies. FINAL TABLE remembers the identifiers of the
rows the change returned and, once its AFTER triggers and referential
actions have run, compares them with the table.

## Sequences

A sequence hands out values outside transactions: ROLLBACK does not return
them. A live database therefore logs a reservation, 32 steps ahead, as a
WAL segment of its own before a value passes the previous reservation, and
every image of the catalog records at least the reservation. Recovery may
skip values but never repeats one; a clean close logs the exact position.

## Ordered aggregates and LATERAL

LISTAGG and the ordered-set functions need a whole group in a defined
order, so they buffer it: each group appends its inputs to a sort run that
spills under the sort memory limit, and the result is computed when the
group finishes. Queries with such aggregates fold groups one at a time
(sorted input or a single global group) instead of hashing them. A
hypothetical set function sorts its group's keys too, appends the row of
its direct arguments with ordinal -1 (first among its peers) when the
group finishes, and counts the rows before it, their distinct keys and
its peers.

A LATERAL derived table is a correlated query in the FROM list. Its outer
references are evaluated on the joined prefix whenever the join level is
entered, and the derived rows are rebuilt only when the values change.
The join always scans its right input, because that input changes from one
prefix to the next.

## MERGE

MERGE compiles to a statement that owns one child query: the USING source
LEFT JOIN the target on the MERGE condition. Its first column is the target
ROW_ID, NULL for an unmatched source row, and its other columns are every
WHEN condition and SET or VALUES expression, so the child uses the ordinary
join planner, subqueries and parameter routing. Execution reads the child
to the end while staging actions (new rows, before and after versions,
deletions), resets it, and only then changes the table: deletes, updates
and inserts become up to three journal entries, and any failure undoes to
the mark taken before the first. A bitmap over row slots detects a target
row changed twice.

## Ownership and errors

The database owns tables and their copied names/rows/text. The catalog stores
pointers to these tables. Bound plans retain a reference to their table.
Rolling back its CREATE detaches the table and makes those plans stale.
Finalizing the last reference releases the detached metadata.

Statements own their SQL data, AST, programs, copied bindings, and batch
buffers. Arena chunks serve the syntax/compiler objects; instruction vectors
are explicitly destroyed before the arena. All DSA containers use the same
per-database context. No engine state or error buffer is process-global.

Errors include a status, bounded message, and zero-based SQL byte offset.
Lexer and expression errors have token offsets; some catalog/constraint/API
errors use offset zero. Successful operations do not all clear the previous
error; inspect `db_last_error` after a failing status. No error path aborts
the embedding process.

The engine uses recursion only while parsing/compiling bounded expression
trees. SQL and AST limits are configurable within implementation ceilings.
Public results are views, not individually allocated cell objects. Internal
row storage is currently an array of owned row pointers; it is not an on-disk
representation and must never be serialized by copying C structs.

## Statement atomicity and read protection

An INSERT first evaluates/copies all new rows into a staging vector. A DSA
Robin Hood map detects duplicate primary keys inside that statement as well
as against the existing table. Only after validation does execution reserve
the row directory and primary index, install index entries, and append the
staged rows. Unexpected publication errors remove staged index entries.
No allocation is expected after reservations succeed.

UPDATE and DELETE stage row edits and check the final primary-key set before
publishing replacements. Undo restores old keys and row pointers in reverse
statement order. Live commits encode only the transaction's changed rows and
schema into new pages, then sync the DSA WAL once for the SQL commit.
[Live storage and recovery](live-storage.md)

Read cursors hold a database-level read guard, including while the caller
owns a returned batch. Writes return BUSY until all guards are released.
This keeps borrowed text views stable without pretending that single-threaded
C89 code has an implemented concurrent reclamation protocol. The API requires
external serialization even for separate statements on the same database.

## C89 and future platforms

- SQL INTEGER is signed 32-bit, carried by a C `long`. The build explicitly
  requires `long` to cover -2147483648 through 2147483647; historic 32-bit
  sign-magnitude/ones'-complement hosts do not meet that requirement.
  Arithmetic checks preserve the SQL range on wider hosts too.
  Portable wider SQL types will require explicit representations, not an
  accidental dependency on LP64 or `long long`.
- No compiler atomics, TLS, or C11 memory-model assumptions appear in the
  engine. A future host layer must define mutex/atomic/thread/time/I/O
  contracts, with platform-specific implementations and a single-threaded
  embedded implementation. C89 alone cannot specify those capabilities.
- The source and public header compile as C89. Modern system headers used
  by upstream DSA remain an explicit dependency; a freestanding or historic
  C89 runtime is not claimed to work.
- CPU count and RAM size are runtime deployment inputs and benchmark
  metadata, not fixed architecture requirements. Performance claims still
  need the actual machine, workload, cache state, and durability settings.
- Distributed support will require versioned codecs, independently testable
  storage/transport boundaries, replication and recovery semantics. It is
  not achieved by sending process pointers, treating DSA's WAL as consensus,
  or equating local write completion with replicated commit.

## TPCAS decision

The inspected revision `b5a060552bdb7d1bdb255b19e51bf43eb34759cb` is a C11
logic parser with useful arena/AST ideas. It does not provide a complete SQL
grammar, binder, optimizer, or execution engine. Requiring it now would make
the language requirement ambiguous. It is excluded from all build outputs.

A later integration experiment should independently demonstrate: a C89
build, explicit allocation-failure behavior, bounded parsing, a SQL grammar,
and query-frontend benchmarks against this implementation. Preserve the same
typed intermediate interface so adopting it does not change storage or the
public API. No upstream sources were changed in this increment.

## Snapshot milestone

Version 0.2.0 implements the first persistent representation and pager adapter.
On open, the decoder validates the page stream, builds a fresh catalog, and
reconstructs the primary-key indexes before returning a database handle.
SELECT and INSERT continue to use resident rows. A save is a full traversal,
with two pager frames in addition to the live database. See the
[snapshot format](snapshot-format.md) for byte layout and publication order.

## Next milestones and acceptance gates

| Order | Work | Evidence required before expanding scope |
| --- | --- | --- |
| 1 (delivered) | Explicit snapshots using versioned page, row and schema codecs and the DSA pager | Golden bytes, cross-page values, fresh-process reopen, corruption rejection and atomic replacement tests |
| 2 (delivered) | DSA WAL adapter and durable single-writer transactions | Explicit commit record and flush ordering; fault injection at every write/flush boundary; recovery exposes only committed state; handle ambiguous I/O outcomes |
| 3 (delivered for CREATE) | SQL transactions, savepoints, UPDATE/DELETE, stale-plan detection for rolled-back tables | Atomic multi-statement commit/rollback, invalidation of stale prepared plans, repeatable recovery after repeated crashes |
| 4 | Manual compaction delivered in 0.7.0. Add on-demand table pages and persistent access methods | Dirty-page accounting, pin/unpin discipline, eviction invariants, warm/cold scan and point-query measurements; assess DSA pager flush behavior |
| 5 (in progress) | Join, group, DISTINCT, sort and top-N delivered in 0.4.0 | Group inputs and DISTINCT aggregates spill. Next steps include page-backed scans, secondary indexes, join reordering and statistics |
| 6 | Concurrent transactions and vector execution | Defined isolation level, conflict/visibility rules, garbage collection, stress schedules, p50/p95/p99 latency, contention and memory-reclamation tests |
| 7 | Replication and distribution | Stable storage/transport interfaces, failover correctness, consensus/commit semantics, partitions, idempotency, backup/restore and upgrade compatibility |

Performance development should first separate parse/prepare, bind/execute,
index traversal, expression evaluation, allocation, and storage costs. Use
both prepared and ad hoc queries, a defined warmup, multiple runs, equivalent
durability/isolation, and real workload distributions. The included benchmark
is only a starting check that the primary-key access path avoids a full scan.
