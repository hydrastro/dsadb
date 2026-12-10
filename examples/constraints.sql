-- RETURNING and CHECK constraints (0.46.0)
CREATE TABLE stock(
  id INTEGER PRIMARY KEY,
  sku TEXT NOT NULL CHECK (CHAR_LENGTH(sku) BETWEEN 3 AND 12),
  qty INTEGER CONSTRAINT qty_nonnegative CHECK (qty >= 0),
  low INTEGER,
  high INTEGER,
  CHECK (low IS NULL OR high IS NULL OR low <= high)
);
INSERT INTO stock(id, sku, qty, low, high) VALUES
  (1, 'tea-01', 40, 10, 80),
  (2, 'cup-02', 12, NULL, 30)
RETURNING id, ROW_ID() AS row, upper(sku) AS label;
UPDATE stock SET qty = qty - 5 WHERE sku LIKE 'tea%' RETURNING id, qty;
INSERT INTO stock(id, sku, qty) VALUES (2, 'cup-02', 3)
ON CONFLICT (id) DO UPDATE SET qty = stock.qty + excluded.qty RETURNING *;
DELETE FROM stock WHERE qty < 20 RETURNING sku, qty;
SELECT constraint_name, check_clause FROM information_schema.check_constraints;
