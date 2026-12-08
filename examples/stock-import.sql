CREATE TABLE stock(
    id SMALLINT PRIMARY KEY,
    depot CHAR(3),
    item VARCHAR(32),
    quantity INTEGER,
    revision SMALLINT
);

INSERT INTO stock VALUES (7,'MI','caffè',10,1);
INSERT INTO stock VALUES (7,'MI','caffè',3,2),
                         (7,'MI','caffè',90,1),
                         (8,'TO','tè',4,1)
ON CONFLICT(id) DO UPDATE
SET quantity = quantity + excluded.quantity, revision = excluded.revision
WHERE excluded.revision > stock.revision;

SELECT id, depot, SUBSTRING(item FROM 1 FOR 4) AS prefix,
       POSITION('è' IN item) AS accent, quantity, revision
FROM stock ORDER BY id;
