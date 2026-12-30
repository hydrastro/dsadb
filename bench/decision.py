"""Decision-support queries: a sales schema of eight tables (regions,
nations, suppliers, customers, parts, their supplies, orders and their
items) filled with seeded data, and 22 analytic queries over it (joins of
up to eight tables, grouping, correlated and uncorrelated subqueries,
EXISTS and NOT EXISTS, IN lists, CASE inside aggregates, LIKE patterns,
WITH queries, outer joins), run on dsadb and, when a DSN is given, on
PostgreSQL. Each engine's rows are compared (numbers to a relative 1e-6)
and each query timed (the best of --runs).

Usage: decision.py MODULE [--scale S] [--runs N] [--postgres DSN] [--only Q1,Q5]
       [--memory BYTES] [--seed N]

The data are this script's own: --scale 1 is 1,500,000 orders; the
default 0.02 is 30,000 orders and about 120,000 items."""
import argparse
import datetime
import decimal
import importlib.util
import random
import sys
import time

REGIONS = ["AFRICA", "AMERICAS", "ASIA", "EUROPE", "OCEANIA"]
NATIONS = [("ALGERIA", 0), ("ANGOLA", 0), ("EGYPT", 0), ("KENYA", 0), ("NIGERIA", 0),
           ("ARGENTINA", 1), ("BRAZIL", 1), ("CANADA", 1), ("CHILE", 1), ("MEXICO", 1),
           ("CHINA", 2), ("INDIA", 2), ("JAPAN", 2), ("KOREA", 2), ("VIETNAM", 2),
           ("FRANCE", 3), ("GERMANY", 3), ("ITALY", 3), ("POLAND", 3), ("SPAIN", 3),
           ("AUSTRALIA", 4), ("FIJI", 4), ("NEW ZEALAND", 4), ("SAMOA", 4), ("TONGA", 4)]
COLORS = ["amber", "azure", "beige", "black", "blue", "bronze", "brown", "coral", "cream", "cyan", "gold", "gray",
          "green", "indigo", "ivory", "jade", "khaki", "lemon", "lilac", "lime", "maroon", "mint", "navy", "olive",
          "orange", "peach", "pink", "plum", "red", "rose", "ruby", "rust", "sand", "silver", "tan", "teal",
          "violet", "white", "wine", "yellow"]
GRADES = ["BASIC", "ECONOMY", "PREMIUM", "PROMO", "STANDARD", "DELUXE"]
FINISHES = ["ANODIZED", "BRUSHED", "MATTE", "PLATED", "POLISHED"]
METALS = ["BRASS", "COPPER", "NICKEL", "STEEL", "TIN"]
SIZES = ["SM", "MD", "LG", "XL", "WRAP"]
CONTAINERS = ["BAG", "BOX", "CAN", "CASE", "DRUM", "JAR", "PACK", "PKG"]
SEGMENTS = ["RETAIL", "WHOLESALE", "ONLINE", "GOVERNMENT", "EDUCATION"]
PRIORITIES = ["1-CRITICAL", "2-HIGH", "3-NORMAL", "4-LOW", "5-NONE"]
MODES = ["AIR", "COURIER", "MAIL", "RAIL", "SHIP", "TRUCK", "VAN"]
INSTRUCTIONS = ["CALL FIRST", "DELIVER IN PERSON", "LEAVE AT DOOR", "NONE"]
WORDS = ["about", "above", "across", "after", "again", "along", "around", "below", "beside", "between", "beyond",
         "careful", "carefully", "deposits", "final", "furious", "ideas", "instructions", "packages", "pending",
         "quick", "quickly", "regular", "requests", "silent", "slow", "special", "theodolites", "unusual",
         "accounts", "asymptotes", "pinto", "beans", "foxes", "excuses", "platelets", "dolphins", "warhorses"]
START = datetime.date(1992, 1, 1)
LAST_ORDER = datetime.date(1998, 8, 2)
CURRENT = datetime.date(1995, 6, 17)

