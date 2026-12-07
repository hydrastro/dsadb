CREATE TABLE accounts (id INTEGER PRIMARY KEY, name TEXT NOT NULL, balance INTEGER, active BOOLEAN);
INSERT INTO accounts VALUES (1, 'Ada', 120, TRUE), (2, 'Linus', 80, TRUE), (3, 'Grace', NULL, FALSE);
SELECT id, name, balance + 10 AS projected_balance FROM accounts WHERE active AND balance >= 100;
EXPLAIN SELECT name FROM accounts WHERE id = 2;
SELECT name FROM accounts WHERE id = 2;
SELECT name, balance IS NULL AS missing_balance FROM accounts LIMIT 2 OFFSET 1;
SELECT NULL OR TRUE AS t, NULL AND FALSE AS f, NOT NULL AS unknown;
