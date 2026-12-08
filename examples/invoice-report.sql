CREATE TABLE invoices(
    id BIGINT PRIMARY KEY,
    region INTEGER NOT NULL DEFAULT 1,
    amount DECIMAL(12,2) NOT NULL DEFAULT 0.00,
    posted BOOLEAN NOT NULL DEFAULT TRUE
);
CREATE TABLE regions(region BIGINT PRIMARY KEY, label VARCHAR(24));
INSERT INTO regions VALUES (1,'North'), (2,'South'), (3,'West');

INSERT INTO invoices(id,amount) VALUES (9000000001,12.25),(9000000002,19.75);
INSERT INTO invoices VALUES (9000000003,2,DEFAULT,DEFAULT);
INSERT INTO invoices VALUES (9000000003,2,7.50,TRUE)
ON CONFLICT(id) DO UPDATE SET amount=excluded.amount, posted=DEFAULT;

SELECT region, label, COUNT(invoices.id) AS invoice_count,
       ROUND(AVG(amount) FILTER (WHERE posted),2) AS mean_amount
FROM regions LEFT JOIN invoices USING(region)
GROUP BY region,label ORDER BY region;