SCHEMA = [
    "CREATE TABLE region (r_id INTEGER PRIMARY KEY, r_name TEXT, r_note TEXT)",
    "CREATE TABLE nation (n_id INTEGER PRIMARY KEY, n_name TEXT, n_region INTEGER, n_note TEXT)",
    "CREATE TABLE supplier (s_id INTEGER PRIMARY KEY, s_name TEXT, s_address TEXT, s_nation INTEGER, "
    "s_phone TEXT, s_balance DECIMAL(12,2), s_note TEXT)",
    "CREATE TABLE customer (c_id INTEGER PRIMARY KEY, c_name TEXT, c_address TEXT, c_nation INTEGER, "
    "c_phone TEXT, c_balance DECIMAL(12,2), c_segment TEXT, c_note TEXT)",
    "CREATE TABLE part (p_id INTEGER PRIMARY KEY, p_name TEXT, p_maker TEXT, p_brand TEXT, p_type TEXT, "
    "p_size INTEGER, p_box TEXT, p_price DECIMAL(12,2), p_note TEXT)",
    "CREATE TABLE supply (ps_part INTEGER, ps_supplier INTEGER, ps_stock INTEGER, ps_cost DECIMAL(12,2), "
    "ps_note TEXT, PRIMARY KEY (ps_part, ps_supplier))",
    "CREATE TABLE orders (o_id INTEGER PRIMARY KEY, o_customer INTEGER, o_status TEXT, o_total DECIMAL(14,2), "
    "o_date DATE, o_priority TEXT, o_clerk TEXT, o_ship INTEGER, o_note TEXT)",
    "CREATE TABLE item (i_order INTEGER, i_part INTEGER, i_supplier INTEGER, i_line INTEGER, "
    "i_qty DECIMAL(12,2), i_price DECIMAL(14,2), i_discount DECIMAL(4,2), i_tax DECIMAL(4,2), i_return TEXT, "
    "i_status TEXT, i_ship DATE, i_commit DATE, i_receipt DATE, i_instruct TEXT, i_mode TEXT, i_note TEXT, "
    "PRIMARY KEY (i_order, i_line))",
]
INDEXES = [
    "CREATE INDEX item_part ON item (i_part)",
    "CREATE INDEX item_supplier ON item (i_supplier)",
    "CREATE INDEX orders_customer ON orders (o_customer)",
    "CREATE INDEX orders_date ON orders (o_date)",
    "CREATE INDEX customer_nation ON customer (c_nation)",
    "CREATE INDEX supplier_nation ON supplier (s_nation)",
    "CREATE INDEX supply_supplier ON supply (ps_supplier)",
]


def words(rng, low, high):
    return " ".join(rng.choice(WORDS) for _ in range(rng.randint(low, high)))


def phone(rng, nation):
    return "%02d-%03d-%03d-%04d" % (nation + 10, rng.randint(100, 999), rng.randint(100, 999), rng.randint(0, 9999))


def money(cents):
    return decimal.Decimal(cents).scaleb(-2)


