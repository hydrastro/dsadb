#!/usr/bin/env python3
"""Spatial functions against MariaDB's answers and DE-9IM.

tests/spatial_mariadb.txt holds random geometries (points, lines, star-
shaped polygons with holes, multi-geometries) and MariaDB 10.11's
well-known text, area, length, envelope, centroid, distance,
intersection, MBR predicates and accessors for them; each is compared.
Containment is compared only where no boundaries touch: on boundaries
MariaDB departs from DE-9IM, so fixed cases check those as PostGIS and
MySQL 8 decide them. Then the relations' identities (ST_Within(a, b) =
ST_Contains(b, a), ST_Disjoint = NOT ST_Intersects, ST_Contains implies
ST_Covers implies ST_Intersects, ST_Distance = 0 exactly when they
intersect), constructors, SRIDs, errors and spatial columns.

Usage: spatial.py DSADB_MODULE.so
"""
import importlib.util
import json
import math
import os
import re
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def close(a, b, context, tol=1e-9):
    CHECKS[0] += 1
    if a is None or b is None:
        assert a is None and b is None, (context, a, b)
        return
    assert abs(a - b) <= tol * max(1.0, abs(a), abs(b)), (context, a, b)


def shape(wkt):
    """A geometry's type and coordinates, whatever the spacing and the
    MULTIPOINT parentheses."""
    if wkt is None:
        return None
    kind = re.match(r"\s*([A-Z]+)", wkt.upper()).group(1)
    numbers = [float(x) for x in re.findall(r"-?\d+(?:\.\d+)?(?:[eE][-+]?\d+)?", wkt.split(";")[-1])]
    return kind, numbers


def same_shape(a, b, context, tol=1e-9):
    CHECKS[0] += 1
    sa, sb = shape(a), shape(b)
    assert sa[0] == sb[0] and len(sa[1]) == len(sb[1]), (context, a, b)
    for x, y in zip(sa[1], sb[1]):
        assert abs(x - y) <= tol * max(1.0, abs(x), abs(y)), (context, a, b)


def same_points(a, b, context):
    """The same type and vertices in any order: PostGIS's envelope turns
    one way, MariaDB's the other."""
    CHECKS[0] += 1
    sa, sb = shape(a), shape(b)
    pa = sorted(zip(sa[1][::2], sa[1][1::2]))
    pb = sorted(zip(sb[1][::2], sb[1][1::2]))
    assert sa[0] == sb[0] and len(pa) == len(pb), (context, a, b)
    for (x1, y1), (x2, y2) in zip(pa, pb):
        assert abs(x1 - x2) <= 1e-9 * max(1.0, abs(x1)) and abs(y1 - y2) <= 1e-9 * max(1.0, abs(y1)), (context, a, b)


def segments_of(wkt):
    """A geometry's segments, a point being a segment of no length."""
    out = []
    body = wkt.split(";")[-1]
    for group in re.findall(r"\(([^()]+)\)", body):
        pts = [tuple(float(v) for v in p.split()) for p in group.split(",")]
        if body.upper().startswith("MULTIPOINT"):
            out.extend((p, p) for p in pts)
        elif len(pts) == 1:
            out.append((pts[0], pts[0]))
        else:
            out.extend(zip(pts, pts[1:]))
    return out


def point_segment(p, a, b):
    dx, dy = b[0] - a[0], b[1] - a[1]
    length = dx * dx + dy * dy
    t = 0.0 if length == 0 else max(0.0, min(1.0, ((p[0] - a[0]) * dx + (p[1] - a[1]) * dy) / length))
    return math.hypot(p[0] - a[0] - t * dx, p[1] - a[1] - t * dy)


def brute_distance(a, b):
    """The distance of two geometries that do not meet: the least between
    their segments. (MariaDB's polygon-to-point distance can be a vertex's
    instead of the nearest edge point's, so it is not the reference.)"""
    best = float("inf")
    for p, q in segments_of(a):
        for r, s in segments_of(b):
            best = min(best, point_segment(p, r, s), point_segment(q, r, s), point_segment(r, p, q),
                       point_segment(s, p, q))
    return best


