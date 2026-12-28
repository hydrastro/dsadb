# Redis's protocol

```sh
dsadb --database ./data --serve --redis-port 6379
```

`--redis-port` adds a listener for Redis's protocol (RESP2, and RESP3
after `HELLO 3`) on the server's address. redis-cli, redis-py and the
other clients connect there, and their keys are rows of ordinary tables:
SQL reads and joins them, and the server's transactions, log, standbys
and backups keep them like any others.

```sh
redis-cli -p 6379 SET greeting hello
redis-cli -p 6379 HSET user:1 name ada lang c
redis-cli -p 6379 ZADD board 10 ada 25 grace 17 linus
```

```python
import redis

r = redis.Redis(port=6379, decode_responses=True)
with r.pipeline() as pipe:              # WATCH, MULTI and EXEC
    pipe.watch("visits")
    count = int(pipe.get("visits") or 0)
    pipe.multi()
    pipe.set("visits", count + 1)
    pipe.execute()
print(r.zrevrange("board", 0, 1, withscores=True))   # [('grace', 25.0), ('linus', 17.0)]
```

```sql
-- The same keys from psql.
SELECT convert_from(m, 'UTF8') AS player, s AS score
FROM redis.db0_zset WHERE k = 'board' ORDER BY s DESC;
```

## Where the keys are

Database *n* (`SELECT n`, 0 to 15) is the tables of the schema `redis`
whose names start `db<n>`. Each is made when first written.

| Table | Columns | Holds |
| --- | --- | --- |
| `db<n>` | `k BYTEA PRIMARY KEY`, `kind`, `v`, `until`, `n`, `lo`, `hi`, `h` | Every key: its type, a string's value, its deadline (`TIMESTAMP`, UTC; NULL for none), a collection's size, a list's first and last positions, and `crc32(k)` |
| `db<n>_hash` | `k`, `f`, `v` | A hash's fields |
| `db<n>_list` | `k`, `i`, `v` | A list's elements at the positions `lo` to `hi` of its key, in order |
| `db<n>_set` | `k`, `m` | A set's members |
| `db<n>_zset` | `k`, `m`, `s`, `inf` | A sorted set's members and scores |

