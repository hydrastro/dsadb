CREATE TABLE public.jobs (id INTEGER PRIMARY KEY, label VARCHAR(32) DEFAULT 'queued');
INSERT INTO jobs(id) VALUES (10),(20);

BEGIN;
ALTER TABLE jobs RENAME TO tasks;
ALTER TABLE tasks RENAME COLUMN label TO status;
SAVEPOINT before_clear;
TRUNCATE TABLE tasks RESTART IDENTITY;
INSERT INTO tasks(id) VALUES (99);
SELECT ROW_ID() AS rid, id, status FROM tasks;
ROLLBACK TO before_clear;
COMMIT;

SELECT c.table_name, c.column_name, c.data_type, c.column_default,
       k.constraint_name
FROM information_schema.columns AS c
LEFT JOIN information_schema.key_column_usage AS k USING (table_name, column_name)
ORDER BY c.table_name, c.ordinal_position;

SELECT ROW_ID() AS rid, id, status FROM tasks ORDER BY rid;
