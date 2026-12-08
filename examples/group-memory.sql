CREATE TABLE sales(region VARCHAR(10), customer INT, amount INT);
INSERT INTO sales VALUES
  ('north',1,20),('south',4,10),('north',2,5),
  ('north',1,20),('south',4,NULL),('south',5,5);

EXPLAIN SELECT region, COUNT(DISTINCT customer) FROM sales GROUP BY region;
SELECT region, COUNT(DISTINCT customer) AS customers,
       SUM(DISTINCT amount) FILTER (WHERE amount>0) AS distinct_amounts
FROM sales GROUP BY region HAVING COUNT(*) >= 2;

SELECT COUNT(DISTINCT customer) AS all_customers,
       SUM(DISTINCT amount) AS distinct_amounts
FROM sales;