def fixture(dsadb):
    db = dsadb.connect()
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "spatial_mariadb.txt")
    with open(path) as f:
        records = [json.loads(line) for line in f if not line.startswith("#")]

    def one(sql, *args):
        return db.execute(sql, args)[0][0]

    for i, rec in enumerate(records):
        a, b = rec["a"], rec["b"]
        ctx = (i, a, b)
        if rec["text"] is not None:
            same_shape(one("SELECT ST_AsText(ST_GeomFromText(?))", a), rec["text"], ctx)
        # MariaDB gives no area for points and lines; PostGIS gives 0.
        close(one("SELECT ST_Area(?)", a), rec["area"] if rec["area"] is not None else 0.0, ctx)
        if rec["length"] is not None:
            close(one("SELECT ST_Length(?)", a), rec["length"], ctx)
        check(one("SELECT ST_Dimension(?)", a), rec["dimension"], ctx)
        ours = one("SELECT ST_AsText(ST_Envelope(?))", a)
        if ours.startswith("POLYGON"):
            same_points(ours, rec["envelope"], ctx)
        else:
            # PostGIS's envelope of a point or of an axis-parallel line is
            # that point or line; MariaDB's a degenerate polygon of them.
            sa, sb = shape(ours), shape(rec["envelope"])
            check(sorted(set(zip(sa[1][::2], sa[1][1::2]))), sorted(set(zip(sb[1][::2], sb[1][1::2]))), ctx)
        if rec.get("centroid"):
            same_shape(one("SELECT ST_AsText(ST_Centroid(?))", a), rec["centroid"], ctx, 1e-6)
        want = 0.0 if rec["intersects"] else brute_distance(a, b)
        close(one("SELECT ST_Distance(?, ?)", a, b), want, ctx, 1e-9)
        check(one("SELECT ST_Intersects(?, ?)", a, b), bool(rec["intersects"]), ctx)
        check(one("SELECT ST_Disjoint(?, ?)", a, b), bool(rec["disjoint"]), ctx)
        touching = one("SELECT ST_Touches(?, ?)", a, b)
        if not touching:
            check(one("SELECT ST_Contains(?, ?)", a, b), bool(rec["contains"]), ctx)
            check(one("SELECT ST_Within(?, ?)", a, b), bool(rec["within"]), ctx)
        check(one("SELECT MBRContains(?, ?)", a, b), bool(rec["mbrcontains"]), ctx)
        check(one("SELECT MBRIntersects(?, ?)", a, b), bool(rec["mbrintersects"]), ctx)
        check(one("SELECT MBRWithin(?, ?)", a, b), bool(rec["mbrwithin"]), ctx)
        if "numpoints" in rec:
            check(one("SELECT ST_NumPoints(?)", a), rec["numpoints"], ctx)
            check(one("SELECT ST_IsClosed(?)", a), bool(rec["isclosed"]), ctx)
            same_shape(one("SELECT ST_AsText(ST_StartPoint(?))", a), rec["startpoint"], ctx)
        if "exterior" in rec:
            same_shape(one("SELECT ST_AsText(ST_ExteriorRing(?))", a), rec["exterior"], ctx)
            check(one("SELECT ST_NumInteriorRings(?)", a), rec["interior"], ctx)
        # The relations' identities, on our side alone.
        inter, cont, cov, within, dist = db.execute(
            "SELECT ST_Intersects(?, ?), ST_Contains(?, ?), ST_Covers(?, ?), ST_Within(?, ?), ST_Distance(?, ?)",
            (a, b, a, b, a, b, b, a, a, b))[0]
        check(within, cont, ("within = contains reversed", ctx))
        check(not cont or cov, True, ("contains implies covers", ctx))
        check(not cov or inter, True, ("covers implies intersects", ctx))
        check(dist == 0, inter, ("distance 0 exactly when they intersect", ctx))
        check(one("SELECT ST_Equals(?, ?)", a, a), True, ("equals itself", ctx))
        check(one("SELECT ST_DWithin(?, ?, ?)", a, b, dist + 1e-9), True, ("dwithin", ctx))
    db.close()
    return len(records)


