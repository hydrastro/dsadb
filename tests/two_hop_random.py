#!/usr/bin/env python3
"""The supplier two-hop search (tests/hybrid/reference.sql), randomized.

Each seed draws a graph of vertices and routes (parallel routes,
self-loops, and permissions on both), offers (tenants, suppliers,
regions, tokens, missing coordinates, prices, validity and system-time
windows) and trials (view and valid times, budgets, k, a hidden offer).
The ranked top-k answer is computed five ways and must agree:

  - an independent Python enumeration;
  - the relational query of reference.sql, reachability as joins of the
    permitted routes (forced relational);
  - GRAPH_TABLE's MATCH ANY within one or two hops, run by a role whose
    row policies hide the routes and vertices it may not use, with
    native_graph_search off (the recursive query);
  - the same with native_graph_search on (the native breadth-first
    search, which EXPLAIN must name);
  - the same with the build's default (the automatic choice).

A mismatch records its seed, reduces the instance (dropping trials,
offers, routes and vertices while the plans still disagree) and prints
the smallest instance as SQL, so a CI log holds a reproduction.

Usage: two_hop_random.py DSADB_MODULE.so [SEEDS] [FIRST_SEED]
"""
import importlib.util
import random
import sys

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def instance(rng):
    vertices = [(v, int(rng.random() < 0.85)) for v in range(1, rng.randint(3, 9))]
    ids = [v for v, _ in vertices]
    routes = []
    for e in range(rng.randint(3, 16)):
        a = 1 if rng.random() < 0.45 else rng.choice(ids)
        b = a if rng.random() < 0.08 else rng.choice(ids)
        routes.append((100 + e, a, b, int(rng.random() < 0.85)))
        if rng.random() < 0.15:
            routes.append((200 + e, a, b, int(rng.random() < 0.85)))  # a parallel route
    offers = []
    for pid in range(1, rng.randint(4, 24)):
        versions = rng.choice([1, 1, 2])
        change = rng.randint(8, 20)
        for version in range(versions):
            # A second version from a later system time, the first ending there.
            sfrom = 0 if version == 0 else change
            sto = change if version == 0 and versions == 2 else 99 if rng.random() < 0.8 else rng.randint(sfrom + 1, 40)
            px = None if rng.random() < 0.05 else rng.randint(-1, 11) if rng.random() < 0.2 else rng.randint(0, 10)
            py = rng.randint(-1, 11) if rng.random() < 0.2 else rng.randint(0, 10)
            offers.append((pid, 1 if rng.random() < 0.85 else 2, rng.choice(ids + [99]), rng.choice("NS"),
                           int(rng.random() < 0.92), px, py, rng.randint(-3, 3), rng.randint(-3, 3),
                           rng.randint(50, 600), rng.randint(0, 4), rng.randint(5, 12), sfrom, sto))
    trials = []
    for s in range(1, rng.randint(2, 6)):
        trials.append((s, 1, rng.randint(0, 25), rng.randint(2, 8), rng.choice([150, 300, 500, 700]),
                       rng.choice([1, 2, 3, 20]), rng.choice([0, 0, rng.randint(1, 15)])))
    # One offer per (pid, sfrom), as the key wants.
    seen, kept = set(), []
    for o in offers:
        if (o[0], o[12]) not in seen:
            seen.add((o[0], o[12]))
            kept.append(o)
    return {"vertices": vertices, "routes": routes, "offers": kept, "trials": trials}


def oracle(inst):
    permitted = {v for v, p in inst["vertices"] if p}
    edges = [(a, b) for _, a, b, p in inst["routes"] if p and a in permitted and b in permitted]
    one = {b for a, b in edges if a == 1}
    reach = one | {b for a, b in edges if a in one}
    out = []
    for s, tenant, view, valid, budget, k, hide in inst["trials"]:
        eligible = []
        for (pid, ten, supplier, region, token, px, py, vx, vy, cents, vfrom, vto, sfrom, sto) in inst["offers"]:
            if (ten != tenant or not (sfrom <= view < sto) or not (vfrom <= valid < vto) or pid == hide or
                    cents > budget or token != 1 or px is None or not 0 <= px <= 10 or not 0 <= py <= 10 or
                    supplier not in reach):
                continue
            eligible.append((vx * vx + vy * vy, pid, region, cents))
        eligible.sort()
        for pos, (d2, pid, region, cents) in enumerate(eligible[:k], 1):
            same = [e for e in eligible if e[2] == region]
            out.append((s, pos, pid, d2, cents, region, len(same), sum(e[3] for e in same)))
    return out


RELATIONAL = """WITH permitted_edges AS (
  SELECT e.src, e.dst FROM route e
  JOIN vertex a ON a.vid=e.src JOIN vertex b ON b.vid=e.dst
  WHERE a.permitted=1 AND b.permitted=1 AND e.permitted=1
), reachable AS (
  SELECT dst FROM permitted_edges WHERE src=1
  UNION ALL
  SELECT b.dst FROM permitted_edges a JOIN permitted_edges b ON a.dst=b.src WHERE a.src=1
), %s"""

GRAPH = """WITH reachable AS (
  SELECT dst FROM GRAPH_TABLE (routes MATCH ANY (x IS vertex WHERE x.vid = 1)-[e IS route]->{1,2}(y IS vertex)
                               COLUMNS (y.vid AS dst)) g
), %s"""

