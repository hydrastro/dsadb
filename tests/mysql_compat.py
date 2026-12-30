#!/usr/bin/env python3
"""MySQL's dumps and dialect, and quoted strings with no type.

* Column types as MySQL writes them (DATETIME, TINYTEXT .. LONGTEXT,
  LONGBLOB, JSON, YEAR, BIT(n), SET, display widths, UNSIGNED, ZEROFILL,
  CHARACTER SET ascii), quoted defaults of typed columns, and ON UPDATE
  CURRENT_TIMESTAMP against a Python model of MySQL's rule.
* Executable comments, SET sql_mode (backslash escapes, "strings",
  _binary, 0x.., b'..', # comments), PostgreSQL's
  standard_conforming_strings, empty statements.
* SET FOREIGN_KEY_CHECKS = 0: keys of tables created meanwhile wait for
  their parents and are checked when the checks come back.
* CREATE ALGORITHM = ... DEFINER = ... SQL SECURITY ... VIEW, ALTER TABLE
  ... DISABLE KEYS, KEY name beside CONSTRAINT name.
* Untyped string literals beside numbers, booleans, datetimes and intervals
  (comparisons, IN, BETWEEN, arithmetic, COALESCE, assignments), against
  the same queries written with typed literals.
* JSON_TABLE's examples of MySQL's documentation.
* A mysqldump file loaded through the command line tool.

Usage: mysql_compat.py DSADB_MODULE.so DSADB_CLI
"""
import decimal
import importlib.util
import os
import random
import subprocess
import sys
import tempfile


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def raises(dsadb, db, sql, state=None, text=None):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        assert state is None or e.sqlstate == state, (sql, str(e), e.sqlstate, state)
        assert text is None or text in str(e), (sql, str(e), text)
        return
    raise AssertionError("expected an error: " + sql)


