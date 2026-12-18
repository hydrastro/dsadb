GQL: MATCH ... RETURN next to SQL, compiled into GRAPH_TABLE

The first language beside SQL in the universal-front-end plan. dsadb now
reads GQL (ISO/IEC 39075:2024) linear queries on the same connection,
API and server: [USE graph] MATCH paths [WHERE ...] RETURN [DISTINCT]
items [GROUP BY] [ORDER BY] [OFFSET | SKIP] [LIMIT], with EXPLAIN in
front. Vertices take :label or IS label, property maps of literals or ?,
and a WHERE; edges go ->, <- or either way, with {m,n} quantifiers, and
MATCH ANY [SHORTEST] takes {m,}. Several paths separated by commas join
on the variables they share. Without USE the database's only graph is
read. Missing labels are inferred from the graph's definition, RETURN of
a bare element gives its key, and result columns are named as written.

Each query is compiled at prepare time into the SQL/PGQ GRAPH_TABLE
query that answers it (src/gql.c), so both languages share graph
matching, privileges, row policies and plans. Parameters that would
change order in that query are refused rather than misbound. MATCH
chains, path variables, label expressions, $name parameters, RETURN *
and GQL data modification are not supported yet and say so.

GRAPH_TABLE now also takes a vertex alone, (c IS city WHERE ...): the
rows of the label's table, its properties bound through an edge mapping
that touches the label and revalidated like an edge pattern's.

tests/gql.py checks each form against a Python model of random graphs
with two vertex and two edge labels, result column names through the
shell, a row policy, and the errors. docs/gql.md describes the language.
