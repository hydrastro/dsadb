CREATE TABLE IF NOT EXISTS expected (id INTEGER, name TEXT, qty INTEGER, PRIMARY KEY (id));
CREATE TABLE received (id INTEGER PRIMARY KEY, qty INTEGER);
INSERT INTO expected VALUES (1,' bolts ',8),(2,'nuts',4),(3,'washers',2);
INSERT INTO received VALUES (1,8),(2,3),(4,7),(4,9) ON CONFLICT (id) DO NOTHING;
CREATE TABLE audit (id INTEGER PRIMARY KEY, item TEXT, status TEXT);
INSERT INTO audit
SELECT COALESCE(e.id,r.id), COALESCE(TRIM(e.name),'unknown'),
       CASE WHEN e.id IS NULL THEN 'unexpected'
            WHEN r.id IS NULL THEN 'missing'
            WHEN e.qty = r.qty THEN 'matched'
            ELSE 'quantity differs' END
FROM expected e FULL OUTER JOIN received r ON e.id = r.id;
SELECT id,item,status FROM audit WHERE status NOT IN ('matched') ORDER BY id;