def types_and_defaults(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE m (a datetime, b datetime(3), c mediumtext, d longtext, e tinytext, f longblob, "
               "g json, h year, i bit(1), j set('x','y'), k decimal(10,2) unsigned, l tinyint(1), "
               "m bigint unsigned, n int unsigned, o smallint unsigned zerofill, p float(7,4), q double(10,2), "
               "r int(11), s char(36) CHARACTER SET ascii, t bit(8), u mediumint(9) NOT NULL DEFAULT '0', "
               "v varchar(10) CHARACTER SET latin1 COLLATE latin1_swedish_ci, w tinyblob, x int signed, "
               "y double precision, z mediumblob)")
    rows = db.execute("SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 'm' "
                      "ORDER BY ordinal_position")
    expected = {
        "a": "timestamp without time zone", "b": "timestamp without time zone", "c": "text", "d": "text",
        "e": "text", "f": "binary large object", "g": "json", "h": "smallint", "i": "bigint", "j": "text",
        "k": "decimal", "l": "smallint", "m": "bigint", "n": "bigint", "o": "integer",
        "p": "double precision", "q": "double precision", "r": "integer", "s": "character", "t": "bigint",
        "u": "integer", "v": "character varying", "w": "binary large object", "x": "integer",
        "y": "double precision", "z": "binary large object",
    }
    assert dict(rows) == expected, rows
    precision = db.execute("SELECT column_name, datetime_precision FROM information_schema.columns "
                           "WHERE table_name = 'm' AND column_name IN ('a', 'b') ORDER BY 1")
    assert precision == [("a", 0), ("b", 3)], precision
    # DATETIME has whole seconds, rounded as MySQL rounds them.
    assert db.execute("SELECT CAST('2024-01-02 03:04:05.678' AS datetime), "
                      "CAST('2024-01-02 03:04:05.678' AS datetime(3))") == \
        [("2024-01-02 03:04:06", "2024-01-02 03:04:05.678")]
    # An unsigned INT holds 4294967295; BIT(64) is out of range past 64.
    db.execute("INSERT INTO m (n, u) VALUES (4294967295, 1)")
    assert db.execute("SELECT n FROM m") == [(4294967295,)]
    raises(dsadb, db, "CREATE TABLE bad (b bit(65))")
    raises(dsadb, db, "CREATE TABLE bad (b char(3) CHARACTER SET klingon)", text="character set")
    # Quoted defaults of typed columns are read as the column's type.
    db.execute("CREATE TABLE d (a int DEFAULT '5', b date DEFAULT '2024-01-01', c decimal(5,2) DEFAULT '1.505', "
               "e boolean DEFAULT 'yes', f timestamp DEFAULT '2024-01-01', g text DEFAULT '7', "
               "h smallint DEFAULT '-3', i interval day to second DEFAULT '2 hours', j double DEFAULT '1e3')")
    db.execute("INSERT INTO d DEFAULT VALUES")
    row = db.execute("SELECT * FROM d")[0]
    assert row == (5, "2024-01-01", decimal.Decimal("1.51"), True, "2024-01-01 00:00:00", "7", -3,
                   "02:00:00", 1000.0), row
    raises(dsadb, db, "CREATE TABLE bad (a smallint DEFAULT '99999')")
    raises(dsadb, db, "CREATE TABLE bad (a int DEFAULT 'abc')", state="22P02")
    raises(dsadb, db, "CREATE TABLE bad (a date DEFAULT '2024-02-30')")
    return 12


def on_update(dsadb):
    """ON UPDATE CURRENT_TIMESTAMP: set when an UPDATE changes another
    column and leaves the column unassigned (or assigns its old value)."""
    db = dsadb.connect()
    db.execute("CREATE TABLE ou (id INT PRIMARY KEY, a INT, b TEXT, "
               "upd datetime DEFAULT NULL ON UPDATE CURRENT_TIMESTAMP, "
               "ts timestamp(3) NULL DEFAULT NULL ON UPDATE CURRENT_TIMESTAMP(3))")
    names = db.execute("SELECT trigger_name FROM information_schema.triggers "
                       "WHERE event_object_table = 'ou' ORDER BY 1")
    assert names == [("ou_ts_on_update",), ("ou_upd_on_update",)], names
    rng = random.Random(7)
    model = {}
    for i in range(1, 21):
        db.execute("INSERT INTO ou (id, a, b) VALUES (?, ?, ?)", (i, i % 3, "x"))
        model[i] = [i % 3, "x", None]
    checks = 0
    for step in range(200):
        i = rng.randint(1, 20)
        kind = rng.randrange(4)
        if kind == 0:
            a = rng.randrange(3)
            db.execute("UPDATE ou SET a = ? WHERE id = ?", (a, i))
            if model[i][0] != a:
                model[i][2] = "set"
            model[i][0] = a
        elif kind == 1:
            b = rng.choice(["x", "y"])
            db.execute("UPDATE ou SET b = ? WHERE id = ?", (b, i))
            if model[i][1] != b:
                model[i][2] = "set"
            model[i][1] = b
        elif kind == 2:
            # An explicit new value is kept, whatever else changes; one
            # equal to the old value counts as no assignment (the trigger
            # sees no difference).
            db.execute("UPDATE ou SET upd = '2000-01-01 00:00:00', a = a + 1 WHERE id = ?", (i,))
            model[i][0] += 1
            model[i][2] = "set" if model[i][2] == "2000-01-01 00:00:00" else "2000-01-01 00:00:00"
        else:
            # Nothing changes: nothing is set.
            db.execute("UPDATE ou SET a = a, b = b WHERE id = ?", (i,))
        got = db.execute("SELECT a, b, upd FROM ou WHERE id = ?", (i,))[0]
        assert got[0] == model[i][0] and got[1] == model[i][1], (got, model[i])
        if model[i][2] is None:
            assert got[2] is None, (step, got, model[i])
        elif model[i][2] == "set":
            assert got[2] is not None and got[2] != "2000-01-01 00:00:00", (step, got, model[i])
            model[i][2] = got[2]
        else:
            assert got[2] == model[i][2], (step, got, model[i])
        checks += 1
    # ts follows the same rule, with milliseconds.
    assert db.execute("SELECT count(*) FROM ou WHERE ts IS NOT NULL AND upd IS NULL") == [(0,)]
    # ADD COLUMN ... ON UPDATE, and a name already taken gets a number.
    db.execute("CREATE TRIGGER ou_u2_on_update BEFORE INSERT ON ou REFERENCING NEW ROW AS n FOR EACH ROW "
               "SET n.b = n.b")
    db.execute("ALTER TABLE ou ADD COLUMN u2 timestamp ON UPDATE NOW()")
    assert db.execute("SELECT count(*) FROM information_schema.triggers "
                      "WHERE trigger_name = 'ou_u2_on_update_2'") == [(1,)]
    db.execute("UPDATE ou SET a = a + 1 WHERE id = 1")
    assert db.execute("SELECT u2 IS NOT NULL FROM ou WHERE id = 1") == [(True,)]
    assert db.execute("SELECT u2 IS NULL FROM ou WHERE id = 2") == [(True,)]
    raises(dsadb, db, "CREATE TABLE bad (x int ON UPDATE CURRENT_TIMESTAMP)", text="TIMESTAMP")
    # A one-column table has nothing else to change: no trigger.
    db.execute("CREATE TABLE lone (t timestamp ON UPDATE CURRENT_TIMESTAMP)")
    assert db.execute("SELECT count(*) FROM information_schema.triggers WHERE event_object_table = 'lone'") == [(0,)]
    return checks + 5


def comments_and_modes(dsadb):
    db = dsadb.connect()
    assert db.execute("/*!40101 SELECT 1 */") == [(1,)]
    assert db.execute("SELECT 1 /*!50000 + 1 */") == [(2,)]
    assert db.execute("SELECT 1 /*!80016 + 1 */") == [(1,)]
    assert db.execute("SELECT 1 /*M!100101 + 1 */") == [(1,)]
    assert db.execute("SELECT 1 /*! + 2 */") == [(3,)]
    assert db.execute("SELECT '/*!50000 x */'") == [("/*!50000 x */",)]
    assert db.execute("/* nothing */") == []
    assert db.execute("") == []
    assert db.execute(" ; ") == []
    # Standard strings by default.
    assert db.execute("SELECT 'a\\nb', \"x\" FROM (SELECT 1 AS \"x\") AS t") == [("a\\nb", 1)]
    db.execute("/*!40101 SET @OLD_SQL_MODE=@@SQL_MODE, SQL_MODE='NO_AUTO_VALUE_ON_ZERO' */")
    rows = db.execute("SELECT 'a\\'b', 'c\\nd', 'e\\\\f', \"dq\", 'it''s', 'x\\%y', 't\\tu', 'z\\Z'")
    assert rows == [("a'b", "c\nd", "e\\f", "dq", "it's", "x\\%y", "t\tu", "z\x1a")], rows
    rows = db.execute("SELECT _binary 'ab\\0', _utf8mb4'xy', 0x4142, b'101', X'41', _latin1 \"q\" # comment")
    assert rows == [(b"ab\x00", "xy", b"AB", 5, b"A", "q")], rows
    assert db.execute("SELECT `x` FROM (SELECT 1 AS `x`) AS `t`") == [(1,)]
    # ANSI_QUOTES: "..." names again; NO_BACKSLASH_ESCAPES: standard strings.
    db.execute("SET SESSION sql_mode = 'ANSI_QUOTES,STRICT_TRANS_TABLES'")
    assert db.execute("SELECT \"x\", 'a\\nb' FROM (SELECT 1 AS \"x\") AS t") == [(1, "a\nb")]
    db.execute("SET @@session.sql_mode = 'NO_BACKSLASH_ESCAPES,ANSI_QUOTES'")
    assert db.execute("SELECT 'a\\nb' # still MySQL's comment") == [("a\\nb",)]
    db.execute("/*!40101 SET SQL_MODE=@OLD_SQL_MODE */")
    assert db.execute("SELECT 'a\\nb'") == [("a\\nb",)]
    raises(dsadb, db, "SELECT 1 # not a comment here")
    # PostgreSQL's standard_conforming_strings.
    db.execute("SET standard_conforming_strings = off")
    assert db.execute("SELECT 'a\\tb', 'c''d', '\\x41', 'plain', E'\\101'") == [("a\tb", "c'd", "A", "plain", "A")]
    db.execute("SET standard_conforming_strings TO on")
    assert db.execute("SELECT 'a\\tb'") == [("a\\tb",)]
    # Other settings are accepted, user variables too.
    db.execute("SET NAMES utf8mb4 COLLATE utf8mb4_unicode_ci")
    db.execute("SET @a = 1, @b := 'x', @@global.max_allowed_packet = 1024, time_zone = '+00:00'")
    db.execute("SET TIME_ZONE = @OLD_TIME_ZONE")
    db.execute("SET search_path TO public")
    # A view stored under one mode reads the same under another.
    db.execute("SET sql_mode = ''")
    db.execute("CREATE VIEW esc AS SELECT 'a\\'b\\n' AS s")
    db.execute("SET sql_mode = DEFAULT")
    assert db.execute("SELECT s FROM esc") == [("a'b\n",)]
    return 30


def foreign_keys(dsadb):
    db = dsadb.connect()
    db.execute("SET FOREIGN_KEY_CHECKS = 0")
    db.execute("CREATE TABLE child (id INT PRIMARY KEY, pid INT, KEY fk_p (pid), "
               "CONSTRAINT fk_p FOREIGN KEY (pid) REFERENCES parent (id) ON DELETE CASCADE)")
    db.execute("CREATE TABLE child2 (id INT PRIMARY KEY, pid INT REFERENCES parent)")
    db.execute("INSERT INTO child VALUES (1, 10), (2, 20), (3, NULL)")
    db.execute("INSERT INTO child2 VALUES (1, 10)")
    db.execute("CREATE TABLE parent (id INT PRIMARY KEY)")
    db.execute("INSERT INTO parent VALUES (10)")
    assert db.execute("SELECT count(*) FROM information_schema.table_constraints "
                      "WHERE constraint_type = 'FOREIGN KEY'") == [(0,)]
    # Row 2 references no parent: the key is refused and stays waiting.
    raises(dsadb, db, "SET FOREIGN_KEY_CHECKS = 1", state="23503")
    db.execute("INSERT INTO parent VALUES (20)")
    db.execute("SET FOREIGN_KEY_CHECKS = ON")
    keys = db.execute("SELECT table_name, constraint_name FROM information_schema.table_constraints "
                      "WHERE constraint_type = 'FOREIGN KEY' ORDER BY 1")
    assert keys == [("child", "fk_p"), ("child2", "child2_pid_fkey")], keys
    db.execute("DELETE FROM parent WHERE id = 20")
    assert db.execute("SELECT id FROM child ORDER BY id") == [(1,), (3,)]
    raises(dsadb, db, "DELETE FROM parent WHERE id = 10", state="23503")
    raises(dsadb, db, "INSERT INTO child VALUES (4, 99)", state="23503")
    # A waiting key of a table dropped meanwhile is forgotten.
    db.execute("SET FOREIGN_KEY_CHECKS = 0")
    db.execute("CREATE TABLE gone (x INT REFERENCES nowhere)")
    db.execute("DROP TABLE gone")
    db.execute("SET FOREIGN_KEY_CHECKS = 1")
    # The index beside a constraint of its name.
    db.execute("CREATE TABLE p2 (id INT PRIMARY KEY)")
    db.execute("CREATE TABLE c2 (id INT PRIMARY KEY, pid INT, KEY fk_x (pid), "
               "CONSTRAINT fk_x FOREIGN KEY (pid) REFERENCES p2 (id))")
    db.execute("ALTER TABLE c2 DISABLE KEYS")
    db.execute("ALTER TABLE c2 ENABLE KEYS")
    return 10


def views(dsadb):
    db = dsadb.connect()
    db.execute("CREATE ALGORITHM=UNDEFINED DEFINER=`root`@`localhost` SQL SECURITY DEFINER VIEW v1 AS SELECT 1 AS a")
    db.execute("CREATE OR REPLACE ALGORITHM=MERGE DEFINER=CURRENT_USER SQL SECURITY INVOKER VIEW v1 AS SELECT 2 AS a")
    db.execute("CREATE DEFINER='admin'@'%' VIEW v2 AS SELECT a + 1 AS b FROM v1")
    assert db.execute("SELECT a, b FROM v1, v2") == [(2, 3)]
    raises(dsadb, db, "CREATE ALGORITHM=FAST VIEW v3 AS SELECT 1")
    return 2


def triggers(dsadb):
    """Triggers as SQLite and MySQL write them."""
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INT PRIMARY KEY, a INT, b TEXT)")
    db.execute("CREATE TABLE log (msg TEXT)")
    db.execute("CREATE TRIGGER t_ins AFTER INSERT ON t BEGIN INSERT INTO log VALUES ('ins ' || new.b); END")
    db.execute("CREATE TRIGGER t_del AFTER DELETE ON t WHEN old.a > 1 BEGIN INSERT INTO log VALUES ('del ' || old.b); END")
    db.execute("CREATE TRIGGER t_stmt AFTER INSERT ON t BEGIN INSERT INTO log VALUES ('stmt'); END")
    db.execute("CREATE TRIGGER t_up BEFORE INSERT ON t FOR EACH ROW SET NEW.b = upper(NEW.b)")
    db.execute("CREATE TRIGGER t_two AFTER UPDATE ON t FOR EACH ROW BEGIN INSERT INTO log VALUES ('u1'); "
               "INSERT INTO log VALUES ('u2 ' || NEW.a); END")
    db.execute("INSERT INTO t VALUES (9, 1, 'q'), (10, 5, 'r')")
    db.execute("UPDATE t SET a = a + 1 WHERE id = 9")
    db.execute("DELETE FROM t WHERE id >= 9")
    rows = [r[0] for r in db.execute("SELECT msg FROM log")]
    assert rows == ["ins Q", "ins R", "stmt", "u1", "u2 2", "del Q", "del R"], rows
    kinds = db.execute("SELECT trigger_name, action_orientation, action_condition FROM information_schema.triggers "
                       "ORDER BY 1")
    assert kinds == [("t_del", "ROW", "old.a > 1"), ("t_ins", "ROW", None), ("t_stmt", "STATEMENT", None),
                     ("t_two", "ROW", None), ("t_up", "ROW", None)], kinds
    return 2


