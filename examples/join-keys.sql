CREATE TABLE planned(batch INT, item TEXT, qty INT);
CREATE TABLE actual(item TEXT, batch INT, received INT);
INSERT INTO planned VALUES(1,'bolt',8),(1,'nut',4),(2,'nut',3);
INSERT INTO actual VALUES('bolt',1,8),('nut',1,2),('nut',3,5);
EXPLAIN SELECT * FROM planned FULL JOIN actual USING(batch,item);
SELECT * FROM planned FULL JOIN actual USING(batch,item) ORDER BY batch,item;
