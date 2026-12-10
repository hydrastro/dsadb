-- Walk an org chart and a graph with WITH RECURSIVE.
CREATE TABLE staff(id INTEGER PRIMARY KEY, name TEXT, boss INTEGER);
INSERT INTO staff VALUES (1, 'Ada', NULL), (2, 'Bob', 1), (3, 'Cy', 1), (4, 'Dee', 2), (5, 'Eve', 4);

-- Every reporting chain from the top, with its depth.
WITH RECURSIVE chain(id, path, depth) AS (
  SELECT id, name, 0 FROM staff WHERE boss IS NULL
  UNION ALL
  SELECT s.id, c.path || ' > ' || s.name, c.depth + 1
  FROM staff s, chain c WHERE s.boss = c.id
)
SELECT path, depth FROM chain ORDER BY path;

-- Reachability in a graph with a cycle: UNION stops at rows already seen.
CREATE TABLE links(a INTEGER, b INTEGER);
INSERT INTO links VALUES (1, 2), (2, 3), (3, 1), (3, 4), (6, 7);
WITH RECURSIVE reach(node) AS (
  SELECT 1 UNION SELECT l.b FROM links l JOIN reach r ON l.a = r.node
)
SELECT node FROM reach ORDER BY node;

-- A LIMIT inside the definition bounds the recursion itself.
WITH RECURSIVE powers(n) AS (SELECT 1 UNION ALL SELECT n * 2 FROM powers LIMIT 11)
SELECT MAX(n) AS largest FROM powers;
