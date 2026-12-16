# Weakly connected components

Use [the Python example](../examples/graph_components.py) to group vertices
that can reach each other when edge direction is ignored. For example, a
supplier and customer connected by a one-way sale belong to the same group.
Use [directed paths](graph-paths.md) for questions about who can reach whom.

```python
import dsadb
from examples.graph_paths import DDL
from examples.graph_components import weakly_connected_components

with dsadb.connect() as db:
    for sql in DDL:
        db.execute(sql)
    db.execute("INSERT INTO graph_vertex VALUES (-3,'A'),(0,'B'),(7,'C'),(12,'D')")
    db.execute("""INSERT INTO graph_edge VALUES
        (1,0,-3,'rail',4),(2,0,7,'bus',3),(3,7,99,'rail',6),(4,99,12,'rail',5)""")
    assert weakly_connected_components(db) == [(-3,-3),(0,-3),(7,-3),(12,12)]
    assert weakly_connected_components(db, edge_tag="rail", min_weight=4) == [
        (-3,-3),(0,-3),(7,7),(12,12)]
```

Each visible vertex appears once, paired with the smallest signed vertex ID
in its component. Results are sorted by vertex ID. Vertex 99 is missing, so
the two incident edges cannot connect 7 and 12. An isolated vertex labels
itself. Loops, reversed edges and parallel edges leave membership unchanged.
Labels describe **this read view only**. A deletion, merge or policy change
can change the minimum, so avoid using the label as a durable identity.

## Read and memory contract

The helper executes the native path helper's four-column projection once,
binding the optional edge tag and inclusive minimum weight. A NULL property
fails its corresponding active filter. The caller owns the connection,
transaction, role and snapshot. SQL errors propagate. Each call rebuilds
its own sets. A pinned reader continues to see its earlier graph after a
writer commits.

For custom schemas, pass the rows of one parameterized SELECT to
`component_labels(rows)`. Each row is `(kind, id, src, dst)`. Kind 0
introduces a vertex and ignores its endpoint fields. Kind 1 introduces an
edge. IDs are unique per kind. IDs and edge endpoints must be non-NULL
signed 32-bit integers. Malformed rows or duplicate IDs raise `ValueError`.
Point both branches of the projection at tables or views the caller may
read. Only vertex rows create vertices.

The implementation uses union by size and path compression. It delays
edges whose endpoints have yet to appear, then drops those still missing
an endpoint. Sorted output assigns each group its minimum even if union
order changes. For V visible vertices and E projected edges, expected
Python work is O((V + E) α(V) + V log V), assuming average constant-time
hash operations. Here α is the inverse Ackermann function. Memory is
O(V + E), including duplicate-edge detection and any delayed pairs.

DSADB materializes the SELECT result in Python. Its engine memory limit
covers the SQL work, while the returned rows, Python sets, dictionaries
and output require additional process memory. SQLite can provide a cursor.
Choose a smaller projection if the full result cannot fit. This example
adds no native operator, persistent index or background worker.

## Run from the repository root

```sh
python3 examples/graph_components.py
python3 tests/graph_components.py
make python
PYTHONPATH=build/python python3 examples/graph_components.py --engine dsadb
python3 tests/graph_components.py build/python/dsadb*.so
DSADB_EVICT_TORTURE=1 python3 tests/graph_components.py build/python/dsadb*.so
PYTHONPATH=build/python python3 bench/graph_components.py --vertices 4096 --repeat 7 > components.json
```

On NixOS, enter `nix develop` before the build and Python commands.
Use the extension for the running Python version. With no extension argument
the test script skips DSADB cases. The benchmark can also run with
`--engines sqlite` alone.

The tests compare against a breadth-first traversal of an independently
constructed adjacency map. The benchmark checks a closed-form answer for
chains, stars, dense clusters and isolates. Each sample times one projection,
union-find and sorted Python output. Setup, one warmup, result checks and
a separate Python allocation measurement stay outside the timer. The
reported Python peak excludes engine allocations and process overhead.
