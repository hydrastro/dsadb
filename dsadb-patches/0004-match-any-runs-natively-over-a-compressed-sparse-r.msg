MATCH ANY runs natively over a compressed sparse row

The universal-architecture plan's native graph operator: MATCH ANY
(GRAPH_TABLE's and GQL's) no longer becomes a recursive SQL query. The
generated query reads, through the caller's privileges and policies, the
starts, every (source, destination) edge and every destination vertex
once, and a native source (src/graph_reach.c) searches them. Keys are
numbered densely, directly by key when compact and after dsa's radix
sort otherwise; the edges to readable vertices are laid out as a
compressed sparse row; each start is searched breadth first over
(vertex, length) states with per-search stamps, so it costs its own
reach. For {1,n} and {1,} the shortest length decides and one state per
vertex is enough.

EXPLAIN shows NATIVE BREADTH FIRST SEARCH OVER CSR. The new setting
native_graph_search (default on, DSADB_DEFAULT_NATIVE_GRAPH_SEARCH) set
off runs the recursive query as before. From one vertex of 100,000 over
300,000 edges, reaching 94,000 vertices, the search went from 573 ms to
113 ms; short searches cost about the same, reading the edges setting
the floor. The WHERE key pushdown narrows only the starts of such a
source.

tests/graph_quantified.py compares both settings with a model for every
direction, filters at either end, minimum lengths above one, bounded and
open lengths, edges to missing vertices, and vertices hidden by a row
policy.
