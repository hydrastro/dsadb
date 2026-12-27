# MDX over star schemas

dsadb answers MDX, the query language of OLAP cubes, over ordinary
tables. A cube is a definition, not a copy: it names a fact table, the
dimension tables joined to it, their hierarchies and levels, and the
measures as SQL aggregates. An MDX query is answered by SQL the engine
writes and runs over those tables, so the cells are always the current
rows, in the session's transaction, with the session's privileges.

```sql
CREATE TABLE dates (id int PRIMARY KEY, y int, q text, m int, mname text);
CREATE TABLE products (id int PRIMARY KEY, cat text, sub text, name text, brand text);
CREATE TABLE sales (date_id int, product_id int, channel text, amount decimal(10,2), qty int);

INSERT INTO dates VALUES (1, 2023, 'Q1', 1, 'Jan'), (2, 2023, 'Q1', 2, 'Feb'), (3, 2023, 'Q2', 4, 'Apr'),
                         (4, 2024, 'Q1', 1, 'Jan'), (5, 2024, 'Q2', 5, 'May');
INSERT INTO products VALUES (1, 'Bikes', 'Road', 'R100', 'Acme'), (2, 'Bikes', 'Mountain', 'M200', 'Bolt'),
                            (3, 'Gear', 'Helmets', 'H1', 'Acme'), (4, 'Gear', 'Gloves', 'G1', 'Bolt');
INSERT INTO sales VALUES (1, 1, 'web', 100.00, 1), (1, 2, 'store', 250.50, 2), (2, 3, 'web', 30.00, 3),
                         (3, 1, 'store', 120.00, 1), (4, 4, 'web', 15.25, 5), (5, 2, 'web', 300.00, 1),
                         (5, 3, 'store', 45.00, 2);

CREATE CUBE sales_cube ON sales (
    DIMENSION time FROM dates KEY date_id REFERENCES id
        LEVELS (y AS year, q AS quarter, m AS month CAPTION mname ORDER BY m),
    DIMENSION product FROM products KEY product_id REFERENCES id
        HIERARCHY category LEVELS (cat AS category, sub AS subcategory, name)
        HIERARCHY brand LEVELS (brand),
    DIMENSION channel LEVELS (channel),
    MEASURE revenue AS SUM(amount),
    MEASURE units AS SUM(qty),
    MEASURE orders AS COUNT(*),
    MEASURE avg_price AS AVG(amount),
    MEASURE channels AS COUNT(DISTINCT channel)
);
```

```
SELECT {[Measures].[revenue], [Measures].[units]} ON COLUMNS,
       NON EMPTY [time].[year].Members * [product].[category].[category].Members ON ROWS
FROM [sales_cube]
WHERE [channel].[web];
```

```
time.year | product.category.category | revenue | units
----------+---------------------------+---------+------
2023      | Bikes                     |  100.00 |     1
2023      | Gear                      |   30.00 |     3
2024      | Bikes                     |  300.00 |     1
2024      | Gear                      |   15.25 |     5
```