SQL reads all of them and may write strings and their deadlines. A write
that adds or removes a collection's rows also keeps its key's `n` (and a
list's `lo` and `hi`, with no position missing between them), since the
commands read sizes and positions there. dsadb's DOUBLE PRECISION has no
infinities: a score of `-inf` or `+inf` is kept as -/+1.7976931348623157e308
with `inf` at -1 or 1, and members order by `(s, inf, m)`, as Redis
orders them.

## Commands

| Kind | Commands |
| --- | --- |
| Strings | GET, SET (NX, XX, GET, EX, PX, EXAT, PXAT, KEEPTTL), SETNX, SETEX, PSETEX, GETSET, GETDEL, GETEX, MGET, MSET, MSETNX, INCR, DECR, INCRBY, DECRBY, INCRBYFLOAT, APPEND, STRLEN, GETRANGE, SUBSTR, SETRANGE |
| Keys | DEL, UNLINK, EXISTS, TOUCH, TYPE, KEYS, SCAN (MATCH, COUNT, TYPE), RANDOMKEY, RENAME, RENAMENX, COPY (DB, REPLACE), EXPIRE, PEXPIRE, EXPIREAT, PEXPIREAT (NX, XX, GT, LT), TTL, PTTL, EXPIRETIME, PEXPIRETIME, PERSIST, DBSIZE, FLUSHDB, FLUSHALL, SELECT |
| Hashes | HSET, HMSET, HSETNX, HGET, HMGET, HDEL, HLEN, HEXISTS, HSTRLEN, HGETALL, HKEYS, HVALS, HINCRBY, HINCRBYFLOAT, HRANDFIELD, HSCAN |
| Lists | LPUSH, RPUSH, LPUSHX, RPUSHX, LPOP, RPOP (with counts), LLEN, LRANGE, LINDEX, LSET, LTRIM, LREM, LINSERT, LPOS, LMOVE, RPOPLPUSH, LMPOP, BLPOP, BRPOP, BLMOVE, BRPOPLPUSH, BLMPOP |
| Sets | SADD, SREM, SMEMBERS, SISMEMBER, SMISMEMBER, SCARD, SINTER, SUNION, SDIFF, SINTERSTORE, SUNIONSTORE, SDIFFSTORE, SINTERCARD, SMOVE, SPOP, SRANDMEMBER, SSCAN |
| Sorted sets | ZADD (NX, XX, GT, LT, CH, INCR), ZINCRBY, ZSCORE, ZMSCORE, ZCARD, ZREM, ZRANGE (BYSCORE, BYLEX, REV, LIMIT, WITHSCORES), ZREVRANGE, ZRANGEBYSCORE, ZREVRANGEBYSCORE, ZRANGEBYLEX, ZREVRANGEBYLEX, ZRANGESTORE, ZCOUNT, ZLEXCOUNT, ZRANK, ZREVRANK (WITHSCORE), ZPOPMIN, ZPOPMAX, ZMPOP, BZPOPMIN, BZPOPMAX, BZMPOP, ZREMRANGEBYSCORE, ZREMRANGEBYRANK, ZREMRANGEBYLEX, ZRANDMEMBER, ZSCAN, ZUNION, ZINTER, ZDIFF (WEIGHTS, AGGREGATE, WITHSCORES), ZUNIONSTORE, ZINTERSTORE, ZDIFFSTORE, ZINTERCARD (LIMIT) |
| Bitmaps | SETBIT, GETBIT, BITCOUNT, BITPOS (BYTE, BIT), BITOP (AND, OR, XOR, NOT), BITFIELD (GET, SET, INCRBY, OVERFLOW WRAP, SAT, FAIL), BITFIELD_RO |
| HyperLogLog | PFADD, PFCOUNT, PFMERGE, PFDEBUG (GETREG, DECODE, ENCODING, TODENSE) |
| Publish and subscribe | SUBSCRIBE, UNSUBSCRIBE, PSUBSCRIBE, PUNSUBSCRIBE, PUBLISH, PUBSUB (CHANNELS, NUMSUB, NUMPAT) |
| Transactions | MULTI, EXEC, DISCARD, WATCH, UNWATCH |
| Connection and server | PING, ECHO, QUIT, RESET, HELLO (2 and 3, AUTH, SETNAME), AUTH, CLIENT (SETNAME, GETNAME, ID, SETINFO, INFO, LIST, NO-EVICT, NO-TOUCH), COMMAND (COUNT, DOCS, LIST, INFO), INFO, TIME, CONFIG (GET; SET appendfsync and hll-sparse-max-bytes), SAVE, BGSAVE, LASTSAVE |

The replies and errors are Redis 7's. A random sequence of these commands,
in transactions too, is checked against redis-server's replies, and
redis-py and redis-cli against the server ([testing](testing.md)).

## How they run

- A command is one transaction. `MULTI` ... `EXEC` is one transaction
  with each command under a savepoint, so a command that fails (a
  WRONGTYPE, say) leaves the others, as in Redis; an unknown command or
  a wrong count of arguments before `EXEC` discards it (`EXECABORT`).
- `WATCH` follows Redis 7: `EXEC` does not run once a watched key
  changed (any write of it, the same value too) or its deadline passed,
  even with no command reading it since. A key already past its deadline
  at `WATCH` is missing: its removal changes nothing, its new value does.
  It watches the keys themselves, so writes of other keys never abort it.
  A change counts once committed, whoever commits it: a Redis command, or
  SQL writing the key's rows (its string, deadline or elements; `TRUNCATE`
  or `DROP` of a key table counts for all its keys). SQL's rollback, or a
  savepoint's, changes nothing; a change and its undoing in two commits
  still abort, as in Redis. An `EXEC` that waits for a lock SQL holds on a
  watched key aborts once SQL commits its change.
- A command that needs a row another transaction locked (an SQL session's
  open `UPDATE`, say) waits for it, then runs again whole.
- A key past its deadline reads as missing, and the command that finds it
  removes it. `INFO keyspace` counts the keys with deadlines.
- `--redis-appendfsync always` (the default) has a write's reply wait for
  its sync, so an acknowledged write survives a crash. `everysec` and `no`
  (also `CONFIG SET appendfsync`) answer before the sync, which follows
  within `wal_writer_delay` (`synchronous_commit = off` for the Redis
  connections): a system crash can lose those writes, never consistency.
- `PUBLISH` reaches the PostgreSQL connections that `LISTEN` to the channel
  (a name of 63 bytes or fewer), and SQL's `NOTIFY` reaches Redis's
  subscribers. Subscribed RESP2 connections take only the subscription
  commands, `PING`, `QUIT` and `RESET`; RESP3 ones get pushes.
