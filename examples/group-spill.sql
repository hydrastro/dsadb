CREATE TABLE sales(region TEXT, qty INTEGER);
INSERT INTO sales VALUES ('east',2),('west',3),('east',2),('east',1),(NULL,0),('west',5);
EXPLAIN SELECT region, COUNT(DISTINCT qty), SUM(qty) FROM sales GROUP BY region ORDER BY region;
SELECT region, COUNT(DISTINCT qty), SUM(qty), COUNT(10/qty) FILTER (WHERE qty<>0)
FROM sales GROUP BY region ORDER BY region;