def untyped(dsadb):
    """Each query with quoted strings, against the same query with typed
    literals."""
    db = dsadb.connect()
    db.execute("CREATE TABLE u (id INT PRIMARY KEY, d date, t timestamp, z timestamptz, n int, x decimal(8,2), "
               "f double precision, b boolean, i interval day to second, s text, g bigint)")
    rng = random.Random(11)
    for k in range(1, 41):
        db.execute("INSERT INTO u VALUES (%d, '2024-%02d-%02d', '2024-01-%02d %02d:00:00', '2024-01-01 00:00:00', "
                   "'%d', '%d.%02d', '%d.5', '%s', '%d hours', 's%d', '%d')"
                   % (k, rng.randint(1, 12), rng.randint(1, 28), rng.randint(1, 28), rng.randint(0, 23),
                      rng.randint(-50, 50), rng.randint(0, 99), rng.randint(0, 99), rng.randint(0, 99),
                      rng.choice(["t", "f", "yes", "no", "on", "off", "1", "0"]), rng.randint(0, 48), k,
                      rng.randint(-10**12, 10**12)))
    checks = 0
    for _ in range(300):
        day = "2024-%02d-%02d" % (rng.randint(1, 12), rng.randint(1, 28))
        hour = "2024-01-%02d %02d:00:00" % (rng.randint(1, 28), rng.randint(0, 23))
        num = rng.randint(-50, 50)
        dec = "%d.%02d" % (rng.randint(-20, 99), rng.randint(0, 99))
        hrs = rng.randint(0, 48)
        op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
        pairs = [
            ("d %s '%s'" % (op, day), "d %s DATE '%s'" % (op, day)),
            ("t %s '%s'" % (op, hour), "t %s TIMESTAMP '%s'" % (op, hour)),
            ("t %s '%s'" % (op, day), "t %s TIMESTAMP '%s 00:00:00'" % (op, day)),
            ("'%s' %s d" % (day, op), "DATE '%s' %s d" % (day, op)),
            ("n %s '%d'" % (op, num), "n %s %d" % (op, num)),
            ("x %s '%s'" % (op, dec), "x %s %s" % (op, dec)),
            ("f %s ' %s '" % (op, dec), "f %s %s" % (op, dec)),
            ("i %s '%d hours'" % (op, hrs), "i %s INTERVAL '%d' HOUR" % (op, hrs)),
            ("b = 'yes'", "b = TRUE"),
            ("b <> 'off'", "b <> FALSE"),
            ("n IN ('%d', '%d', '7')" % (num, num + 1), "n IN (%d, %d, 7)" % (num, num + 1)),
            ("d BETWEEN '%s' AND '2024-12-31'" % day, "d BETWEEN DATE '%s' AND DATE '2024-12-31'" % day),
            ("n + '1' > '%d'" % num, "n + 1 > %d" % num),
            ("COALESCE(NULL, x, '0') %s '%s'" % (op, dec), "COALESCE(NULL, x, 0) %s %s" % (op, dec)),
            ("g %s '%d'" % (op, rng.randint(-10**12, 10**12)), None),
            ("s %s 's%d'" % (op, rng.randint(1, 40)), None),
        ]
        where, typed = rng.choice(pairs)
        got = db.execute("SELECT id FROM u WHERE %s ORDER BY id" % where)
        if typed is not None:
            want = db.execute("SELECT id FROM u WHERE %s ORDER BY id" % typed)
            assert got == want, (where, typed, got, want)
        checks += 1
    # BIGINT values read from strings keep their digits.
    db.execute("UPDATE u SET g = '9000000000123', n = '-2147483648' WHERE id = 2")
    assert db.execute("SELECT g, n, g = '9000000000123', g > '9000000000122' FROM u WHERE id = 2") == \
        [(9000000000123, -2147483648, True, True)]
    db.execute("CREATE TABLE bits (b bit(16))")
    db.execute("SET sql_mode = ''")
    db.execute("INSERT INTO bits VALUES (_binary '\\0\\0'), (_binary 'AB'), (b'1000000001')")
    db.execute("SET sql_mode = DEFAULT")
    assert db.execute("SELECT b FROM bits ORDER BY b") == [(0,), (513,), (16706,)]
    # Assignments: UPDATE SET, ON CONFLICT DO UPDATE, MySQL's ON DUPLICATE KEY UPDATE.
    db.execute("UPDATE u SET d = '2030-01-01', n = '5', b = 'false', i = '1 day' WHERE id = 1")
    assert db.execute("SELECT d, n, b, i FROM u WHERE id = 1") == [("2030-01-01", 5, False, "1 00:00:00")]
    db.execute("CREATE TABLE kv (k int PRIMARY KEY, v date)")
    db.execute("INSERT INTO kv VALUES ('1', '2024-01-01') ON CONFLICT (k) DO UPDATE SET v = '2025-01-01'")
    db.execute("INSERT INTO kv VALUES ('1', '2024-01-01') ON CONFLICT (k) DO UPDATE SET v = '2025-01-01'")
    db.execute("INSERT INTO kv VALUES (1, '2024-01-01') ON DUPLICATE KEY UPDATE v = '2026-06-06'")
    assert db.execute("SELECT * FROM kv") == [(1, "2026-06-06")]
    assert db.execute("SELECT '2' * 3, 2 + '0.5', NULLIF(3, '3'), GREATEST(DATE '2024-01-01', '2024-06-01')") == \
        [(6, decimal.Decimal("2.5"), None, "2024-06-01")]
    # A text column keeps text comparisons; a typed string stays typed.
    assert db.execute("SELECT count(*) FROM u WHERE s = 's1' OR s <= 's10'") == [(2,)]
    raises(dsadb, db, "SELECT CAST('1' AS VARCHAR(3)) = 1", state="42804")
    raises(dsadb, db, "SELECT * FROM u WHERE n = 'abc'", state="22P02")
    raises(dsadb, db, "SELECT * FROM u WHERE d = '2024-02-30'")
    raises(dsadb, db, "SELECT * FROM u WHERE b = 'maybe'")
    raises(dsadb, db, "UPDATE u SET n = '1.5.2'", state="22P02")
    return checks + 9