# DE-9IM as PostGIS and MySQL 8 decide them: (function, a, b, expected).
DE9IM = [
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "POINT(1 1)", True),
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "POINT(0 1)", False),     # on the boundary
    ("ST_Covers", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "POINT(0 1)", True),
    ("ST_Within", "POINT(0 1)", "POLYGON((0 0,4 0,4 4,0 4,0 0))", False),
    ("ST_CoveredBy", "POINT(0 1)", "POLYGON((0 0,4 0,4 4,0 4,0 0))", True),
    ("ST_Touches", "POINT(0 1)", "POLYGON((0 0,4 0,4 4,0 4,0 0))", True),
    ("ST_Touches", "POINT(1 1)", "POLYGON((0 0,4 0,4 4,0 4,0 0))", False),
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "LINESTRING(0 0,4 0)", False),   # along the boundary
    ("ST_Covers", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "LINESTRING(0 0,4 0)", True),
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "LINESTRING(0 0,4 4)", True),    # a diagonal
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "LINESTRING(1 1,5 1)", False),   # leaves it
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "POLYGON((0 0,4 0,4 4,0 4,0 0))", True),
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0))", "POLYGON((1 1,2 1,2 2,1 2,1 1))", True),
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0),(1 1,3 1,3 3,1 3,1 1))", "POINT(2 2)", False),  # in the hole
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0),(1 1,3 1,3 3,1 3,1 1))", "POINT(0.5 0.5)", True),
    ("ST_Touches", "POLYGON((0 0,4 0,4 4,0 4,0 0),(1 1,3 1,3 3,1 3,1 1))", "POINT(1 2)", True),  # hole's edge
    ("ST_Contains", "POLYGON((0 0,4 0,4 4,0 4,0 0),(1 1,3 1,3 3,1 3,1 1))", "LINESTRING(0.5 0.5,3.5 3.5)",
     False),
    ("ST_Touches", "POLYGON((0 0,1 0,1 1,0 1,0 0))", "POLYGON((1 0,2 0,2 1,1 1,1 0))", True),     # a shared edge
    ("ST_Touches", "POLYGON((0 0,1 0,1 1,0 1,0 0))", "POLYGON((1 1,2 1,2 2,1 2,1 1))", True),     # a corner
    ("ST_Intersects", "POLYGON((0 0,1 0,1 1,0 1,0 0))", "POLYGON((1 1,2 1,2 2,1 2,1 1))", True),
    ("ST_Touches", "POLYGON((0 0,2 0,2 2,0 2,0 0))", "POLYGON((1 1,3 1,3 3,1 3,1 1))", False),   # overlapping
    ("ST_Intersects", "LINESTRING(0 0,4 4)", "LINESTRING(0 4,4 0)", True),
    ("ST_Touches", "LINESTRING(0 0,4 4)", "LINESTRING(0 4,4 0)", False),                          # they cross
    ("ST_Touches", "LINESTRING(0 0,2 2)", "LINESTRING(2 2,4 0)", True),                           # end to end
    ("ST_Contains", "LINESTRING(0 0,2 2)", "POINT(0 0)", False),                                  # its end
    ("ST_Contains", "LINESTRING(0 0,2 2)", "POINT(1 1)", True),
    ("ST_Touches", "LINESTRING(0 0,2 2)", "POINT(0 0)", True),
    ("ST_Contains", "LINESTRING(0 0,2 2,0 2,0 0)", "POINT(0 0)", True),                           # closed: no ends
    ("ST_Contains", "LINESTRING(0 0,4 0)", "LINESTRING(1 0,3 0)", True),
    ("ST_Contains", "LINESTRING(0 0,4 0)", "LINESTRING(1 0,5 0)", False),
    ("ST_Contains", "MULTIPOINT((1 1),(2 2))", "POINT(2 2)", True),
    ("ST_Contains", "POINT(1 1)", "POINT(1 1)", True),
    ("ST_Equals", "POLYGON((0 0,1 0,1 1,0 1,0 0))", "POLYGON((1 0,1 1,0 1,0 0,1 0))", True),
    ("ST_Equals", "LINESTRING(0 0,2 0)", "LINESTRING(0 0,1 0,2 0)", True),
    ("ST_Equals", "LINESTRING(0 0,2 0)", "LINESTRING(0 0,1 0)", False),
    ("ST_Disjoint", "POINT(5 5)", "POLYGON((0 0,4 0,4 4,0 4,0 0))", True),
    ("ST_Intersects", "POLYGON((0 0,10 0,10 10,0 10,0 0))", "POLYGON((2 2,3 2,3 3,2 3,2 2))", True),  # inside
    ("ST_Intersects", "POLYGON((2 2,3 2,3 3,2 3,2 2))", "POLYGON((0 0,10 0,10 10,0 10,0 0))", True),
    ("ST_Intersects", "GEOMETRYCOLLECTION(POINT(9 9),LINESTRING(0 0,1 1))", "POINT(0.5 0.5)", True),
]


