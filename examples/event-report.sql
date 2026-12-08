CREATE TABLE events (
    id BIGINT PRIMARY KEY,
    started TIMESTAMP(6) NOT NULL,
    finished TIMESTAMP(6) NOT NULL,
    recorded TIMESTAMP(3) NOT NULL DEFAULT CURRENT_TIMESTAMP
);

INSERT INTO events (id, started, finished) VALUES
    (1, TIMESTAMP '2024-02-29 23:59:59.9995', TIMESTAMP '2024-03-01 00:00:00.001'),
    (2, TIMESTAMP '2024-03-01 09:00:00', TIMESTAMP '2024-03-01 09:00:02.500'),
    (3, DATE '2024-03-04', TIMESTAMP '2024-03-04 00:00:01.250');

SELECT DATE_TRUNC('week', started) AS week_start,
       COUNT(*) AS events,
       SUM(TIMESTAMPDIFF(MICROSECOND, started, finished)) AS elapsed_us
FROM events
GROUP BY DATE_TRUNC('week', started)
ORDER BY week_start;

SELECT id, CAST(started AS DATE) AS event_date,
       EXTRACT(ISOYEAR FROM started) AS iso_year,
       EXTRACT(WEEK FROM started) AS iso_week,
       TIMESTAMPADD(MONTH, 1, started) AS next_month
FROM events
ORDER BY id;