DUMP = r"""-- MySQL dump 10.13  Distrib 8.0.36, for Linux (x86_64)
--
-- Host: localhost    Database: shop
-- ------------------------------------------------------
-- Server version	8.0.36

/*!40101 SET @OLD_CHARACTER_SET_CLIENT=@@CHARACTER_SET_CLIENT */;
/*!40101 SET @OLD_CHARACTER_SET_RESULTS=@@CHARACTER_SET_RESULTS */;
/*!40101 SET @OLD_COLLATION_CONNECTION=@@COLLATION_CONNECTION */;
/*!50503 SET NAMES utf8mb4 */;
/*!40103 SET @OLD_TIME_ZONE=@@TIME_ZONE */;
/*!40103 SET TIME_ZONE='+00:00' */;
/*!40014 SET @OLD_UNIQUE_CHECKS=@@UNIQUE_CHECKS, UNIQUE_CHECKS=0 */;
/*!40014 SET @OLD_FOREIGN_KEY_CHECKS=@@FOREIGN_KEY_CHECKS, FOREIGN_KEY_CHECKS=0 */;
/*!40101 SET @OLD_SQL_MODE=@@SQL_MODE, SQL_MODE='NO_AUTO_VALUE_ON_ZERO' */;
/*!40111 SET @OLD_SQL_NOTES=@@SQL_NOTES, SQL_NOTES=0 */;

--
-- Table structure for table `orders`
--

DROP TABLE IF EXISTS `orders`;
/*!40101 SET @saved_cs_client     = @@character_set_client */;
/*!50503 SET character_set_client = utf8mb4 */;
CREATE TABLE `orders` (
  `id` bigint NOT NULL AUTO_INCREMENT,
  `user_id` int NOT NULL,
  `total` decimal(12,2) NOT NULL,
  `note` varchar(200) CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci DEFAULT NULL,
  `created` datetime NOT NULL DEFAULT CURRENT_TIMESTAMP,
  `flag` bit(1) NOT NULL DEFAULT b'0',
  PRIMARY KEY (`id`),
  KEY `fk_user` (`user_id`),
  CONSTRAINT `fk_user` FOREIGN KEY (`user_id`) REFERENCES `users` (`id`) ON DELETE CASCADE
) ENGINE=InnoDB AUTO_INCREMENT=4 DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
/*!40101 SET character_set_client = @saved_cs_client */;

--
-- Dumping data for table `orders`
--

LOCK TABLES `orders` WRITE;
/*!40000 ALTER TABLE `orders` DISABLE KEYS */;
INSERT INTO `orders` VALUES (1,1,9.99,'first; with \'quotes\' and \"dq\"','2024-01-01 10:00:00',_binary '\0'),(2,2,1.00,NULL,'2024-01-02 11:00:00',_binary '<SOH>'),(3,1,5.50,'line1\nline2\\path','2024-01-03 12:00:00',_binary '\0');
/*!40000 ALTER TABLE `orders` ENABLE KEYS */;
UNLOCK TABLES;

--
-- Table structure for table `users`
--

DROP TABLE IF EXISTS `users`;
/*!40101 SET @saved_cs_client     = @@character_set_client */;
/*!50503 SET character_set_client = utf8mb4 */;
CREATE TABLE `users` (
  `id` int NOT NULL AUTO_INCREMENT,
  `email` varchar(255) COLLATE utf8mb4_unicode_ci NOT NULL,
  `name` varchar(100) DEFAULT NULL,
  `created_at` timestamp NULL DEFAULT CURRENT_TIMESTAMP,
  `updated_at` datetime DEFAULT NULL ON UPDATE CURRENT_TIMESTAMP,
  `status` enum('active','disabled') NOT NULL DEFAULT 'active',
  `score` decimal(10,2) unsigned DEFAULT '0.00',
  `flags` tinyint(1) NOT NULL DEFAULT '0',
  `bio` mediumtext,
  `avatar` blob,
  `rating` double DEFAULT NULL,
  `small` smallint unsigned zerofill DEFAULT NULL,
  `big` bigint unsigned NOT NULL DEFAULT '0',
  `ip` int unsigned DEFAULT NULL,
  `data` json DEFAULT NULL,
  `born` year DEFAULT NULL,
  `tags` set('a','b','c') DEFAULT NULL,
  PRIMARY KEY (`id`),
  UNIQUE KEY `email` (`email`),
  KEY `idx_name` (`name`(20)),
  KEY `idx_created` (`created_at`) USING BTREE,
  FULLTEXT KEY `ft_bio` (`bio`)
) ENGINE=InnoDB AUTO_INCREMENT=3 DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci COMMENT='people';
/*!40101 SET character_set_client = @saved_cs_client */;

LOCK TABLES `users` WRITE;
/*!40000 ALTER TABLE `users` DISABLE KEYS */;
INSERT INTO `users` VALUES (1,'a@b.com','Ann','2024-01-01 00:00:00',NULL,'active',1.50,1,'hello\nworld',NULL,2.5,7,123,NULL,NULL,1990,'a,b'),(2,'c@d.com','Bob \'B\'','2024-01-02 10:20:30','2024-01-03 00:00:00','disabled',0.00,0,NULL,_binary 'abc\0\Z',NULL,NULL,0,3232235777,'{\"a\": 1}',NULL,NULL);
/*!40000 ALTER TABLE `users` ENABLE KEYS */;
UNLOCK TABLES;

--
-- Temporary view structure for view `big_orders`
--

DROP TABLE IF EXISTS `big_orders`;
/*!50001 DROP VIEW IF EXISTS `big_orders`*/;
SET @saved_cs_client     = @@character_set_client;
/*!50503 SET character_set_client = utf8mb4 */;
/*!50001 CREATE VIEW `big_orders` AS SELECT
 1 AS `id`,
 1 AS `total`*/;
SET character_set_client = @saved_cs_client;

--
-- Final view structure for view `big_orders`
--

/*!50001 DROP VIEW IF EXISTS `big_orders`*/;
/*!50001 SET @saved_cs_client          = @@character_set_client */;
/*!50001 SET @saved_cs_results         = @@character_set_results */;
/*!50001 SET @saved_col_connection     = @@collation_connection */;
/*!50001 SET character_set_client      = utf8mb4 */;
/*!50001 SET character_set_results     = utf8mb4 */;
/*!50001 SET collation_connection      = utf8mb4_0900_ai_ci */;
/*!50001 CREATE ALGORITHM=UNDEFINED */
/*!50013 DEFINER=`root`@`localhost` SQL SECURITY DEFINER */
/*!50001 VIEW `big_orders` AS select `orders`.`id` AS `id`,`orders`.`total` AS `total` from `orders` where (`orders`.`total` > 2) */;
/*!50001 SET character_set_client      = @saved_cs_client */;
/*!50001 SET character_set_results     = @saved_cs_results */;
/*!50001 SET collation_connection      = @saved_col_connection */;
/*!40103 SET TIME_ZONE=@OLD_TIME_ZONE */;

/*!40101 SET SQL_MODE=@OLD_SQL_MODE */;
/*!40014 SET FOREIGN_KEY_CHECKS=@OLD_FOREIGN_KEY_CHECKS */;
/*!40014 SET UNIQUE_CHECKS=@OLD_UNIQUE_CHECKS */;
/*!40101 SET CHARACTER_SET_CLIENT=@OLD_CHARACTER_SET_CLIENT */;
/*!40101 SET CHARACTER_SET_RESULTS=@OLD_CHARACTER_SET_RESULTS */;
/*!40101 SET COLLATION_CONNECTION=@OLD_COLLATION_CONNECTION */;
/*!40111 SET SQL_NOTES=@OLD_SQL_NOTES */;

-- Dump completed on 2024-06-01 12:00:00
"""