def fixed(dsadb):
    db = dsadb.connect()

    def one(sql, *args):
        return db.execute(sql, args)[0][0]

    def raises(sql, state, *args):
        try:
            db.execute(sql, args)
        except dsadb.Error as e:
            CHECKS[0] += 1
            assert e.sqlstate == state, (sql, e.sqlstate, str(e))
            return
        raise AssertionError("expected an error: " + sql)

    for fn, a, b, want in DE9IM:
        check(one("SELECT %s(?, ?)" % fn, a, b), want, (fn, a, b))
    # Text in, text out.
    for given, text in [
        ("point(1 2)", "POINT(1 2)"), ("  POINT ( -1.5   2e3 ) ", "POINT(-1.5 2000)"), ("POINT EMPTY", "POINT EMPTY"),
        ("MULTIPOINT(1 2, 3 4)", "MULTIPOINT((1 2),(3 4))"), ("MULTIPOINT((1 2),EMPTY)", "MULTIPOINT((1 2))"),
        ("LINESTRING(0 0,1 1)", "LINESTRING(0 0,1 1)"),
        ("POLYGON((0 0,1 0,1 1,0 0))", "POLYGON((0 0,1 0,1 1,0 0))"),
        ("MULTIPOLYGON(((0 0,1 0,1 1,0 0)),((5 5,6 5,6 6,5 5)))", "MULTIPOLYGON(((0 0,1 0,1 1,0 0)),((5 5,6 5,6 6,5 5)))"),
        ("GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(0 0,1 1))", "GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(0 0,1 1))"),
        ("GEOMETRYCOLLECTION EMPTY", "GEOMETRYCOLLECTION EMPTY"), ("POINT(0.1 0.30000000000000004)", "POINT(0.1 0.30000000000000004)"),
        ("POINT(-0 0)", "POINT(0 0)"),
    ]:
        check(one("SELECT ST_AsText(ST_GeomFromText(?))", given), text, given)
    check(one("SELECT ST_AsEWKT(ST_GeomFromText('POINT(1 2)', 4326))"), "SRID=4326;POINT(1 2)", "srid")
    check(one("SELECT ST_SRID('SRID=3857;POINT(1 2)')"), 3857, "ST_SRID")
    check(one("SELECT ST_AsEWKT(ST_SetSRID('POINT(1 2)', 4326))"), "SRID=4326;POINT(1 2)", "ST_SetSRID")
    check(one("SELECT ST_AsEWKT(ST_SRID('POINT(1 2)', 4326))"), "SRID=4326;POINT(1 2)", "MySQL's ST_SRID")
    check(one("SELECT ST_AsText(ST_Point(1, 2))"), "POINT(1 2)", "ST_Point")
    check(one("SELECT ST_AsText(POINT(1, 2))"), "POINT(1 2)", "POINT")
    check(one("SELECT ST_AsEWKT(ST_MakeEnvelope(0, 0, 2, 1, 4326))"), "SRID=4326;POLYGON((0 0,0 1,2 1,2 0,0 0))",
          "ST_MakeEnvelope")
    check(one("SELECT ST_AsText(ST_MakeLine(ST_Point(0, 0), ST_Point(1, 1)))"), "LINESTRING(0 0,1 1)", "ST_MakeLine")
    check(one("SELECT ST_GeometryType('LINESTRING(0 0,1 1)')"), "ST_LineString", "ST_GeometryType")
    check(one("SELECT GeometryType('LINESTRING(0 0,1 1)')"), "LINESTRING", "GeometryType")
    check(one("SELECT ST_NumGeometries('GEOMETRYCOLLECTION(POINT(1 2),MULTIPOINT(1 1,2 2))')"), 2, "members")
    check(one("SELECT ST_AsText(ST_GeometryN('GEOMETRYCOLLECTION(POINT(1 2),MULTIPOINT(1 1,2 2))', 2))"),
          "MULTIPOINT((1 1),(2 2))", "ST_GeometryN")
    check(one("SELECT ST_AsText(ST_PointN('LINESTRING(0 0,1 1,2 2)', -1))"), "POINT(2 2)", "ST_PointN from the end")
    check(one("SELECT ST_PointN('LINESTRING(0 0,1 1)', 3)"), None, "ST_PointN past the end")
    check(one("SELECT ST_AsText(ST_InteriorRingN('POLYGON((0 0,4 0,4 4,0 4,0 0),(1 1,2 1,2 2,1 1))', 1))"),
          "LINESTRING(1 1,2 1,2 2,1 1)", "ST_InteriorRingN")
    check(one("SELECT ST_IsEmpty('POINT EMPTY')"), True, "ST_IsEmpty")
    check(db.execute("SELECT ST_XMin(g), ST_YMin(g), ST_XMax(g), ST_YMax(g) FROM (SELECT "
                     "'LINESTRING(1 -2,3 4)' AS g) s"), [(1.0, -2.0, 3.0, 4.0)], "bounds")
    close(one("SELECT ST_Perimeter('POLYGON((0 0,4 0,4 3,0 0))')"), 12.0, "ST_Perimeter")
    close(one("SELECT ST_Area('MULTIPOLYGON(((0 0,2 0,2 2,0 2,0 0)),((5 5,6 5,6 6,5 6,5 5)))')"), 5.0, "area")
    close(one("SELECT ST_Distance('POLYGON((0 0,1 0,1 1,0 1,0 0))', 'POINT(4 5)')"), 5.0, "distance")
    close(one("SELECT ST_DistanceSphere(ST_Point(0, 0), ST_Point(0, 1))"), 111195.0802, "sphere", 1e-6)
    close(one("SELECT ST_Distance_Sphere(POINT(0, 0), POINT(0, 1))"), 111194.6735, "MySQL sphere", 1e-6)
    close(one("SELECT ST_Distance_Sphere(POINT(0, 0), POINT(0, 1), 1)"), math.pi / 180, "radius")
    check(one("SELECT ST_AsText(ST_Centroid('LINESTRING(0 0,2 0)'))"), "POINT(1 0)", "line centroid")
    check(one("SELECT ST_AsText(ST_Centroid('MULTIPOINT(0 0,2 0,4 3)'))"), "POINT(2 1)", "point centroid")
    check(one("SELECT ST_AsText(ST_Envelope('POINT(1 2)'))"), "POINT(1 2)", "point envelope")
    check(one("SELECT ST_AsText(NULL)"), None, "NULL")
    # Errors: malformed text, a type mismatch, other SRIDs, dimensions.
    raises("SELECT ST_GeomFromText('POINT(1)')", "22023")
    raises("SELECT ST_GeomFromText('POLYGON((0 0,1 0,1 1,0 0)')", "22023")
    raises("SELECT ST_GeomFromText('POLYGON((0 0,1 0,1 1,0 1))')", "22023")
    raises("SELECT ST_GeomFromText('LINESTRING(0 0)')", "22023")
    raises("SELECT ST_GeomFromText('POINT Z (1 2 3)')", "22023")
    raises("SELECT ST_GeomFromText('CIRCLE(0 0)')", "22023")
    raises("SELECT ST_PointFromText('LINESTRING(0 0,1 1)')", "22023")
    raises("SELECT ST_X('LINESTRING(0 0,1 1)')", "22023")
    raises("SELECT ST_Intersects('SRID=4326;POINT(1 1)', 'POINT(1 1)')", "22023")
    raises("SELECT ST_GeomFromText('POINT(1 2)', -1)", "22023")
    raises("SELECT ST_Area(1)", "42804")
    # Spatial columns: PostGIS's and MySQL's types hold the text.
    db.execute("CREATE TABLE places (id INTEGER PRIMARY KEY, name TEXT, loc POINT NOT NULL SRID 4326, "
               "zone geometry(Polygon, 4326), path GEOMETRY)")
    db.execute("INSERT INTO places VALUES (1, 'a', ST_GeomFromText('POINT(1 1)', 4326), "
               "ST_MakeEnvelope(0, 0, 2, 2, 4326), NULL), (2, 'b', 'SRID=4326;POINT(5 5)', "
               "ST_MakeEnvelope(0, 0, 2, 2, 4326), 'LINESTRING(0 0,1 1)')")
    check(db.execute("SELECT id FROM places WHERE ST_Within(loc, zone) ORDER BY id"), [(1,)], "a WHERE")
    check(db.execute("SELECT id, round(ST_Distance(loc, 'SRID=4326;POINT(0 0)'), 6) FROM places ORDER BY 2"),
          [(1, 1.414214), (2, 7.071068)], "ORDER BY distance")
    check(db.execute("SELECT count(*) FROM places WHERE ST_DWithin(loc, 'SRID=4326;POINT(0 0)', 2)"), [(1,)],
          "ST_DWithin")
    db.close()


def main():
    dsadb = load(sys.argv[1])
    n = fixture(dsadb)
    fixed(dsadb)
    print("spatial checks passed: %d (%d MariaDB cases)" % (CHECKS[0], n))


if __name__ == "__main__":
    main()
