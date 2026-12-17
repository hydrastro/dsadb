-- U01. Run once in an empty scratch database. This script uses standard
-- relational operations only. Each scenario is an explicit input image.
CREATE TABLE trial (
  scenario INTEGER PRIMARY KEY, tenant INTEGER, view_at INTEGER,
  valid_at INTEGER, max_price INTEGER, k INTEGER, local_hide INTEGER
);
INSERT INTO trial VALUES
  (1,1,10,5,500,2,0),
  (2,1,12,5,500,2,0),
  (3,1,10,5,500,2,2),
  (4,1,10,5,500,2,0),
  (5,1,10,7,500,20,0),
  (6,1,10,5,50,20,0),
  (7,1,10,5,500,20,0);
CREATE TABLE vertex (vid INTEGER PRIMARY KEY, permitted INTEGER);
INSERT INTO vertex VALUES (1,1),(2,1),(3,1),(4,1),(5,0),(6,1),(7,1),(8,1);
CREATE TABLE route (eid INTEGER PRIMARY KEY, src INTEGER, dst INTEGER, permitted INTEGER);
INSERT INTO route VALUES
  (10,1,2,1),(11,1,2,1),(12,2,3,1),(13,1,4,1),(14,4,3,1),
  (15,1,5,1),(16,5,6,1),(17,3,7,1),(18,1,8,0),(19,2,2,1);
CREATE TABLE offer (
  pid INTEGER, tenant INTEGER, supplier INTEGER, region CHAR(1),
  token_ok INTEGER, px INTEGER, py INTEGER, vx INTEGER, vy INTEGER,
  cents INTEGER, vfrom INTEGER, vto INTEGER, sfrom INTEGER, sto INTEGER,
  PRIMARY KEY(pid,sfrom)
);
INSERT INTO offer VALUES
  (1,1,2,'N',1,5,4,3,0,100,0,9,0,11),
  (1,1,2,'N',1,5,4,0,0,105,0,9,11,99),
  (2,1,3,'S',1,0,0,1,0,200,0,7,0,99),
  (3,1,4,'N',1,10,10,0,2,300,0,9,0,99),
  (4,1,2,'N',1,1,1,2,0,400,0,9,0,99),
  (5,2,2,'S',1,1,1,0,0,190,0,9,0,99),
  (6,1,6,'S',1,1,1,0,0,191,0,9,0,99),
  (7,1,7,'S',1,1,1,0,0,192,0,9,0,99),
  (8,1,8,'S',1,1,1,0,0,193,0,9,0,99),
  (9,1,2,'S',0,1,1,0,0,194,0,9,0,99),
  (10,1,2,'S',1,NULL,1,0,0,195,0,9,0,99),
  (11,1,2,'S',1,11,1,0,0,196,0,9,0,99),
  (12,1,2,'S',1,1,1,0,0,501,0,9,0,99),
  (13,1,2,'S',1,1,1,0,0,197,7,9,0,99);
WITH permitted_edges AS (
  SELECT e.src, e.dst FROM route e
  JOIN vertex a ON a.vid=e.src JOIN vertex b ON b.vid=e.dst
  WHERE a.permitted=1 AND b.permitted=1 AND e.permitted=1
), reachable AS (
  SELECT dst FROM permitted_edges WHERE src=1
  UNION ALL
  SELECT b.dst FROM permitted_edges a JOIN permitted_edges b ON a.dst=b.src WHERE a.src=1
), eligible AS (
  SELECT t.scenario, t.k, o.pid, o.region, o.cents, o.vx*o.vx+o.vy*o.vy AS d2
  FROM trial t JOIN offer o ON t.tenant=o.tenant
  WHERE t.view_at>=o.sfrom AND t.view_at<o.sto
    AND t.valid_at>=o.vfrom AND t.valid_at<o.vto
    AND o.pid<>t.local_hide AND o.cents<=t.max_price AND o.token_ok=1
    AND o.px BETWEEN 0 AND 10 AND o.py BETWEEN 0 AND 10
    AND EXISTS (SELECT 1 FROM reachable r WHERE r.dst=o.supplier)
), ranked AS (
  SELECT scenario,k,pid,region,cents,d2,
         ROW_NUMBER() OVER (PARTITION BY scenario ORDER BY d2,pid) AS pos,
         COUNT(*) OVER (PARTITION BY scenario,region) AS region_n,
         SUM(cents) OVER (PARTITION BY scenario,region) AS region_cents
  FROM eligible
)
SELECT scenario,pos,pid,d2,cents,region,region_n,region_cents
FROM ranked WHERE pos<=k ORDER BY scenario,pos;