def generate(scale, seed):
    """Every table's rows, in load order."""
    rng = random.Random(seed)
    suppliers = max(10, int(10000 * scale))
    parts = max(200, int(200000 * scale))
    customers = max(150, int(150000 * scale))
    orders = max(1500, int(1500000 * scale))
    data = {"region": [(i, name, words(rng, 3, 8)) for i, name in enumerate(REGIONS)],
            "nation": [(i, name, region, words(rng, 3, 8)) for i, (name, region) in enumerate(NATIONS)]}
    rows = []
    for s in range(1, suppliers + 1):
        nation = rng.randrange(len(NATIONS))
        note = words(rng, 4, 10)
        if rng.random() < 0.01:
            note = "%s Customer %s Complaints %s" % (words(rng, 1, 3), words(rng, 0, 2), words(rng, 1, 3))
        rows.append((s, "Supplier#%09d" % s, words(rng, 2, 4), nation, phone(rng, nation),
                     money(rng.randint(-99999, 999999)), note))
    data["supplier"] = rows
    rows = []
    for c in range(1, customers + 1):
        nation = rng.randrange(len(NATIONS))
        rows.append((c, "Customer#%09d" % c, words(rng, 2, 4), nation, phone(rng, nation),
                     money(rng.randint(-99999, 999999)), rng.choice(SEGMENTS), words(rng, 4, 12)))
    data["customer"] = rows
    rows, prices = [], {}
    for p in range(1, parts + 1):
        maker = rng.randint(1, 5)
        price = 90000 + (p * 37) % 20001 + 100 * (p % 1000)
        prices[p] = price
        rows.append((p, " ".join(rng.sample(COLORS, 5)), "Maker#%d" % maker, "B%d%d" % (maker, rng.randint(1, 5)),
                     "%s %s %s" % (rng.choice(GRADES), rng.choice(FINISHES), rng.choice(METALS)), rng.randint(1, 50),
                     "%s %s" % (rng.choice(SIZES), rng.choice(CONTAINERS)), money(price), words(rng, 2, 6)))
    data["part"] = rows
    rows, part_suppliers = [], {}
    for p in range(1, parts + 1):
        chosen = [(p + k * (suppliers // 4) + (p - 1) // suppliers) % suppliers + 1 for k in range(4)]
        part_suppliers[p] = chosen
        for s in chosen:
            rows.append((p, s, rng.randint(1, 9999), money(rng.randint(100, 100000)), words(rng, 5, 15)))
    data["supply"] = rows
    orders_rows, items = [], []
    span = (LAST_ORDER - START).days
    for o in range(1, orders + 1):
        customer = rng.randint(1, customers)
        while customer % 3 == 0:
            customer = rng.randint(1, customers)
        day = START + datetime.timedelta(days=rng.randint(0, span))
        total = 0
        statuses = set()
        for line in range(1, rng.randint(1, 7) + 1):
            p = rng.randint(1, parts)
            s = rng.choice(part_suppliers[p])
            qty = rng.randint(1, 50)
            price = qty * prices[p]
            discount, tax = rng.randint(0, 10), rng.randint(0, 8)
            ship = day + datetime.timedelta(days=rng.randint(1, 121))
            commit = day + datetime.timedelta(days=rng.randint(30, 90))
            receipt = ship + datetime.timedelta(days=rng.randint(1, 30))
            status = "F" if ship <= CURRENT else "O"
            statuses.add(status)
            back = rng.choice("RA") if receipt <= CURRENT else "N"
            total += price * (100 + tax) * (100 - discount) // 10000
            items.append((o, p, s, line, decimal.Decimal(qty), money(price), money(discount), money(tax), back,
                          status, ship, commit, receipt, rng.choice(INSTRUCTIONS), rng.choice(MODES),
                          words(rng, 2, 6)))
        note = words(rng, 3, 10)
        if rng.random() < 0.02:
            note = "%s special %s requests %s" % (words(rng, 1, 2), words(rng, 0, 2), words(rng, 1, 2))
        orders_rows.append((o, customer, "F" if statuses == {"F"} else "O" if statuses == {"O"} else "P",
                            money(total), day, rng.choice(PRIORITIES), "Clerk#%09d" % rng.randint(1, 1000), 0, note))
    data["orders"] = orders_rows
    data["item"] = items
    return data


QUERIES = [
    ("Q1", """SELECT i_return, i_status, sum(i_qty), sum(i_price), sum(i_price * (1 - i_discount)),
       sum(i_price * (1 - i_discount) * (1 + i_tax)), avg(i_qty), avg(i_price), avg(i_discount), count(*)
FROM item WHERE i_ship <= DATE '1998-09-02' GROUP BY i_return, i_status ORDER BY i_return, i_status"""),
    ("Q2", """SELECT s_balance, s_name, n_name, p_id, p_maker
FROM part, supply, supplier, nation, region
WHERE p_id = ps_part AND s_id = ps_supplier AND p_size = 15 AND p_type LIKE '%BRASS' AND s_nation = n_id
  AND n_region = r_id AND r_name = 'EUROPE'
  AND ps_cost = (SELECT min(ps_cost) FROM supply, supplier, nation, region
                 WHERE p_id = ps_part AND s_id = ps_supplier AND s_nation = n_id AND n_region = r_id
                   AND r_name = 'EUROPE')
ORDER BY s_balance DESC, n_name, s_name, p_id LIMIT 100"""),
    ("Q3", """SELECT i_order, sum(i_price * (1 - i_discount)) AS revenue, o_date, o_ship
FROM customer, orders, item
WHERE c_segment = 'RETAIL' AND c_id = o_customer AND i_order = o_id AND o_date < DATE '1995-03-15'
  AND i_ship > DATE '1995-03-15'
GROUP BY i_order, o_date, o_ship ORDER BY revenue DESC, o_date, i_order LIMIT 10"""),
    ("Q4", """SELECT o_priority, count(*) FROM orders
WHERE o_date >= DATE '1993-07-01' AND o_date < DATE '1993-10-01'
  AND EXISTS (SELECT 1 FROM item WHERE i_order = o_id AND i_commit < i_receipt)
GROUP BY o_priority ORDER BY o_priority"""),
    ("Q5", """SELECT n_name, sum(i_price * (1 - i_discount)) AS revenue
FROM customer, orders, item, supplier, nation, region
WHERE c_id = o_customer AND i_order = o_id AND i_supplier = s_id AND c_nation = s_nation AND s_nation = n_id
  AND n_region = r_id AND r_name = 'ASIA' AND o_date >= DATE '1994-01-01' AND o_date < DATE '1995-01-01'
GROUP BY n_name ORDER BY revenue DESC, n_name"""),
    ("Q6", """SELECT sum(i_price * i_discount) FROM item
WHERE i_ship >= DATE '1994-01-01' AND i_ship < DATE '1995-01-01' AND i_discount BETWEEN 0.05 AND 0.07
  AND i_qty < 24"""),
    ("Q7", """SELECT sn.n_name, cn.n_name, EXTRACT(YEAR FROM i_ship) AS y, sum(i_price * (1 - i_discount))
FROM supplier, item, orders, customer, nation sn, nation cn
WHERE s_id = i_supplier AND o_id = i_order AND c_id = o_customer AND s_nation = sn.n_id
  AND c_nation = cn.n_id
  AND ((sn.n_name = 'FRANCE' AND cn.n_name = 'GERMANY') OR (sn.n_name = 'GERMANY' AND cn.n_name = 'FRANCE'))
  AND i_ship BETWEEN DATE '1995-01-01' AND DATE '1996-12-31'
GROUP BY sn.n_name, cn.n_name, EXTRACT(YEAR FROM i_ship) ORDER BY 1, 2, 3"""),
    ("Q8", """SELECT EXTRACT(YEAR FROM o_date) AS y,
       sum(CASE WHEN sn.n_name = 'BRAZIL' THEN i_price * (1 - i_discount) ELSE 0 END) /
       sum(i_price * (1 - i_discount))
FROM part, supplier, item, orders, customer, nation cn, nation sn, region
WHERE p_id = i_part AND s_id = i_supplier AND i_order = o_id AND o_customer = c_id AND c_nation = cn.n_id
  AND cn.n_region = r_id AND r_name = 'AMERICAS' AND s_nation = sn.n_id
  AND o_date BETWEEN DATE '1995-01-01' AND DATE '1996-12-31' AND p_type = 'ECONOMY ANODIZED STEEL'
GROUP BY EXTRACT(YEAR FROM o_date) ORDER BY 1"""),
    ("Q9", """SELECT n_name, EXTRACT(YEAR FROM o_date) AS y, sum(i_price * (1 - i_discount) - ps_cost * i_qty)
FROM part, supplier, item, supply, orders, nation
WHERE s_id = i_supplier AND ps_supplier = i_supplier AND ps_part = i_part AND p_id = i_part AND o_id = i_order
  AND s_nation = n_id AND p_name LIKE '%green%'
GROUP BY n_name, EXTRACT(YEAR FROM o_date) ORDER BY 1, 2 DESC"""),
    ("Q10", """SELECT c_id, c_name, sum(i_price * (1 - i_discount)) AS revenue, c_balance, n_name
FROM customer, orders, item, nation
WHERE c_id = o_customer AND i_order = o_id AND o_date >= DATE '1993-10-01' AND o_date < DATE '1994-01-01'
  AND i_return = 'R' AND c_nation = n_id
GROUP BY c_id, c_name, c_balance, n_name ORDER BY revenue DESC, c_id LIMIT 20"""),
    ("Q11", """SELECT ps_part, sum(ps_cost * ps_stock) AS v
FROM supply, supplier, nation WHERE ps_supplier = s_id AND s_nation = n_id AND n_name = 'GERMANY'
GROUP BY ps_part
HAVING sum(ps_cost * ps_stock) > (SELECT sum(ps_cost * ps_stock) * 0.001 FROM supply, supplier, nation
                                  WHERE ps_supplier = s_id AND s_nation = n_id AND n_name = 'GERMANY')
ORDER BY v DESC, ps_part"""),
    ("Q12", """SELECT i_mode, sum(CASE WHEN o_priority IN ('1-CRITICAL', '2-HIGH') THEN 1 ELSE 0 END),
       sum(CASE WHEN o_priority NOT IN ('1-CRITICAL', '2-HIGH') THEN 1 ELSE 0 END)
FROM orders, item
WHERE o_id = i_order AND i_mode IN ('MAIL', 'SHIP') AND i_commit < i_receipt AND i_ship < i_commit
  AND i_receipt >= DATE '1994-01-01' AND i_receipt < DATE '1995-01-01'
GROUP BY i_mode ORDER BY i_mode"""),
    ("Q13", """SELECT n, count(*) AS customers
FROM (SELECT c_id, count(o_id) AS n FROM customer LEFT JOIN orders
      ON c_id = o_customer AND o_note NOT LIKE '%special%requests%' GROUP BY c_id) d
GROUP BY n ORDER BY customers DESC, n DESC"""),
    ("Q14", """SELECT 100.00 * sum(CASE WHEN p_type LIKE 'PROMO%' THEN i_price * (1 - i_discount) ELSE 0 END) /
       sum(i_price * (1 - i_discount))
FROM item, part WHERE i_part = p_id AND i_ship >= DATE '1995-09-01' AND i_ship < DATE '1995-10-01'"""),
    ("Q15", """WITH revenue AS (SELECT i_supplier AS sup, sum(i_price * (1 - i_discount)) AS total FROM item
                 WHERE i_ship >= DATE '1996-01-01' AND i_ship < DATE '1996-04-01' GROUP BY i_supplier)
SELECT s_id, s_name, s_phone, total FROM supplier, revenue
WHERE s_id = sup AND total = (SELECT max(total) FROM revenue) ORDER BY s_id"""),
    ("Q16", """SELECT p_brand, p_type, p_size, count(DISTINCT ps_supplier) AS c
FROM supply, part
WHERE p_id = ps_part AND p_brand <> 'B45' AND p_type NOT LIKE 'PREMIUM POLISHED%'
  AND p_size IN (49, 14, 23, 45, 19, 3, 36, 9)
  AND ps_supplier NOT IN (SELECT s_id FROM supplier WHERE s_note LIKE '%Customer%Complaints%')
GROUP BY p_brand, p_type, p_size ORDER BY c DESC, p_brand, p_type, p_size LIMIT 50"""),
    ("Q17", """SELECT sum(i_price) / 7.0 FROM item, part
WHERE p_id = i_part AND p_brand = 'B23' AND p_box = 'MD BOX'
  AND i_qty < (SELECT 0.2 * avg(i_qty) FROM item WHERE i_part = p_id)"""),
    ("Q18", """SELECT c_name, c_id, o_id, o_date, o_total, sum(i_qty)
FROM customer, orders, item
WHERE o_id IN (SELECT i_order FROM item GROUP BY i_order HAVING sum(i_qty) > 250)
  AND c_id = o_customer AND o_id = i_order
GROUP BY c_name, c_id, o_id, o_date, o_total ORDER BY o_total DESC, o_date, o_id LIMIT 100"""),
    ("Q19", """SELECT sum(i_price * (1 - i_discount)) FROM item, part
WHERE (p_id = i_part AND p_brand = 'B12' AND p_box IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG')
       AND i_qty >= 1 AND i_qty <= 11 AND p_size BETWEEN 1 AND 5 AND i_mode IN ('AIR', 'COURIER')
       AND i_instruct = 'DELIVER IN PERSON')
   OR (p_id = i_part AND p_brand = 'B23' AND p_box IN ('MD BAG', 'MD BOX', 'MD PKG', 'MD PACK')
       AND i_qty >= 10 AND i_qty <= 20 AND p_size BETWEEN 1 AND 10 AND i_mode IN ('AIR', 'COURIER')
       AND i_instruct = 'DELIVER IN PERSON')
   OR (p_id = i_part AND p_brand = 'B34' AND p_box IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG')
       AND i_qty >= 20 AND i_qty <= 30 AND p_size BETWEEN 1 AND 15 AND i_mode IN ('AIR', 'COURIER')
       AND i_instruct = 'DELIVER IN PERSON')"""),
    ("Q20", """SELECT s_name, s_address FROM supplier, nation
WHERE s_id IN (SELECT ps_supplier FROM supply
               WHERE ps_part IN (SELECT p_id FROM part WHERE p_name LIKE 'lime%')
                 AND ps_stock > (SELECT 0.5 * sum(i_qty) FROM item WHERE i_part = ps_part
                                 AND i_supplier = ps_supplier AND i_ship >= DATE '1994-01-01'
                                 AND i_ship < DATE '1995-01-01'))
  AND s_nation = n_id AND n_name = 'CANADA'
ORDER BY s_name"""),
    ("Q21", """SELECT s_name, count(*) AS waiting
FROM supplier, item l1, orders, nation
WHERE s_id = l1.i_supplier AND o_id = l1.i_order AND o_status = 'F' AND l1.i_receipt > l1.i_commit
  AND EXISTS (SELECT 1 FROM item l2 WHERE l2.i_order = l1.i_order AND l2.i_supplier <> l1.i_supplier)
  AND NOT EXISTS (SELECT 1 FROM item l3 WHERE l3.i_order = l1.i_order AND l3.i_supplier <> l1.i_supplier
                  AND l3.i_receipt > l3.i_commit)
  AND s_nation = n_id AND n_name = 'JAPAN'
GROUP BY s_name ORDER BY waiting DESC, s_name LIMIT 100"""),
    ("Q22", """SELECT substring(c_phone from 1 for 2) AS code, count(*), sum(c_balance)
FROM customer
WHERE substring(c_phone from 1 for 2) IN ('13', '31', '23', '29', '30', '18', '17')
  AND c_balance > (SELECT avg(c_balance) FROM customer WHERE c_balance > 0.00
                   AND substring(c_phone from 1 for 2) IN ('13', '31', '23', '29', '30', '18', '17'))
  AND NOT EXISTS (SELECT 1 FROM orders WHERE o_customer = c_id)
GROUP BY substring(c_phone from 1 for 2) ORDER BY 1"""),
]


def normal(value):
    """A cell as the two engines can agree on it."""
    if value is None:
        return None
    if isinstance(value, (decimal.Decimal, float)):
        return float(value)
    if isinstance(value, (datetime.date, datetime.datetime)):
        return value.isoformat()[:10]
    return value


def same(a, b):
    if len(a) != len(b):
        return False
    for x, y in zip(a, b):
        if len(x) != len(y):
            return False
        for u, v in zip(x, y):
            u, v = normal(u), normal(v)
            if isinstance(u, float) and isinstance(v, (float, int)) or isinstance(v, float) and isinstance(u, int):
                if abs(u - v) > 1e-6 * max(1.0, abs(u), abs(v)):
                    return False
            elif u != v and not (isinstance(u, str) and isinstance(v, str) and u.rstrip() == v.rstrip()):
                return False
    return True


def best(execute, sql, runs):
    rows, times = None, []
    for _ in range(runs):
        start = time.perf_counter()
        rows = execute(sql)
        times.append(time.perf_counter() - start)
    return rows, min(times)


def load_dsadb(module, data, memory):
    db = module.connect(memory_limit=memory)
    for sql in SCHEMA:
        db.execute(sql)
    for name, rows in data.items():
        marks = ", ".join("?" for _ in rows[0])
        for k in range(0, len(rows), 5000):
            db.executemany("INSERT INTO %s VALUES (%s)" % (name, marks), rows[k:k + 5000])
    for sql in INDEXES:
        db.execute(sql)
    db.execute("ANALYZE")
    return db


def load_postgres(dsn, data):
    import psycopg
    db = psycopg.connect(dsn, autocommit=True)
    for name in reversed(list(data)):
        db.execute("DROP TABLE IF EXISTS %s" % name)
    for sql in SCHEMA:
        db.execute(sql)
    for name, rows in data.items():
        with db.cursor().copy("COPY %s FROM STDIN" % name) as copy:
            for row in rows:
                copy.write_row(row)
    for sql in INDEXES:
        db.execute(sql)
    db.execute("ANALYZE")
    return db


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("module")
    parser.add_argument("--scale", type=float, default=0.02)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--postgres")
    parser.add_argument("--only")
    parser.add_argument("--memory", type=int, default=4 << 30)
    parser.add_argument("--seed", type=int, default=20261230)
    args = parser.parse_args()
    spec = importlib.util.spec_from_file_location("dsadb", args.module)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    started = time.perf_counter()
    data = generate(args.scale, args.seed)
    print("generated %s rows in %.1f s" % ({k: len(v) for k, v in data.items()}, time.perf_counter() - started))
    started = time.perf_counter()
    ds = load_dsadb(module, data, args.memory)
    print("dsadb loaded in %.1f s" % (time.perf_counter() - started))
    pg = None
    if args.postgres:
        started = time.perf_counter()
        pg = load_postgres(args.postgres, data)
        print("PostgreSQL loaded in %.1f s" % (time.perf_counter() - started))
    wanted = set(args.only.split(",")) if args.only else None
    failures = 0
    print("%-4s %12s %12s %8s  %s" % ("", "dsadb ms", "postgres ms", "ratio", "rows"))
    for name, sql in QUERIES:
        if wanted and name not in wanted:
            continue
        try:
            rows, took = best(ds.execute, sql, args.runs)
        except Exception as e:
            print("%-4s dsadb failed: %s" % (name, e))
            failures += 1
            continue
        line = "%-4s %12.2f" % (name, took * 1000)
        if pg:
            prows, ptook = best(lambda q: pg.execute(q).fetchall(), sql, args.runs)
            agree = same(rows, prows)
            failures += not agree
            line += " %12.2f %8.2f  %d%s" % (ptook * 1000, took / ptook if ptook else 0, len(rows),
                                             "" if agree else "  DIFFERENT")
            if not agree:
                print(line)
                print("   dsadb:", rows[:3])
                print("   postgres:", prows[:3])
                continue
        else:
            line += " %12s %8s  %d" % ("", "", len(rows))
        print(line)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
