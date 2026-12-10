-- Rank, compare and smooth daily sales with window functions.
CREATE TABLE sales(id INTEGER PRIMARY KEY, region TEXT, day DATE, amount INTEGER);
INSERT INTO sales VALUES
  (1, 'north', DATE '2024-03-01', 120), (2, 'north', DATE '2024-03-02', 80),
  (3, 'north', DATE '2024-03-04', 150), (4, 'south', DATE '2024-03-01', 60),
  (5, 'south', DATE '2024-03-02', 95), (6, 'south', DATE '2024-03-03', 95),
  (7, 'west', DATE '2024-03-02', 40);

-- Running totals, the share of each region and the change from the previous day.
SELECT region, day, amount,
       SUM(amount) OVER (PARTITION BY region ORDER BY day) AS running,
       amount - LAG(amount, 1, 0) OVER (PARTITION BY region ORDER BY day) AS change,
       RANK() OVER (ORDER BY amount DESC) AS overall_rank
FROM sales ORDER BY region, day;

-- A two-day moving average over calendar days, not rows.
SELECT region, day, AVG(amount) OVER w AS moving_avg, COUNT(*) OVER w AS days
FROM sales
WINDOW w AS (PARTITION BY region ORDER BY day RANGE BETWEEN 1 PRECEDING AND CURRENT ROW)
ORDER BY region, day;

-- The best day per region, without a derived table.
SELECT region, day, amount FROM sales
QUALIFY ROW_NUMBER() OVER (PARTITION BY region ORDER BY amount DESC, day) = 1
ORDER BY region;

EXPLAIN SELECT region, amount, DENSE_RANK() OVER (PARTITION BY region ORDER BY amount) FROM sales;
