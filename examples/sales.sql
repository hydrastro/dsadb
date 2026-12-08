CREATE TABLE customers(id INTEGER PRIMARY KEY, name TEXT NOT NULL);
CREATE TABLE orders(id INTEGER PRIMARY KEY, customer_id INTEGER, amount INTEGER);
INSERT INTO customers VALUES (1,'Ada'),(2,'Linus'),(3,'Grace');
INSERT INTO orders VALUES (10,1,25),(11,1,50),(12,2,40),(13,2,NULL);

SELECT c.name, COUNT(o.id) AS orders, SUM(o.amount) AS revenue
FROM customers c LEFT JOIN orders o ON o.customer_id = c.id
GROUP BY c.id, c.name
ORDER BY revenue DESC NULLS LAST, c.id;

EXPLAIN SELECT o.id, c.name, o.amount
FROM orders o JOIN customers c ON c.id = o.customer_id
ORDER BY o.amount DESC, o.id LIMIT 2;

SELECT o.id, c.name, o.amount
FROM orders o JOIN customers c ON c.id = o.customer_id
ORDER BY o.amount DESC, o.id LIMIT 2;

SELECT amount/25 AS price_band, COUNT(*) AS orders,
       SUM(amount) FILTER (WHERE customer_id=1) AS ada_revenue
FROM orders
WHERE amount IS NOT NULL
GROUP BY price_band
ORDER BY price_band;
