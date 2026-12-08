CREATE TABLE labels(id INTEGER PRIMARY KEY, label VARCHAR(2));
INSERT INTO labels VALUES(1,'é'),(2,'ok'),(1,'🐈')
ON CONFLICT(id) DO UPDATE SET label=excluded.label;
SELECT id,label,CHAR_LENGTH(label) AS chars,OCTET_LENGTH(label) AS bytes
FROM labels ORDER BY id;
