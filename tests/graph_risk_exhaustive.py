"""Small-graph ranking oracle. Run separately with make ... graph-risk-exhaustive."""
from itertools import permutations, product

import dsadb
from examples.graph_closures import Closures
from examples.graph_paths import DDL
from examples.graph_risk import rank_closures

VERTICES = (-2147483648, 0, 2147483647)
PAIRS = tuple(permutations(VERTICES, 2))
IDS = (-2147483648, -9, 0, 7, 8, 2147483647)
CANDIDATES = Closures(vertices=VERTICES, edges=IDS)
REQUESTS = (*VERTICES, 0, 77)
FAILURES = [("vertex", v) for v in VERTICES] + [("edge", e) for e in IDS]


def distances(edges, direction, failure=None):
    """Floyd-Warshall on a physically filtered network, ordered by cost then hops."""
    vs = [v for v in VERTICES if failure != ("vertex", v)]
    dist = {(v, v): (0, 0) for v in vs}
    for eid, a, b, weight in edges:
        if a not in vs or b not in vs or failure == ("edge", eid):
            continue
        for u, v, skip in ((a, b, "in"), (b, a, "out")):
            if direction != skip:
                dist[u, v] = min((weight, 1), dist.get((u, v), (99, 99)))
    for k in vs:
        for i in vs:
            for j in vs:
                if (i, k) in dist and (k, j) in dist:
                    a, b = dist[i, k]
                    c, d = dist[k, j]
                    dist[i, j] = min((a + c, b + d), dist.get((i, j), (99, 99)))
    return dist


def choices(dist, seeds):
    return [sorted((*dist[s, t], s) for s in seeds if (s, t) in dist)[:2] for t in REQUESTS]


def check(db, seeds, edges, direction, matrices):
    before, *after = [choices(dist, seeds) for dist in matrices]
    rows = []
    for (kind, ident), changed in zip(FAILURES, after):
        pairs = list(zip(before, changed))
        retained = [(a[0], b[0]) for a, b in pairs if a and b]
        rows.append(dict(kind=kind, id=ident, lost=sum(bool(a) and not b for a, b in pairs),
                         newly_exposed=sum(len(a) == 2 and len(b) == 1 for a, b in pairs),
                         lost_both=sum(len(a) == 2 and not b for a, b in pairs),
                         changed_source=sum(a[2] != b[2] for a, b in retained),
                         higher_cost=sum(a[0] < b[0] for a, b in retained),
                         extra_cost=sum(b[0] - a[0] for a, b in retained)))
    rows.sort(key=lambda r: (-r["lost"], -r["newly_exposed"], -r["extra_cost"],
                             -r["changed_source"], r["kind"], r["id"]))
    arcs = len(edges) * (2 if direction == "either" else 1)
    expected = dict(schema_version=1, direction=direction, max_cost=None, requested=len(REQUESTS),
                    assigned_before=sum(map(bool, before)), protected_before=sum(len(r) == 2 for r in before),
                    work=len(matrices) * (len(VERTICES) + arcs + len(seeds) + len(REQUESTS)), ranking=rows)
    got = rank_closures(db, seeds, REQUESTS, candidates=CANDIDATES, direction=direction, backend="native")
    if expected != got:
        raise AssertionError((edges, seeds, direction, expected, got))


def main():
    checks = 0
    with dsadb.connect() as db:
        for sql in DDL:
            db.execute(sql)
        db.executemany("INSERT INTO graph_vertex VALUES(?,NULL)", [(v,) for v in VERTICES])
        for weights in product((None, 0, 1), repeat=len(PAIRS)):
            edges = [(eid, a, b, w) for eid, (a, b), w in zip(IDS, PAIRS, weights) if w is not None]
            db.execute("BEGIN")
            if edges:
                db.executemany("INSERT INTO graph_edge VALUES(?,?,?,NULL,?)", edges)
            for direction in ("out", "in", "either"):
                matrices = [distances(edges, direction, failure) for failure in [None, *FAILURES]]
                for mask in range(1, 1 << len(VERTICES)):
                    seeds = [v for i, v in enumerate(VERTICES) if mask & (1 << i)]
                    check(db, seeds, edges, direction, matrices)
                    checks += 1
            db.execute("ROLLBACK")
    print(f"PASS {checks:,} rankings, {checks * len(FAILURES):,} independent failures against Floyd-Warshall")


if __name__ == "__main__":
    main()
