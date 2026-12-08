CREATE TABLE sales (id INTEGER PRIMARY KEY, region TEXT, quantity INTEGER);
INSERT INTO sales VALUES (1,'north',4),(2,'west',4),(3,'north',4),
                         (4,'west',1),(5,NULL,4),(6,'west',4);

EXPLAIN SELECT DISTINCT region,quantity FROM sales ORDER BY quantity DESC;
SELECT DISTINCT region,quantity FROM sales
    ORDER BY quantity DESC FETCH FIRST ROW WITH TIES;

SELECT a.id,b.id FROM sales a JOIN sales b
    ON a.region IS NOT DISTINCT FROM b.region AND b.id>a.id
    WHERE a.id=1 ORDER BY b.id;