- `BLPOP` and its kinds wait for a key of theirs to change or for their
  timeout, without holding a transaction open; inside `MULTI` they answer
  at once. SQL's commit of a list's rows wakes them too.
- `SCAN` orders keys by `h`, `crc32(k)`, and its cursor is the next key's
  `h` plus one, so keys others add or remove do not make it skip the keys
  present from start to end. `HSCAN`, `SSCAN` and `ZSCAN` answer in one
  pass (cursor 0).
- A list's pushes, pops, `LINDEX`, `LSET` and `LLEN` read or write one or
  two rows, and `LRANGE` the rows it answers with, in one range of the
  index on `(k, i)` read in its order; `LINSERT` moves the
  elements on its shorter side and `LREM` writes the list again, linear as
  Redis's are. A sorted set's ranges by score (`ZRANGEBYSCORE`, `ZCOUNT`,
  `ZREVRANGE` from an end) read only their rows, through the ordered view
  of an index on `(k, s, inf, m)` that keeps `k` and `s`; a range by rank
  far from either end reads the rows before it.
- Commands of many keys, fields or members take up to 16 of them a
  statement: `MSET`'s pairs and the elements of `LPUSH`, `RPUSH` and
  `SADD` in one INSERT of many rows, those of `SREM`, `HDEL` and `ZREM`
  in one DELETE, and `MGET`, `HMGET`, `SMISMEMBER` and `ZMSCORE` in one
  SELECT, each an IN list that probes the key once for each value.
- `ZUNION`, `ZINTER` and `ZDIFF` merge their inputs in member order. As
  Redis does, a union or an intersection takes its inputs smallest first,
  which decides what a sum of `inf` and `-inf` (0) gives, a weight of 0
  times an infinite score is 0, and a set's members score 1.
- Bitmaps are strings kept whole: `SETBIT`, `BITFIELD` and `SETRANGE`
  write the string back, so a write costs the string's length (a
  `SETBIT` that changes no bit writes nothing, and a `WATCH` of it holds).
  `BITCOUNT` and `BITPOS` read the key before their range, as Redis 7.0
  does, so a missing key answers 0 (or -1) whatever the range says.
- A HyperLogLog is Redis's encoding byte for byte: the sparse form, its
  turn to dense past `hll-sparse-max-bytes` (3000) or a count past 32,
  and the cached count, so `GET` answers what redis-server would hold.
  `PFCOUNT` of one key writes its count to the key when the cached one is
  stale, as Redis's does, and a `WATCH` of the key sees that write.

Logins are trust only: `AUTH` and `HELLO ... AUTH` are answered without a
check, and with `--auth` other than trust the listener refuses Redis's
connections.

## Not here

Lua scripts and functions (`EVAL`, `FCALL`), streams, geospatial
commands, `SORT`, `OBJECT`, `DUMP` and `RESTORE`, `MOVE`, `SWAPDB`,
keyspace notifications, client-side caching (`CLIENT TRACKING`), ACLs,
cluster and replication commands (dsadb's own
[replication](server.md#replication-hot-standbys-and-point-in-time-recovery)
keeps the tables), and `CONFIG SET` of anything but `appendfsync` and
`hll-sparse-max-bytes`. A score of `-0` reads back as `0`, as Redis's
small sorted sets keep it.

## Speed

`redis-benchmark -n 20000 -c 10` here, against redis-server 7.0 with its
defaults (no fsync), requests a second (the medians of three runs):

| Command | redis-server | dsadb, `always` | dsadb, `everysec` |
| --- | ---: | ---: | ---: |
| GET | 108,108 | 116,959 | 106,383 |
| SET | 113,636 | 37,453 | 74,349 |
| INCR | 105,820 | 36,430 | 69,204 |
| LPUSH | 115,607 | 29,630 | 56,657 |
| LPOP | 125,786 | 31,056 | 56,180 |
| HSET | 107,527 | 35,149 | 68,027 |
| LRANGE_100 | 102,041 | 52,910 | 50,000 |
| MSET (10 keys) | 129,870 | 24,038 | 37,523 |

GET runs about as fast as Redis's, LRANGE_100 at about half its rate. A
write is a transaction that is logged, and with `always` synced, before
its reply, where Redis by default keeps the change in memory only. The
commits of a round share one write of the log's last page
([write-behind](server.md#commits-that-share-a-write-of-the-log-write-behind)),
which nearly doubles the writes under `everysec`. With its append-only
file synced every second (`appendonly yes`), redis-server ran as fast as
without it here. These runs are noisy: the same command varies by a
tenth or more from one run to the next.