QUERIES = """
SELECT u.name, count(o.id) AS n, sum(o.total) AS total FROM users u JOIN orders o ON o.user_id = u.id GROUP BY u.name ORDER BY 1;
SELECT id, octet_length(note) AS bytes, position('\\' IN note) AS slash, flag FROM orders ORDER BY id;
SELECT id, octet_length(bio) AS bio, octet_length(avatar) AS avatar, data, tags, born FROM users ORDER BY id;
SELECT * FROM big_orders ORDER BY id;
SELECT constraint_name, constraint_type FROM information_schema.table_constraints WHERE table_name = 'orders' ORDER BY 1;
SELECT octet_length('a\\nb') AS standard_again;
DELETE FROM users WHERE id = 2;
SELECT count(*) AS left_over FROM orders;
UPDATE users SET name = 'Anna' WHERE id = 1;
SELECT updated_at IS NOT NULL AS stamped FROM users;
"""

EXPECTED = """OK 3
OK 2
name	n	total
Ann	2	15.49
Bob 'B'	1	1.00
id	bytes	slash	flag
1	29	0	0
2	NULL	NULL	1
3	16	12	0
id	bio	avatar	data	tags	born
1	11	NULL	NULL	a,b	1990
2	NULL	5	{"a": 1}	NULL	NULL
id	total
1	9.99
3	5.50
constraint_name	constraint_type
fk_user	FOREIGN KEY
orders_pkey	PRIMARY KEY
standard_again
4
OK 1
left_over
2
OK 1
stamped
TRUE
"""


