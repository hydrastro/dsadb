-- Correlated subqueries (0.47.0)
CREATE TABLE customers(id INTEGER PRIMARY KEY, name TEXT, credit INTEGER);
CREATE TABLE orders(id INTEGER PRIMARY KEY, customer INTEGER, item TEXT, total INTEGER);
INSERT INTO customers VALUES (1, 'Ada', 50), (2, 'Grace', 500), (3, 'Linus', 10);
INSERT INTO orders VALUES (1, 1, 'tea', 30), (2, 1, 'pot', 80), (3, 2, 'cup', 20),
  (4, 3, 'mug', 5), (5, 2, 'kettle', 120);
SELECT c.name,
       (SELECT COUNT(*) FROM orders o WHERE o.customer = c.id) AS orders,
       (SELECT item FROM orders o WHERE o.customer = c.id ORDER BY total DESC LIMIT 1) AS top
FROM customers c ORDER BY c.name;
SELECT name FROM customers c
WHERE EXISTS (SELECT 1 FROM orders o WHERE o.customer = c.id AND o.total > c.credit);
EXPLAIN SELECT name FROM customers c
WHERE EXISTS (SELECT 1 FROM orders o WHERE o.customer = c.id AND o.total > c.credit);
UPDATE customers SET credit = (SELECT SUM(total) FROM orders WHERE orders.customer = customers.id)
RETURNING name, credit;