MDX is read in either language of a session. In SQL's, a `SELECT` with
`ON COLUMNS` (or `ON ROWS`, `ON 0`, `AXIS(n)`...) before its `FROM`, a
`SELECT NON EMPTY`, `SELECT {`, `SELECT FROM [cube]`, `WITH MEMBER`
or `WITH SET` followed by a name, and `DRILLTHROUGH` are MDX; everything
else stays SQL.
After `SET language = mdx` every `SELECT` and `WITH` is MDX (a bare cube
name works in `FROM`, and `SELECT FROM sales_cube` is the cube's total),
while other statements (`CREATE CUBE`, `INSERT`, `SET`...) stay SQL. The
shell, the server's PostgreSQL protocol, the Python module and the C
library all take MDX.

## Cubes

```
CREATE [OR REPLACE] CUBE [IF NOT EXISTS] name ON fact_table (
    DIMENSION name [FROM table KEY fact_column REFERENCES dimension_column]
        LEVELS (level, ...)                       -- one hierarchy, named as the dimension
      | HIERARCHY name LEVELS (level, ...) [HIERARCHY name LEVELS (...)]...
    , ...
    , MEASURE name AS aggregate
    , ...
    [, CALCULATED MEASURE name AS 'mdx expression' [SOLVE_ORDER n]]...
    [, AGGREGATE name (dimension[.hierarchy].level, ...)]...
)
level := expression [AS name] [CAPTION expression] [ORDER BY expression] [TYPE type]
type  := YEARS | HALF_YEARS | QUARTERS | MONTHS | WEEKS | DAYS | HOURS | MINUTES | SECONDS
DROP CUBE [IF EXISTS] name [, name]...
```

- **Dimensions.** `FROM table KEY fact_column REFERENCES column` joins
  a dimension table on its key; `KEY (a, b) REFERENCES (x, y)` joins on
  several columns. A dimension without `FROM` is degenerate: its levels
  are columns of the fact table itself.
- **Levels** are SQL expressions over the dimension's table (or the
  fact's), from the coarsest down: `EXTRACT(YEAR FROM day) AS year` is a
  level as much as a column is. A member is a path of level values
  (2024, then Q1, then 3): names need only be unique among siblings.
  `CAPTION` gives the members' names (a month number shown as its name);
  `ORDER BY` orders siblings (otherwise by their keys, NULL last). A NULL
  level value is a member named `#null`. `TYPE` marks a time level, as
  Analysis Services' level types do: the types of one hierarchy go from
  `YEARS` down to `SECONDS`, each once, and `Ytd`, `Qtd`, `Mtd` and `Wtd`
  find their levels by them.
- **Measures** are SQL aggregates over the fact's columns: `SUM(amount)`,
  `COUNT(*)`, `COUNT(DISTINCT customer)`, `AVG(price)`,
  `SUM(amount) / NULLIF(SUM(qty), 0)`, `COUNT(*) FILTER (WHERE amount >
  100)`, any aggregate SQL computes. The first measure is the default.
- **Calculated measures** belong to the cube: every query has them, as
  if each began with `WITH MEMBER [Measures].[name] AS ...`, and
  `[Measures].AllMembers` lists them after the stored measures
  (`[Measures].Members` does not). A query's own member of the same name
  takes the cube's place. Their formulas are parsed at `CREATE CUBE`; the
  names in them are resolved when a query uses them.

  ```sql
  CREATE CUBE shop ON sales (
      DIMENSION channel LEVELS (channel),
      MEASURE revenue AS SUM(amount),
      MEASURE units AS SUM(qty),
      CALCULATED MEASURE price AS '[Measures].[revenue] / [Measures].[units]',
      CALCULATED MEASURE share AS '[Measures].[revenue] / ([Measures].[revenue], [channel].[All])'
  );
  SELECT {[Measures].[revenue], [Measures].[price], [Measures].[share]} ON 0,
         [channel].[channel].[channel].Members ON 1
  FROM shop;
  ```

  ```
  channel.channel | revenue | price  | share
  ----------------+---------+--------+-------------------
  store           |  415.50 |   83.1 | 0.4827185593958757
  web             |  445.25 | 44.525 | 0.5172814406041243
  ```
- **Aggregates** are the cube's facts grouped by some of its levels,
  kept by every change as an [incremental materialized
  view](sql.md#incremental-materialized-views). See
  [Aggregates](#aggregates).
- **Checks.** `CREATE CUBE` runs a query that reads every column the cube
  names, with no rows, so a misspelt column, a measure that is not an
  aggregate or a table the session cannot read fails then.
- **Names** follow SQL's identifiers (unquoted names are folded to lower
  case); MDX matches them without regard to ASCII case. Dimension,
  hierarchy, level and measure names must be distinct where MDX would
  confuse them, and no dimension is called `Measures`.
- **The catalog.** A cube is kept as the canonical text of its
  `CREATE CUBE` in a hidden table, journaled like any row: the log,
  snapshots and replicas carry it, dumps make it again, and
  `dsadb_cubes` lists each cube's owner, fact table, dimensions,
  hierarchies, levels, measures and definition. Its owner (or the
  database owner) drops or replaces it. A cube names its tables, as a
  view would, and reads whatever tables have those names when it runs.
- **Privileges.** Every query of a cube runs with the session's own
  privileges: reading a cube is reading its tables.

## Aggregates

```sql
CREATE CUBE shop ON sales (
    DIMENSION place FROM shops KEY shop REFERENCES id LEVELS (region, city),
    DIMENSION time LEVELS (EXTRACT(YEAR FROM day) AS year, EXTRACT(MONTH FROM day) AS month),
    MEASURE revenue AS SUM(amount), MEASURE orders AS COUNT(*), MEASURE top AS MAX(amount),
    AGGREGATE by_region (place.region, time.year),
    AGGREGATE by_month (time.month)
);
```

An aggregate groups the facts by the levels it names, and by the
coarser levels of their hierarchies (`time.month` keeps the year too),
with every measure that rolls up (`SUM`, `COUNT`, `MIN` and `MAX` of the
facts). It is the incremental materialized view `cube$aggregate` in the
public schema (`"shop$by_region"`), made by `CREATE CUBE` and dropped by
`DROP CUBE`, so every statement that changes the facts or a dimension's
table keeps it, from the rows it changed.

A query's cells are read from an aggregate when one holds them: it keeps
every level their axes, slicer, subselects and aggregate members read;
it joins the same dimension tables (rolling up over a dimension the
facts are not joined to keeps the facts it has no row for, which an
aggregate that joins it has dropped); every measure the cells want rolls
up; and it is current. The one with the fewest levels is read, and its
groups combine (`SUM` of sums and counts, `MIN` of minimums, `MAX` of
maximums) where the facts' query would have aggregated the facts.
Otherwise, and for a session that may not read the aggregate's view,
the cells come from the facts as before: the answers are the same
either way, and `EXPLAIN` shows which one each query read.

- Levels are named `dimension.level`, or `dimension.hierarchy.level`
  when the dimension has several hierarchies; one level a hierarchy.
- The view joins the dimension tables directly (as an incremental view
  must), so its levels and measures read their columns unqualified: a
  column name both a fact and a dimension table have makes `CREATE
  CUBE` fail as ambiguous.
- With `incremental_maintenance = commit`, a transaction that changed
  data reads the facts until it commits.
- A dump makes the views with the cube; restoring the rows keeps them.

## Session members and sets

```
CREATE [SESSION] [CALCULATED] MEMBER [cube].[Measures].[name] AS 'formula' [, SOLVE_ORDER = n]
CREATE [SESSION] [CALCULATED] MEMBER [cube].[dimension]...[name] AS 'formula'
CREATE [SESSION] SET [cube].[name] AS 'set'
DROP [SESSION] MEMBER [cube].[...].[name]
DROP [SESSION] SET [cube].[name]
```

A session's own calculated members and named sets of a cube, as
Analysis Services' session `CREATE MEMBER` and `CREATE SET` make them:
every query of the cube in the session has them, as if it began with
`WITH MEMBER` or `WITH SET`, after the cube's calculated measures. A
query's own `WITH` of the same name hides one. They last until `DROP`
or the end of the session, are seen by no other session (each
connection of the server has its own), are kept nowhere, and are not
undone by `ROLLBACK`. The formula is parsed at `CREATE` and its names are
resolved by each query; the cube must exist, a member's first name must
be `Measures` or one of the cube's dimensions, and a measure cannot take
the name of one the cube has. Creating a name the session already has
is an error (42710): drop it first. The statements are read in SQL and
in MDX sessions alike, and answer `CREATE MEMBER`, `CREATE SET`, `DROP
MEMBER` or `DROP SET`.

## Queries

```
[EXPLAIN]
[DRILLTHROUGH [MAXROWS n] [FIRSTROWSET n]]
[WITH MEMBER name AS expression [, SOLVE_ORDER = n] [, FORMAT_STRING = '...' ...]
      SET name AS set ...]
SELECT [[NON EMPTY] set [DIMENSION PROPERTIES ...] ON axis, ...]
FROM cube
[WHERE tuple | set]
[CELL PROPERTIES ...]
[RETURN column, ...]                              -- DRILLTHROUGH only
```

Axes are `COLUMNS`, `ROWS`, `PAGES`, `SECTIONS`, `CHAPTERS`, `AXIS(n)`
or `n`, numbered from 0 without gaps. A hierarchy appears on one axis or
in the `WHERE`, not both. A formula may also be written as a string, as
older MDX writes it (`AS '[Measures].[a] * 2'`).

### Names

- `[time]` is a dimension, `[product].[brand]` a hierarchy of it (a
  dimension stands for its first hierarchy), `[time].[time].[year]` or
  `[time].[year]` a level, `[time].[2024].[Q1]` a member, `[time].[All]`
  the hierarchy's All member.
- A name after a hierarchy is a level, the All member, a calculated
  member, or a member of the first level; failing those, the first
  member of a deeper level with that name. `&[key]` finds a member by its
  key: `[time].[2023].[Q1].&[1]`.
- `[Measures].[revenue]` is a measure; `[Measures].Members` lists them.
- A word that names nothing (`DESC`, `LEAVES`, `EXCLUDEEMPTY`) is a flag
  to the function it is passed to.
- `object.Name` calls a property, `object.Name(...)` a method;
  `object.[name]` is always a name. `Children` and `Members` are thus
  `[x].Children`, while a member called Children is `[x].[Children]`.

### Functions

| Kind | Functions |
| --- | --- |
| Members | `Members`, `AllMembers`, `Children`, `Parent`, `CurrentMember`, `DefaultMember`, `FirstChild`, `LastChild`, `FirstSibling`, `LastSibling`, `Siblings`, `PrevMember`, `NextMember`, `Lag`, `Lead`, `Ancestor`, `Ancestors`, `Ascendants`, `Descendants` (with `SELF`, `AFTER`, `BEFORE`, `BEFORE_AND_AFTER`, `SELF_AND_AFTER`, `SELF_AND_BEFORE`, `SELF_BEFORE_AFTER`, `LEAVES`), `Cousin`, `Item`, `DataMember`, `StrToMember`, `LinkMember`, `ValidMeasure`, `Root`, `m1 : m2` ranges (open with `NULL`) |
| Periods | `ParallelPeriod`, `OpeningPeriod`, `ClosingPeriod`, `PeriodsToDate`, `LastPeriods`, `Ytd`, `Qtd`, `Mtd`, `Wtd` (to date within the level of type `YEARS`, `QUARTERS`, `MONTHS` or `WEEKS`; with no argument, of the current member of the first hierarchy that has one; `Ytd` on a hierarchy without types uses its first level) |
| Sets | `{...}`, `CrossJoin` and `*`, `NonEmptyCrossJoin`, `Union` and `+`, `Except` and `-`, `Intersect` (each with `ALL`), `Distinct`, `Hierarchize` (`POST`), `Order` (`ASC`, `DESC`, `BASC`, `BDESC`), `TopCount`, `BottomCount`, `TopSum`, `BottomSum`, `TopPercent`, `BottomPercent`, `Filter`, `Head`, `Tail`, `Subset`, `NonEmpty`, `Generate` (of sets, or of strings with a delimiter), `Extract`, `DrilldownLevel`, `DrilldownLevelTop`, `DrilldownLevelBottom`, `DrilldownMember`, `DrilldownMemberTop`, `DrilldownMemberBottom` (`RECURSIVE`), `DrillupLevel`, `DrillupMember`, `ToggleDrillState`, `Exists`, `Leaves`, `Unorder`, `AddCalculatedMembers`, `StripCalculatedMembers`, `StrToSet`, `NameToSet`, `StrToTuple`, `Current`, `CurrentOrdinal` |
| Values | `Sum`, `Avg`, `Min`, `Max`, `Median`, `Var`, `VarP`, `Stdev`, `StdevP`, `Aggregate`, `Count` (`INCLUDEEMPTY`, `EXCLUDEEMPTY`), `DistinctCount`, `Rank`, `Correlation`, `Covariance`, `CovarianceN`, `LinRegSlope`, `LinRegIntercept`, `LinRegR2`, `LinRegVariance`, `LinRegPoint`, `IIf`, `CASE`, `IsEmpty`, `CoalesceEmpty`, `IsLeaf`, `IsAncestor`, `IsSibling`, `IsGeneration`, `Value`, `StrToValue`, `Error` |
| Metadata | `Name`, `Caption`, `UniqueName` (`MemberToStr`), `UserName`, `Key`, `MemberValue`, `Properties` (`KEY`, `NAME`, `CAPTION`, `UNIQUE_NAME`, `MEMBER_VALUE`, `LEVEL_NUMBER`, `CHILDREN_CARDINALITY`), `Level`, `Levels`, `Hierarchy`, `Dimension`, `Ordinal`, `SetToStr`, `TupleToStr` |
| Strings and numbers | `Len`, `Left`, `Right`, `Mid`, `UCase`, `LCase`, `Trim`, `InStr`, `CStr`, `CDbl`, `CInt`, `Abs`, `Round`, `Int`, `Sqrt`, `Power`, `Exp`, `Ln` |
| Operators | `+ - * /`, `\|\|`, `= <> < > <= >=`, `AND`, `OR`, `XOR`, `NOT`, `IS` (`IS NULL`, member identity) |

These follow Analysis Services where it says what they do:

- **Regressions.** `Correlation`, `Covariance` (over n), `CovarianceN`
  (over n - 1) and the `LinReg` functions take a set, a y expression and
  an x expression; without the x, the cells' values in the query's
  context are the xs (a set of tuples with a measure gives them). A
  point counts when both its values are numbers, so empty cells and text
  are left out and zeros are kept. `LinRegSlope` and `LinRegIntercept`
  are the least-squares line's, `LinRegR2` its coefficient of
  determination, `LinRegVariance` its residuals' squares over n - 2, and
  `LinRegPoint(x, ...)` the line's y at x. Where a value is undefined
  (no points, or all xs equal), it is empty.
- **The drills.** `DrilldownLevelTop` and `DrilldownLevelBottom`
  (`set, count [, level [, value]]`) drill as `DrilldownLevel` does,
  keeping each member's highest (lowest) `count` children by the value
  (or the cells' values), in that order; `DrilldownMemberTop` and
  `DrilldownMemberBottom` (`set1, set2, count [, value [, , RECURSIVE]]`)
  do the same as `DrilldownMember`, and `RECURSIVE` drills a drilled
  child that is in the second set too, at any depth. `DrillupLevel`
  keeps the members at or above the level (the set itself when none is
  at it), or without a level those above the set's lowest.
  `DrillupMember` drops the descendants that immediately follow a member
  of the second set; `ToggleDrillState` drills such a member up when a
  descendant follows it and down otherwise. A member is drilled in its
  hierarchy's place in each tuple.
- **Exists** (`set1 [, set2 [, measure group]]`) keeps set1's tuples
  that exist with some tuple of set2: with a measure group (any name: a
  cube has one), a fact row under both, whatever its measures hold;
  without, a row of each dimension the two sets share (a hierarchy of
  another dimension asks nothing). With no set2, the tuples that have
  facts.
- `DistinctCount` counts the set's distinct tuples whose cells are not
  empty; `Leaves` a hierarchy's (or a member's) members without
  children; `Root` the All members of a dimension or of every one;
  `LinkMember` the member of another hierarchy with the same keys at each
  level; `ValidMeasure` the tuple's value (a cube has one fact table);
  `Unorder` the set as it is; `NameToSet` the set of the member named;
  `UserName` the session's user; `Error([text])` stops the query with
  the text.

### What a cell is

- **A cell** is the value at a tuple: one member of every hierarchy,
  the ones the axes and the `WHERE` give, and each other hierarchy's
  default (its All member; the first measure for `Measures`). A member or
  a tuple used as a value stands for its cell; a hierarchy used as a
  member stands for its current member.
- **Base cells** are the measures' aggregates over the fact rows under
  every member of the tuple. A tuple without fact rows is empty, for
  `COUNT(*)` as for `SUM`; a dimension's join applies only to cells that
  constrain the dimension, so a fact whose key matches no row of it
  counts in its All member and nowhere below.
- **Calculated members** compute their cells. When a tuple holds several,
  the one with the highest `SOLVE_ORDER` is computed first (it is the
  outermost formula), and of equal ones the one defined later.
- **Aggregate** of real members reads their cells as one slice: each
  fact row once, by the measure's own aggregate, so `Aggregate` of
  `COUNT(DISTINCT ...)` or `AVG` is the distinct count or average over
  the slice, overlapping members count a row once, and a calculated
  measure is computed over the slice. Over calculated members, the
  values are combined by the measure's rollup: `SUM` and `COUNT` add,
  `MIN` and `MAX` take theirs; other measures refuse. A `WHERE` set of
  several tuples is their aggregate.
- **Empty values.** In `+ - * /` an empty value is 0 beside a value, and
  two empty values make an empty one; in comparisons it is 0 or the
  empty string beside the other operand, and sorts just before them. A
  division by zero is empty (there is no infinity). `Sum`, `Avg`, `Min`,
  `Max` and the other statistics skip empty values.
- **Numbers** stay exact while they can: integers add, subtract and
  multiply as integers, and decimals as decimals; a division, or an
  overflow, gives a double.

### Subselects

```
SELECT [Measures].[revenue] ON 0, [time].Members ON 1
FROM (SELECT {[time].[2023].[Q1]} ON 0 FROM sales_cube);
```

```
time.year | time.quarter | time.month | revenue
----------+--------------+------------+--------
          |              |            |  380.50
2023      |              |            |  380.50
2023      | Q1           |            |  380.50
2023      | Q1           | Jan        |  350.50
2023      | Q1           | Feb        |   30.00
```

`FROM (SELECT axes FROM cube [WHERE slicer])` reads the cube in a
smaller space, as Analysis Services' subselects do. The members the
subselect's axes hold (the tuples `NON EMPTY` keeps) are the space of
their hierarchies: facts outside it are gone from every cell, so the
`All` member and every parent total only what the space holds ("visual
totals"), and the members of those dimensions outside it are gone too,
from every hierarchy of the dimension (the brands of a subselected
category alone remain), while other dimensions keep all their members.
A hierarchy's `All` in a subselect leaves it whole. Subselects nest: the
inner one's space holds while the outer one is read, and the query reads
the members inside every one of them. A subselect's own `WHERE` is the
context of its axes only (which members `NON EMPTY` keeps); unlike the
outer `WHERE`, a subselect fixes no current member. Its axes hold the
cube's own members: a calculated member is refused. `DRILLTHROUGH`
reads a subselect's space as well.

### NON EMPTY

`NON EMPTY` on an axis drops its tuples whose cells are all empty. On
the last axis, a crossjoin of at least `mdx_crossjoin_pruning` tuples
(1024 by default) is first narrowed by one SQL query for the tuples that
have fact rows under the `WHERE`: a customer-by-product crossjoin of a
million tuples reads the few thousand that sold, not a million cells.
This holds when no calculated member is on the other axes or in the
`WHERE` (one could give a cell a value without facts), and `NON EMPTY`
still checks every cell that is left.

## The result

An MDX result is one table, flattened the way OLE DB for OLAP flattens
a cell set:

- **Rows** are the tuples of the axes after the first (pages outside
  rows), in their order.
- **Header columns** name each row hierarchy's levels, from the top down
  to the deepest member shown: `time.year`, `time.quarter`,
  `product.category.subcategory` (a hierarchy other than its dimension's
  first, or named otherwise, adds its name), `measures` for measures. A
  member fills its own level and its ancestors' with their captions,
  typed (a year stays an integer), and leaves deeper levels NULL; an All
  member leaves them all NULL, as `GROUP BY ROLLUP` does. A column that
  mixes a calculated member's name with typed captions is text.
- **Cell columns** are the first axis's tuples, named by their members'
  captions joined by ` / ` (`2024 / revenue`), or, with
  `SET mdx_column_names = unique`, by the tuple as MDX writes it
  (`([time].[2024], [Measures].[revenue])`). Without axes there is one
  row and one column, named after the measure.
- **Types.** A cell column is `bigint` when its values are integers,
  `decimal` when they are exact, `double precision` when any is a
  double, `text` when any is a string, `boolean` when all are; empty
  cells are NULL.

A cell set's columns are known only once the query runs, so a client
that describes a statement before running it (PostgreSQL's Describe)
gets the columns of a run made for the purpose; `db_describes_late()`
tells a C program the same. A prepared MDX statement prepares again
after any DDL, a cube's included.

## DRILLTHROUGH

`DRILLTHROUGH` before a query of one cell returns the fact rows under
that cell instead of its value: every axis holds at most one tuple, and
the axes' and the `WHERE`'s members (sets of several tuples included)
select the rows. Without `RETURN` the rows are the fact table's columns:

```
DRILLTHROUGH SELECT FROM sales_cube WHERE ([time].[2024], [channel].[web]);

date_id | product_id | channel | amount | qty
--------+------------+---------+--------+----
4       | 4          | web     |  15.25 |   5
5       | 2          | web     | 300.00 |   1
```

`RETURN` names the columns: a level gives its captions (`Caption(level)`
and `Name(level)` say the same, `Key(level)` gives its keys), a
hierarchy or dimension its finest level, and a measure the column it
aggregates (`x` of `SUM(x)`, `MIN`, `MAX`, `AVG` or `COUNT(x)`, and 1 for
`COUNT(*)`). A dimension only `RETURN` reads is joined so that facts
without a row in it stay, with NULLs.

```
DRILLTHROUGH MAXROWS 100
SELECT [Measures].[units] ON 0, [product].[category].[Gear] ON 1 FROM sales_cube
WHERE [time].[2023]
RETURN [time].[month], Key([time].[month]), [product].[name], [Measures].[units], [Measures].[orders];

time.month | key(time.month) | product.category.name | units | orders
-----------+-----------------+-----------------------+-------+-------
Feb        | 2               | H1                    |     3 |      1
```

`MAXROWS n` keeps at most n rows (0 keeps them all); `FIRSTROWSET` is read
and changes nothing, as there is one rowset. A cell of a calculated member
has no rows of its own and is refused; the measure of the cell does not
change which rows it has, so a calculated measure is fine. `EXPLAIN
DRILLTHROUGH` shows the SQL instead of running it.

## EXPLAIN

`EXPLAIN` before an MDX query runs it and returns, a line each, how many
passes and SQL queries it took and how many cells it read, then each SQL
query: the members it loaded and the cells each pass read.

```
EXPLAIN SELECT [Measures].[revenue] ON 0, [time].[year].Members ON 1 FROM sales_cube;
MDX: 2 passes, 2 SQL queries, 2 cells read
members of [time].[time]: SELECT DISTINCT (y), (q), (m), (mname), (m) FROM "dates"
cells (pass 1): SELECT "mdx$d1"."mdx$h1l1", (SUM(amount)) FROM "sales" AS "mdx$f" JOIN (...) ... GROUP BY ...
```

## How a query runs

1. The cube's definition is read when the statement is prepared, and
   every name the query gives is resolved against it when it first runs.
2. A hierarchy's members are loaded when the query first names one: one
   `SELECT DISTINCT` of its levels over its table, sorted by `ORDER BY`
   and key into a tree whose levels are arrays in hierarchy order.
3. The query is evaluated in passes. Each pass computes the named sets,
   the axes and every cell from what is known; a base cell not yet read
   is noted and counts as empty. Between passes the noted cells are read,
   grouped by shape (each hierarchy's depth, or its aggregate), one SQL
   query a shape, of an [aggregate](#aggregates) when one holds it: a hierarchy whose cells share one member becomes an
   equality in `WHERE`, the others are grouped by (narrowed to the first
   level's keys they name, when few), and an aggregate's members become
   an `IN` list of their keys (or an `OR` of their key paths). A coarser
   shape whose measures add up (`SUM`, `COUNT`, `MIN`, `MAX`) is not read
   at all when a finer one is: its cells are rolled up from the finer
   query's rows, so `[time].Members` reads months, quarters and years in
   one `GROUP BY`. (Rolling up to a dimension table's All member would
   lose the facts that match no row of it, so the All cell is read on
   its own.) A pass that meets no unread cell is the answer. Sets that
   depend on values (`TopCount`, `Filter`, `Order`) take a pass more;
   most queries take two.
4. A shape no aggregate holds, over a fact table of at least
   `mdx_key_grouping` rows (10,000) with [column
   mirrors](performance.md#column-mirrors-aggregates-a-column-at-a-time)
   on, is read from the facts grouped by their dimensions' keys alone:
   one table, which the mirrors answer a column at a time. Each
   dimension's rows are read once a query, key to members, and each
   group of keys maps to its members, passes the shape's conditions,
   subselects and aggregate members in memory, and rolls up to its
   cells. It needs every hierarchy the shape reads to be a dimension
   table's with a single integer key no two of its rows share, or,
   beside one, a degenerate dimension's, whose levels (expressions over
   the facts' own columns, `EXTRACT(YEAR FROM day)` among them) are
   grouped by their values in the same query and map to members as keys
   do; measures that roll up; and at most 65,536 key combinations;
   otherwise the joins run (a degenerate dimension alone has no join to
   spare, and its conditions go into the facts' `WHERE`). Keys meet by
   value, as the join's equality has them:
   INTEGER, SMALLINT and BIGINT keys on either side, mixed widths and
   signs included; a dimension or fact key of another type (DECIMAL,
   DOUBLE PRECISION, text) sends the shape to the join before any cell
   is counted. On a million facts and a thousand shops, revenue and
   orders by region took 9 ms this way and 110 ms through the join, and
   by region and a degenerate channel 64 ms rather than 163.
5. The last pass's axes and cells become the rows.

The SQL these passes run is the work: a query by year costs what the
equivalent `GROUP BY` over the join costs, and the MDX around it is a
few percent.

## Settings

| Setting | Values | Meaning |
| --- | --- | --- |
| `language` | `sql`, `cql`, `mdx` | `mdx` reads every `SELECT` and `WITH` as MDX |
| `mdx_column_names` | `caption`, `unique` | how cell columns are named |
| `mdx_crossjoin_pruning` | 0 and up (1024) | the crossjoin size from which a last NON EMPTY axis reads its tuples with facts first; 0 never |
| `mdx_key_grouping` | 0 and up (10000) | the fact rows from which cells are read grouped by the dimensions' keys; 0 never |

## Not supported

`$system` schema rowsets (`dsadb_cubes` lists the cubes), `FORMAT_STRING`
and cell properties in the result (they are read and ignored),
writeback, XMLA, `VisualTotals`, `RollupChildren`, `LookupCube`, the
calculation passes' functions, the `EXISTING` operator, `Axis` and the
KPI functions. `Error` stops the query rather than making one cell an
error.

## Tests

`tests/mdx.py` checks the functions on a small star schema against
answers worked by hand; `CREATE CUBE` and `DROP CUBE` with their errors,
ownership and privileges, dumps and reopened directories; the cubes'
calculated measures and `DRILLTHROUGH`; session members and sets, their
errors, and that another session does not see them; subselects, nested,
with `NON EMPTY` and under `DRILLTHROUGH`; MDX over
PostgreSQL's protocol (simple and extended queries, a statement described
before it runs, column names and types, errors and their positions); and
random star schemas (dangling and NULL keys, NULL measures, captions and
orderings, a degenerate dimension) with random queries (levels, children,
lists, descendants and their flags, ranges, set operations, `Head` and
`Tail`, `Hierarchize`, `TopCount`, `Filter`, `Order`, crossjoins under
`NON EMPTY` with pruning on and off, calculated measures, `Lag`,
`Aggregate` members, a cube's calculated measure, the drills up and down
with their `Top`, `Bottom` and `RECURSIVE` kinds, `ToggleDrillState`,
`Exists` with and without a measure group, `Leaves`, the regressions and
`DistinctCount` over another hierarchy's level, and slicers of members
and sets), `Ytd` and `Mtd` by level type in each model's own month order,
random subselects of members at any depth read through any hierarchy,
and random `DRILLTHROUGH`s of one cell with random `RETURN`
columns and `MAXROWS`, answered by a model in Python that reads the rows
itself.