def dump(cli):
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "dump.sql")
        with open(path, "w") as f:
            # mysqldump writes a BIT(1) of 1 as the byte itself.
            f.write(DUMP.replace("<SOH>", "\x01") + QUERIES)
        with open(path) as f:
            out = subprocess.run([cli], stdin=f, capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
    lines = [line for line in out.stdout.splitlines() if line != "OK 0"]
    want = EXPECTED.splitlines()
    assert lines == want, "\n".join(lines)
    # In MySQL's mode the tool splits statements past \' and \\ in strings.
    out = subprocess.run([cli, "-e", "SET sql_mode = ''; SELECT 'a;\\'b' AS x; SELECT \"c;\\\"d\" AS y; "
                          "SET sql_mode = DEFAULT; SELECT 'e\\' AS z"], capture_output=True, text=True)
    assert out.returncode == 0, out
    assert out.stdout.split("\n") == ["OK 0", "x", "a;'b", "y", 'c;"d', "OK 0", "z", "e\\\\", ""], out.stdout
    return 2


def json_table(dsadb):
    """JSON_TABLE as MySQL's documentation shows it, "strings" and all."""
    db = dsadb.connect()
    db.execute("SET sql_mode = ''")
    cases = [
        ("""SELECT * FROM JSON_TABLE('[{"x":2,"y":"8"},{"x":"3","y":"7"},{"x":"4","y":6}]', "$[1]" COLUMNS(
            xval VARCHAR(100) PATH "$.x", yval VARCHAR(100) PATH "$.y")) AS jt1""", [("3", "7")]),
        ("""SELECT * FROM JSON_TABLE('[{"a":"3"},{"a":2},{"b":1},{"a":0},{"a":[1,2]}]', "$[*]" COLUMNS(
            rowid FOR ORDINALITY, ac VARCHAR(100) PATH "$.a" DEFAULT '111' ON EMPTY DEFAULT '999' ON ERROR,
            aj JSON PATH "$.a" DEFAULT '{"x": 333}' ON EMPTY, bx INT EXISTS PATH "$.b")) AS tt""",
         [(1, "3", '"3"', 0), (2, "2", "2", 0), (3, "111", '{"x": 333}', 1), (4, "0", "0", 0),
          (5, "999", "[1, 2]", 0)]),
        ("""SELECT * FROM JSON_TABLE('[ {"a": 1, "b": [11,111]}, {"a": 2, "b": [22,222]}, {"a":3}]', '$[*]'
            COLUMNS(a INT PATH '$.a', NESTED PATH '$.b[*]' COLUMNS (b INT PATH '$'))) AS jt WHERE b IS NOT NULL""",
         [(1, 11), (1, 111), (2, 22), (2, 222)]),
        ("""SELECT * FROM JSON_TABLE('[{"a": 1, "b": [11,111]}, {"a": 2, "b": [22,222]}]', '$[*]' COLUMNS(
            a INT PATH '$.a', NESTED PATH '$.b[*]' COLUMNS (b1 INT PATH '$'),
            NESTED PATH '$.b[*]' COLUMNS (b2 INT PATH '$'))) AS jt""",
         [(1, 11, None), (1, 111, None), (1, None, 11), (1, None, 111), (2, 22, None), (2, 222, None),
          (2, None, 22), (2, None, 222)]),
    ]
    for sql, want in cases:
        got = db.execute(sql)
        assert got == want, (sql, got, want)
    db.execute("SET sql_mode = DEFAULT")
    db.close()
    return len(cases)


def main():
    dsadb = load(sys.argv[1])
    cli = sys.argv[2]
    checks = types_and_defaults(dsadb)
    checks += json_table(dsadb)
    checks += on_update(dsadb)
    checks += comments_and_modes(dsadb)
    checks += foreign_keys(dsadb)
    checks += views(dsadb)
    checks += triggers(dsadb)
    checks += untyped(dsadb)
    checks += dump(cli)
    print("MySQL dialect and untyped literal checks passed: %d" % checks)


if __name__ == "__main__":
    main()