RANKED = """eligible AS (
  SELECT t.scenario, t.k, o.pid, o.region, o.cents, o.vx*o.vx+o.vy*o.vy AS d2
  FROM trial t JOIN offer o ON t.tenant=o.tenant
  WHERE t.view_at>=o.sfrom AND t.view_at<o.sto
    AND t.valid_at>=o.vfrom AND t.valid_at<o.vto
    AND o.pid<>t.local_hide AND o.cents<=t.max_price AND o.token_ok=1
    AND o.px BETWEEN 0 AND 10 AND o.py BETWEEN 0 AND 10
    AND EXISTS (SELECT 1 FROM reachable r WHERE r.dst=o.supplier)
), ranked AS (
  SELECT scenario,k,pid,region,cents,d2,
         ROW_NUMBER() OVER (PARTITION BY scenario ORDER BY d2,pid) AS pos,
         COUNT(*) OVER (PARTITION BY scenario,region) AS region_n,
         SUM(cents) OVER (PARTITION BY scenario,region) AS region_cents
  FROM eligible
)
SELECT scenario,pos,pid,d2,cents,region,region_n,region_cents
FROM ranked WHERE pos<=k ORDER BY scenario,pos"""


def schema_sql(inst):
    out = ["CREATE TABLE trial (scenario INTEGER PRIMARY KEY, tenant INTEGER, view_at INTEGER, valid_at INTEGER, "
           "max_price INTEGER, k INTEGER, local_hide INTEGER)",
           "CREATE TABLE vertex (vid INTEGER PRIMARY KEY, permitted INTEGER)",
           "CREATE TABLE route (eid INTEGER PRIMARY KEY, src INTEGER, dst INTEGER, permitted INTEGER)",
           "CREATE TABLE offer (pid INTEGER, tenant INTEGER, supplier INTEGER, region CHAR(1), token_ok INTEGER, "
           "px INTEGER, py INTEGER, vx INTEGER, vy INTEGER, cents INTEGER, vfrom INTEGER, vto INTEGER, "
           "sfrom INTEGER, sto INTEGER, PRIMARY KEY (pid, sfrom))"]

    def values(rows):
        return ", ".join("(%s)" % ", ".join("NULL" if v is None else "'%s'" % v if isinstance(v, str) else str(v)
                                            for v in row) for row in rows)
    for table, key in (("trial", "trials"), ("vertex", "vertices"), ("route", "routes"), ("offer", "offers")):
        if inst[key]:
            out.append("INSERT INTO %s VALUES %s" % (table, values(inst[key])))
    return out


def answers(dsadb, inst):
    """Each plan's rows, by name."""
    got = {"python": oracle(inst)}
    with dsadb.connect() as db:
        for sql in schema_sql(inst):
            db.execute(sql)
        got["relational"] = db.execute(RELATIONAL % RANKED)
        db.execute("CREATE PROPERTY GRAPH routes VERTEX TABLES (vertex KEY (vid)) EDGE TABLES (route KEY (eid) "
                   "SOURCE KEY (src) REFERENCES vertex (vid) DESTINATION KEY (dst) REFERENCES vertex (vid))")
        # The role sees only what it may use: its policies, not the query, hide the rest.
        db.execute("CREATE ROLE planner")
        for table in ("trial", "vertex", "route", "offer"):
            db.execute("GRANT SELECT ON %s TO planner" % table)
        for table in ("vertex", "route"):
            db.execute("ALTER TABLE %s ENABLE ROW LEVEL SECURITY" % table)
            db.execute("CREATE POLICY usable ON %s USING (permitted = 1)" % table)
        db.execute("SET SESSION AUTHORIZATION planner")
        query = GRAPH % RANKED
        for name, setting in (("recursive", "off"), ("native", "on"), ("automatic", None)):
            if setting is None:
                db.execute("RESET native_graph_search")
            else:
                db.execute("SET native_graph_search = %s" % setting)
            got[name] = db.execute(query)
            if setting == "on":
                plan = db.execute("EXPLAIN " + query)[0][0]
                got["native plan"] = "NATIVE BREADTH FIRST SEARCH" in plan
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
    return got


def disagree(got):
    want = got["python"]
    return [name for name in ("relational", "recursive", "native", "automatic") if got[name] != want] + \
        ([] if got["native plan"] else ["native plan"])


def reduce(dsadb, inst):
    """Drop rows while the plans still disagree: the smallest instance found."""
    changed = True
    while changed:
        changed = False
        for key in ("trials", "offers", "routes", "vertices"):
            i = 0
            while i < len(inst[key]):
                trial = dict(inst)
                trial[key] = inst[key][:i] + inst[key][i + 1:]
                try:
                    bad = disagree(answers(dsadb, trial))
                except Exception:
                    bad = []
                if bad:
                    inst = trial
                    changed = True
                else:
                    i += 1
    return inst


def main():
    dsadb = load(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    failures = []
    rows = 0
    for seed in range(first, first + seeds):
        inst = instance(random.Random(seed))
        got = answers(dsadb, inst)
        bad = disagree(got)
        CHECKS[0] += 5
        rows += len(got["python"])
        if bad:
            small = reduce(dsadb, inst)
            failures.append(seed)
            print("two-hop: seed %d disagrees (%s); reduced to:" % (seed, ", ".join(bad)))
            for sql in schema_sql(small):
                print("  %s;" % sql)
            again = answers(dsadb, small)
            for name in ("python", "relational", "recursive", "native", "automatic"):
                print("  %-10s %s" % (name, again[name]))
    if failures:
        print("two-hop: failing seeds: %s" % " ".join(map(str, failures)))
        sys.exit(1)
    print("two-hop: %d seeds, %d checks, %d ranked rows: python, relational, recursive, native and automatic agree"
          % (seeds, CHECKS[0], rows))


if __name__ == "__main__":
    main()
