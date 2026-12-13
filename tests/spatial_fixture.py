#!/usr/bin/env python3
"""Write tests/spatial_mariadb.txt: random geometries and what MariaDB 10.11
gives for their measures and for the relations that do not depend on
boundary contact (MariaDB's ST_Contains, ST_Within and ST_Touches do not
follow DE-9IM on boundaries, so the random shapes use coordinates that
make contact unlikely, and tests/spatial.py checks boundaries against
fixed DE-9IM cases instead).

Usage: spatial_fixture.py SOCKET [COUNT]
"""
import json
import random
import sys

import pymysql


def coord(rng):
    return round(rng.uniform(-50, 50), rng.choice([0, 1, 3, 6]))


def point(rng):
    return "POINT(%r %r)" % (coord(rng), coord(rng))


def line(rng):
    n = rng.randint(2, 6)
    return "LINESTRING(%s)" % ",".join("%r %r" % (coord(rng), coord(rng)) for _ in range(n))


def ring_around(rng, cx, cy, radius, clockwise=False):
    """A star-shaped ring around a centre: six to ten points no more than
    60 degrees apart at 0.8 to 1 times the radius, so the ring keeps a
    disc of 0.69 times the radius inside it and a hole of 0.2 fits."""
    import math
    n = rng.randint(6, 10)
    step = 2 * math.pi / n
    angles = [k * step + rng.uniform(0, step / 2) for k in range(n)]
    if clockwise:
        angles.reverse()
    pts = []
    for a in angles:
        r = radius * rng.uniform(0.8, 1.0)
        pts.append((round(cx + r * math.cos(a), 4), round(cy + r * math.sin(a), 4)))
    pts.append(pts[0])
    return "(" + ",".join("%r %r" % p for p in pts) + ")"


def polygon(rng):
    cx, cy = coord(rng), coord(rng)
    radius = rng.uniform(3, 30)
    rings = [ring_around(rng, cx, cy, radius, rng.random() < 0.5)]
    if rng.random() < 0.3:
        rings.append(ring_around(rng, cx, cy, radius * 0.2, rng.random() < 0.5))
    return "POLYGON(%s)" % ",".join(rings)


def multi(rng):
    kind = rng.choice(["MULTIPOINT", "MULTILINESTRING", "MULTIPOLYGON"])
    n = rng.randint(1, 3)
    if kind == "MULTIPOINT":
        return "MULTIPOINT(%s)" % ",".join("%r %r" % (coord(rng), coord(rng)) for _ in range(n))
    if kind == "MULTILINESTRING":
        return "MULTILINESTRING(%s)" % ",".join(line(rng)[len("LINESTRING"):] for _ in range(n))
    # Polygons far apart, so the parts do not overlap.
    parts = []
    for k in range(n):
        cx, cy = -40 + 40 * k, coord(rng) / 3
        parts.append("(" + ring_around(rng, cx, cy, rng.uniform(3, 15)) + ")")
    return "MULTIPOLYGON(%s)" % ",".join(parts)


def geometry(rng):
    return rng.choice([point, line, polygon, polygon, multi])(rng)


def main():
    socket = sys.argv[1]
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 400
    rng = random.Random(20261212)
    conn = pymysql.connect(unix_socket=socket, user="root")
    cur = conn.cursor()

    def one(sql, *args):
        cur.execute(sql, args)
        return cur.fetchone()[0]

    out = []
    for i in range(count):
        a, b = geometry(rng), geometry(rng)
        g = "ST_GeomFromText(%s)"
        rec = {"a": a, "b": b}
        rec["text"] = one("SELECT ST_AsText(%s)" % g, a)
        rec["area"] = one("SELECT ST_Area(%s)" % g, a)
        rec["length"] = one("SELECT ST_Length(%s)" % g, a)
        rec["dimension"] = one("SELECT ST_Dimension(%s)" % g, a)
        rec["envelope"] = one("SELECT ST_AsText(ST_Envelope(%s))" % g, a)
        rec["centroid"] = one("SELECT ST_AsText(ST_Centroid(%s))" % g, a) if a.startswith(("POLYGON", "MULTIPOLYGON")) else None
        rec["distance"] = one("SELECT ST_Distance(%s, %s)" % (g, g), a, b)
        rec["intersects"] = one("SELECT ST_Intersects(%s, %s)" % (g, g), a, b)
        rec["disjoint"] = one("SELECT ST_Disjoint(%s, %s)" % (g, g), a, b)
        rec["contains"] = one("SELECT ST_Contains(%s, %s)" % (g, g), a, b)
        rec["within"] = one("SELECT ST_Within(%s, %s)" % (g, g), a, b)
        rec["mbrcontains"] = one("SELECT MBRContains(%s, %s)" % (g, g), a, b)
        rec["mbrintersects"] = one("SELECT MBRIntersects(%s, %s)" % (g, g), a, b)
        rec["mbrwithin"] = one("SELECT MBRWithin(%s, %s)" % (g, g), a, b)
        if a.startswith("LINESTRING"):
            rec["numpoints"] = one("SELECT ST_NumPoints(%s)" % g, a)
            rec["isclosed"] = one("SELECT ST_IsClosed(%s)" % g, a)
            rec["startpoint"] = one("SELECT ST_AsText(ST_StartPoint(%s))" % g, a)
        if a.startswith("POLYGON"):
            rec["exterior"] = one("SELECT ST_AsText(ST_ExteriorRing(%s))" % g, a)
            rec["interior"] = one("SELECT ST_NumInteriorRings(%s)" % g, a)
        out.append(rec)
    with open(sys.argv[3] if len(sys.argv) > 3 else "tests/spatial_mariadb.txt", "w") as f:
        f.write("# Random geometries and MariaDB %s's answers (tests/spatial_fixture.py).\n" % conn.get_server_info())
        for rec in out:
            f.write(json.dumps(rec, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
