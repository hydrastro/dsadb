#!/usr/bin/env python3
"""dsadb --serve --redis-port: Redis's protocol (RESP2 and RESP3).

A client of the protocol's own checks the commands against the replies
Redis documents: strings (SET's options, INCR's and INCRBYFLOAT's
numbers and errors, ranges), keys (DEL, EXISTS, TYPE, RENAME, EXPIRE's
options, TTL, PERSIST, KEYS and SCAN's patterns), hashes, lists, sets and
sorted sets (ZADD's options, ranges by rank, score and lex, ranks, pops),
WRONGTYPE, MULTI and EXEC with a failing command, EXECABORT, WATCH,
SELECT's databases, HELLO 3's replies, inline commands, pipelining,
protocol errors, keys that expire, and the keys read as SQL's rows and
kept across a restart. With redis-server installed, random commands run
against it and against dsadb and their replies are compared. With
redis-py and redis-cli installed, they run the commands they document.

Usage: rediswire.py DSADB_CLI [SEED] [STEPS]
"""
import hashlib
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Error(Exception):
    pass


class Conn:
    """RESP, frame by frame: commands as arrays of bulk strings, replies
    as Python values (an error as Error, a map as a list of pairs)."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=20)
        self.buf = b""

    def close(self):
        self.sock.close()

    def send_raw(self, data):
        self.sock.sendall(data)

    @staticmethod
    def encode(args):
        out = [b"*%d\r\n" % len(args)]
        for a in args:
            if not isinstance(a, bytes):
                a = str(a).encode()
            out.append(b"$%d\r\n%s\r\n" % (len(a), a))
        return b"".join(out)

    def line(self):
        while b"\r\n" not in self.buf:
            more = self.sock.recv(65536)
            if not more:
                raise EOFError("connection closed")
            self.buf += more
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def exactly(self, n):
        while len(self.buf) < n + 2:
            more = self.sock.recv(65536)
            if not more:
                raise EOFError("connection closed")
            self.buf += more
        data, self.buf = self.buf[:n], self.buf[n + 2:]
        return data

    def reply(self):
        line = self.line()
        kind, rest = line[:1], line[1:]
        if kind == b"+":
            return rest.decode()
        if kind == b"-":
            return Error(rest.decode())
        if kind == b":":
            return int(rest)
        if kind == b"$":
            n = int(rest)
            return None if n < 0 else self.exactly(n)
        if kind in (b"*", b"~", b">"):
            n = int(rest)
            return None if n < 0 else [self.reply() for _ in range(n)]
        if kind == b"%":
            return [(self.reply(), self.reply()) for _ in range(int(rest))]
        if kind == b"_":
            return None
        if kind == b",":
            return float(rest)
        if kind == b"#":
            return rest == b"t"
        raise AssertionError(("a reply of no kind", line))

    def call(self, *args):
        self.send_raw(self.encode(args))
        return self.reply()

    def calls(self, commands):
        """Pipelined: every command sent first, then every reply read."""
        self.send_raw(b"".join(self.encode(c) for c in commands))
        return [self.reply() for _ in commands]


class Server:
    """dsadb serving a live database in directory, or one in memory (None)."""
    def __init__(self, program, directory):
        self.program, self.directory = program, directory
        self.start()

    def start(self):
        self.port, self.redis = free_port(), free_port()
        self.proc = subprocess.Popen([self.program] + ([self.directory] if self.directory else []) +
                                     ["--serve", "--port", str(self.port), "--redis-port", str(self.redis),
                                      "--no-socket"],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        for _ in range(200):
            try:
                socket.create_connection(("127.0.0.1", self.redis), timeout=0.2).close()
                return
            except OSError:
                if self.proc.poll() is not None:
                    raise AssertionError(("the server stopped", self.proc.stderr.read()))
                time.sleep(0.05)
        raise AssertionError("the server did not listen")

    def stop(self):
        self.proc.terminate()
        self.proc.wait()
        self.proc.stderr.close()


def is_error(v, word=None):
    return isinstance(v, Error) and (word is None or str(v).split(" ")[0] == word)


# ---- the documented replies -------------------------------------------------------

def strings(c):
    check(c.call("PING"), "PONG", "PING")
    check(c.call("PING", "hi"), b"hi", "PING with a message")
    check(c.call("ECHO", "x y"), b"x y", "ECHO")
    check(c.call("SET", "k", "v"), "OK", "SET")
    check(c.call("GET", "k"), b"v", "GET")
    check(c.call("GET", "nope"), None, "GET of no key")
    check(c.call("SET", "k", "w", "NX"), None, "SET NX of a key")
    check(c.call("SET", "k", "w", "XX", "GET"), b"v", "SET XX GET")
    check(c.call("SET", "new", "1", "XX"), None, "SET XX of no key")
    check(c.call("SET", "new", "1", "NX", "GET"), None, "SET NX GET of no key")
    check(is_error(c.call("SET", "k", "v", "NX", "XX"), "ERR"), True, "SET NX XX")
    check(str(c.call("SET", "k", "v", "EX", "0")), "ERR invalid expire time in 'set' command", "SET EX 0")
    check(str(c.call("SET", "k", "v", "EX", "x")), "ERR value is not an integer or out of range", "SET EX x")
    check(c.call("SETNX", "k", "z"), 0, "SETNX of a key")
    check(c.call("SETNX", "k2", "z"), 1, "SETNX")
    check(c.call("GETSET", "k2", "y"), b"z", "GETSET")
    check(c.call("GETDEL", "k2"), b"y", "GETDEL")
    check(c.call("EXISTS", "k2"), 0, "GETDEL removes")
    check(c.call("MSET", "a", "1", "b", "2"), "OK", "MSET")
    check(c.call("MGET", "a", "b", "nope"), [b"1", b"2", None], "MGET")
    check(c.call("MSETNX", "b", "3", "c", "4"), 0, "MSETNX of a key there")
    check(c.call("MSETNX", "c", "4", "d", "5"), 1, "MSETNX")
    check(str(c.call("MSET", "a")), "ERR wrong number of arguments for 'mset' command", "MSET of one")
    # MSET writes up to 16 pairs a statement; a chunk with a key of another
    # kind goes one pair at a time. A repeated key keeps its last value.
    pairs = []
    for i in range(37):
        pairs += ["m%d" % i, "v%d" % i]
    check(c.call("MSET", *pairs), "OK", "MSET of 37 pairs")
    check(c.call("MGET", *pairs[::2]), [b"v%d" % i for i in range(37)], "MGET of 37 keys")
    c.call("RPUSH", "ml", "x")
    c.call("SET", "mt", "old", "EX", "1000")
    check(c.call("MSET", "m1", "a", "ml", "b", "m1", "c", "mt", "d", "m2", "e"), "OK", "MSET over a list")
    check(c.call("MGET", "m1", "ml", "mt", "m2"), [b"c", b"b", b"d", b"e"], "MSET's keys")
    check(c.call("TYPE", "ml"), "string", "MSET makes a list a string")
    check(c.call("TTL", "mt"), -1, "MSET drops a deadline")
    check(c.call("MSET", "m3", "x", "m3", "y", "m3", "z", "m4", "w"), "OK", "MSET of a key thrice")
    check(c.call("MGET", "m3", "m4"), [b"z", b"w"], "MSET's last value")
    # MGET reads up to 16 keys a statement: repeats, a list, a missing key
    # and one past its deadline among 22.
    c.call("SET", "mx", "gone", "PX", "1")
    time.sleep(0.01)
    asked = ["m%d" % (i % 9) for i in range(18)] + ["ml", "nope", "mx", "m3"]
    want = [{"m1": b"c", "m2": b"e", "m3": b"z", "m4": b"w"}.get(k, b"v%s" % k[1:].encode()) for k in asked[:18]]
    check(c.call("MGET", *asked), want + [b"b", None, None, b"z"], "MGET of 22")
    check(c.call("EXISTS", "mx"), 0, "MGET removes a key past its deadline")
    check(c.call("MSETNX", *["n%d" % (i // 2) if i % 2 == 0 else "w" for i in range(40)]), 1, "MSETNX of 20")
    check(c.call("MGET", "n0", "n19"), [b"w", b"w"], "MSETNX's keys")
    check(c.call("MSETNX", "n20", "x", "n3", "y"), 0, "MSETNX with a key there")
    check(c.call("EXISTS", "n20"), 0, "MSETNX writes none then")
    c.call("DEL", *(pairs[::2] + ["ml", "mt"] + ["n%d" % i for i in range(20)]))
    check(c.call("INCR", "a"), 2, "INCR")
    check(c.call("INCRBY", "a", "-12"), -10, "INCRBY")
    check(c.call("DECR", "a"), -11, "DECR")
    check(c.call("DECRBY", "a", "9"), -20, "DECRBY")
    check(c.call("INCR", "fresh"), 1, "INCR of no key")
    c.call("SET", "big", "9223372036854775807")
    check(str(c.call("INCR", "big")), "ERR increment or decrement would overflow", "INCR past 64 bits")
    for text in ("007", "1.5", "", " 1", "+1", "-0", "abc", "99999999999999999999"):
        c.call("SET", "num", text)
        check(str(c.call("INCR", "num")), "ERR value is not an integer or out of range", ("INCR of", text))
    c.call("SET", "f", "10.50")
    check(c.call("INCRBYFLOAT", "f", "0.1"), b"10.6", "INCRBYFLOAT")
    check(c.call("INCRBYFLOAT", "f", "-5.0e3"), b"-4989.39999999999999991", "INCRBYFLOAT with an exponent")
    check(c.call("INCRBYFLOAT", "nofloat", "3"), b"3", "INCRBYFLOAT of no key")
    check(str(c.call("INCRBYFLOAT", "k", "1")), "ERR value is not a valid float", "INCRBYFLOAT of text")
    check(c.call("APPEND", "k", "123"), 4, "APPEND")
    check(c.call("APPEND", "ap", "x"), 1, "APPEND to no key")
    check(c.call("STRLEN", "k"), 4, "STRLEN")
    check(c.call("STRLEN", "nope"), 0, "STRLEN of no key")
    c.call("SET", "s", "This is a string")
    for a, b, want in ((0, 3, b"This"), (-3, -1, b"ing"), (0, -1, b"This is a string"), (10, 100, b"string"),
                       (5, 2, b""), (-1, -5, b""), (100, 200, b"")):
        check(c.call("GETRANGE", "s", a, b), want, ("GETRANGE", a, b))
    check(c.call("SETRANGE", "s", "10", "STRING"), 16, "SETRANGE")
    check(c.call("GET", "s"), b"This is a STRING", "SETRANGE's value")
    check(c.call("SETRANGE", "pad", "3", "x"), 4, "SETRANGE past the end")
    check(c.call("GET", "pad"), b"\0\0\0x", "zeros before")
    check(c.call("SETRANGE", "none", "5", ""), 0, "an empty SETRANGE of no key")
    check(c.call("EXISTS", "none"), 0, "makes no key")
    check(c.call("SET", "bin", b"\x00\xff\r\n"), "OK", "binary values")
    check(c.call("GET", "bin"), b"\x00\xff\r\n", "back whole")
    check(c.call("GETEX", "k", "EX", "100"), b"w123", "GETEX")
    check(0 < c.call("TTL", "k") <= 100, True, "GETEX's TTL")
    check(c.call("GETEX", "k", "PERSIST"), b"w123", "GETEX PERSIST")
    check(c.call("TTL", "k"), -1, "persisted")
    c.call("SET", "kt", "v", "EX", "100")
    check(c.call("SET", "kt", "w", "KEEPTTL"), "OK", "SET KEEPTTL")
    check(0 < c.call("TTL", "kt") <= 100, True, "KEEPTTL keeps it")
    check(c.call("SET", "kt", "x"), "OK", "SET")
    check(c.call("TTL", "kt"), -1, "SET without KEEPTTL clears it")
    c.call("SETEX", "se", "100", "v")
    check(0 < c.call("PTTL", "se") <= 100000, True, "SETEX")
    check(str(c.call("SETEX", "se", "-1", "v")), "ERR invalid expire time in 'setex' command", "SETEX -1")


def keys(c):
    c.call("FLUSHDB")
    c.calls([("SET", "one", "1"), ("SET", "two", "2"), ("RPUSH", "list", "a"), ("SADD", "set", "x")])
    check(c.call("DEL", "one", "nope", "one"), 1, "DEL counts what it removed")
    check(c.call("EXISTS", "two", "two", "nope"), 2, "EXISTS counts each")
    check([c.call("TYPE", k) for k in ("two", "list", "set", "nope")], ["string", "list", "set", "none"], "TYPE")
    check(c.call("RENAME", "two", "deux"), "OK", "RENAME")
    check(c.call("GET", "deux"), b"2", "renamed")
    check(str(c.call("RENAME", "two", "x")), "ERR no such key", "RENAME of no key")
    check(c.call("RENAME", "list", "deux"), "OK", "RENAME over a key of another type")
    check(c.call("LRANGE", "deux", 0, -1), [b"a"], "the list renamed, the string gone")
    c.call("SET", "s", "v")
    check(c.call("RENAMENX", "deux", "s"), 0, "RENAMENX onto a key")
    check(c.call("RENAMENX", "deux", "dos"), 1, "RENAMENX")
    check(c.call("EXPIRE", "s", "100"), 1, "EXPIRE")
    check(c.call("EXPIRE", "nope", "100"), 0, "EXPIRE of no key")
    check(c.call("EXPIRE", "s", "50", "NX"), 0, "EXPIRE NX of a volatile key")
    check(c.call("EXPIRE", "s", "50", "GT"), 0, "EXPIRE GT of a lower time")
    check(c.call("EXPIRE", "s", "500", "GT"), 1, "EXPIRE GT")
    check(c.call("EXPIRE", "s", "50", "LT"), 1, "EXPIRE LT")
    check(c.call("EXPIRE", "s", "60", "XX"), 1, "EXPIRE XX")
    check(c.call("EXPIRE", "set", "60", "XX"), 0, "EXPIRE XX of a persistent key")
    check(c.call("EXPIRE", "set", "60", "GT"), 0, "EXPIRE GT of a persistent key")
    check(c.call("EXPIRE", "set", "60", "LT"), 1, "EXPIRE LT of a persistent key")
    check(str(c.call("EXPIRE", "s", "60", "NX", "XX")),
          "ERR NX and XX, GT or LT options at the same time are not compatible", "EXPIRE NX XX")
    check(55 <= c.call("TTL", "s") <= 60, True, "TTL")
    check(c.call("TTL", "nope"), -2, "TTL of no key")
    check(c.call("TTL", "dos"), -1, "TTL of a persistent key")
    at = int(time.time()) + 1000
    check(c.call("EXPIREAT", "dos", at), 1, "EXPIREAT")
    check(abs(c.call("EXPIRETIME", "dos") - at) <= 1, True, "EXPIRETIME")
    check(abs(c.call("PEXPIRETIME", "dos") - at * 1000) <= 1000, True, "PEXPIRETIME")
    check(c.call("PERSIST", "dos"), 1, "PERSIST")
    check(c.call("PERSIST", "dos"), 0, "PERSIST of a persistent key")
    check(c.call("EXPIRE", "dos", "-1"), 1, "EXPIRE in the past")
    check(c.call("EXISTS", "dos"), 0, "deletes")
    c.call("PSETEX", "soon", "120", "v")
    check(c.call("GET", "soon"), b"v", "before its deadline")
    time.sleep(0.25)
    check(c.call("GET", "soon"), None, "after it")
    check(c.call("TTL", "soon"), -2, "gone")
    c.call("FLUSHDB")
    c.calls([("SET", k, "v") for k in ("hello", "hallo", "hxllo", "hllo", "heeeello", "hbllo", "x*y")])
    for pattern, want in (("h?llo", ["hallo", "hbllo", "hello", "hxllo"]), ("h*llo", ["hallo", "hbllo",
                          "heeeello", "hello", "hllo", "hxllo"]), ("h[ae]llo", ["hallo", "hello"]),
                          ("h[^e]llo", ["hallo", "hbllo", "hxllo"]), ("h[a-b]llo", ["hallo", "hbllo"]),
                          ("x\\*y", ["x*y"]), ("*", ["hallo", "hbllo", "heeeello", "hello", "hllo", "hxllo", "x*y"])):
        check(sorted(k.decode() for k in c.call("KEYS", pattern)), want, ("KEYS", pattern))
    cursor, seen = b"0", []
    while True:
        cursor, batch = c.call("SCAN", cursor, "COUNT", "2")
        seen.extend(batch)
        if cursor == b"0":
            break
    check(sorted(seen), sorted(c.call("KEYS", "*")), "SCAN visits every key")
    check(sorted(c.call("SCAN", "0", "MATCH", "h?llo", "COUNT", "100")[1]), [b"hallo", b"hbllo", b"hello", b"hxllo"],
          "SCAN MATCH")
    c.call("RPUSH", "alist", "1")
    check(c.call("SCAN", "0", "TYPE", "list", "COUNT", "100")[1], [b"alist"], "SCAN TYPE")
    check(c.call("DBSIZE"), 8, "DBSIZE")
    check(c.call("RANDOMKEY") in c.call("KEYS", "*"), True, "RANDOMKEY")
    check(c.call("SELECT", "5"), "OK", "SELECT")
    check(c.call("DBSIZE"), 0, "another database")
    c.call("SET", "only5", "x")
    check(str(c.call("SELECT", "16")), "ERR DB index is out of range", "SELECT 16")
    c.call("SELECT", "0")
    check(c.call("EXISTS", "only5"), 0, "databases apart")
    check(c.call("FLUSHALL"), "OK", "FLUSHALL")
    c.call("SELECT", "5")
    check(c.call("DBSIZE"), 0, "FLUSHALL empties them all")
    c.call("SELECT", "0")


def hashes(c):
    c.call("FLUSHDB")
    check(c.call("HSET", "h", "f1", "v1", "f2", "v2"), 2, "HSET")
    check(c.call("HSET", "h", "f1", "w1", "f3", "v3"), 1, "HSET counts new fields")
    check(c.call("HGET", "h", "f1"), b"w1", "HGET")
    check(c.call("HGET", "h", "nope"), None, "HGET of no field")
    check(c.call("HMGET", "h", "f1", "nope", "f3"), [b"w1", None, b"v3"], "HMGET")
    check(c.call("HMSET", "h", "f4", "v4"), "OK", "HMSET")
    check(c.call("HSETNX", "h", "f4", "x"), 0, "HSETNX of a field")
    check(c.call("HSETNX", "h", "f5", "x"), 1, "HSETNX")
    check(c.call("HLEN", "h"), 5, "HLEN")
    check(c.call("HEXISTS", "h", "f5"), 1, "HEXISTS")
    check(c.call("HSTRLEN", "h", "f1"), 2, "HSTRLEN")
    check(c.call("HDEL", "h", "f5", "f5", "nope"), 1, "HDEL")
    pairs = c.call("HGETALL", "h")
    check(dict(zip(pairs[::2], pairs[1::2])), {b"f1": b"w1", b"f2": b"v2", b"f3": b"v3", b"f4": b"v4"}, "HGETALL")
    check(sorted(c.call("HKEYS", "h")), [b"f1", b"f2", b"f3", b"f4"], "HKEYS")
    check(sorted(c.call("HVALS", "h")), [b"v2", b"v3", b"v4", b"w1"], "HVALS")
    check(c.call("HINCRBY", "h", "n", "5"), 5, "HINCRBY")
    check(c.call("HINCRBY", "h", "n", "-7"), -2, "HINCRBY again")
    check(str(c.call("HINCRBY", "h", "f1", "1")), "ERR hash value is not an integer", "HINCRBY of text")
    check(c.call("HINCRBYFLOAT", "h", "x", "1.5"), b"1.5", "HINCRBYFLOAT")
    check(str(c.call("HINCRBYFLOAT", "h", "f1", "1")), "ERR hash value is not a float", "HINCRBYFLOAT of text")
    check(c.call("HDEL", "h", "f1", "f2", "f3", "f4", "n", "x"), 6, "HDEL of every field")
    check(c.call("EXISTS", "h"), 0, "a hash of no fields is gone")
    check(c.call("HGETALL", "nope"), [], "HGETALL of no key")
    # The connection guesses whether a field is there: an update first
    # after writes of fields that were, an insert first after new ones.
    check(c.call("HSET", "g", "a", "1", "b", "2"), 2, "HSET of a new hash")
    for i in range(4):
        check(c.call("HSET", "g", "a", str(i)), 0, "HSET of a field there")
    check(c.call("HSET", "g", "a", "x", "c", "3", "b", "y"), 1, "HSET of fields there and new, the update first")
    check(c.call("HSETNX", "g", "a", "no"), 0, "HSETNX of a field there")
    check(c.call("HINCRBY", "g", "i", "2"), 2, "HINCRBY of a new field")
    check(c.call("HINCRBY", "g", "i", "3"), 5, "HINCRBY of a field there")
    for i in range(4):
        check(c.call("HSET", "g", "n%d" % i, "v"), 1, "HSET of a new field")
    check(c.call("HSET", "g", "a", "z", "d", "4"), 1, "HSET of fields there and new, the insert first")
    check(c.call("HLEN", "g"), 9, "HLEN after the guesses")
    check(c.call("HMGET", "g", "a", "b", "c", "d", "i"), [b"z", b"y", b"3", b"4", b"5"], "the fields guessed")
    c.call("HSET", "h2", "a", "1", "b", "2", "ab", "3")
    check(sorted(c.call("HSCAN", "h2", "0", "MATCH", "a*")[1]), [b"1", b"3", b"a", b"ab"], "HSCAN MATCH")
    check(str(c.call("HSET", "h2", "a")), "ERR wrong number of arguments for 'hset' command", "HSET of a field alone")


def lists(c):
    c.call("FLUSHDB")
    check(c.call("RPUSH", "l", "a", "b", "c"), 3, "RPUSH")
    check(c.call("LPUSH", "l", "x", "y"), 5, "LPUSH")
    check(c.call("LRANGE", "l", 0, -1), [b"y", b"x", b"a", b"b", b"c"], "LRANGE")
    # Up to 16 elements a statement: pushes of 40 and 17 keep their order.
    many = ["e%d" % i for i in range(40)]
    check(c.call("LPUSH", "lm", *many), 40, "LPUSH of 40")
    check(c.call("RPUSH", "lm", *many[:17]), 57, "RPUSH of 17")
    check(c.call("LRANGE", "lm", 0, -1), [v.encode() for v in many[::-1] + many[:17]], "the order of 57")
    check(c.call("LINDEX", "lm", "39"), b"e0", "LINDEX after them")
    check(c.call("DEL", "lm"), 1, "DEL of the list")
    for a, b, want in ((0, 0, [b"y"]), (-2, -1, [b"b", b"c"]), (1, 3, [b"x", b"a", b"b"]), (3, 1, []),
                       (-100, 100, [b"y", b"x", b"a", b"b", b"c"]), (5, 10, [])):
        check(c.call("LRANGE", "l", a, b), want, ("LRANGE", a, b))
    check(c.call("LINDEX", "l", "-1"), b"c", "LINDEX")
    check(c.call("LINDEX", "l", "9"), None, "LINDEX past the end")
    check(c.call("LSET", "l", "1", "X"), "OK", "LSET")
    check(str(c.call("LSET", "l", "9", "X")), "ERR index out of range", "LSET past the end")
    check(str(c.call("LSET", "nope", "0", "X")), "ERR no such key", "LSET of no key")
    check(c.call("LPOP", "l"), b"y", "LPOP")
    check(c.call("RPOP", "l", "2"), [b"c", b"b"], "RPOP with a count")
    check(c.call("LLEN", "l"), 2, "LLEN")
    check(c.call("LPUSHX", "nope", "a"), 0, "LPUSHX of no key")
    check(c.call("RPUSHX", "l", "z"), 3, "RPUSHX")
    c.call("RPUSH", "r", "a", "b", "a", "c", "a")
    check(c.call("LREM", "r", "-2", "a"), 2, "LREM from the tail")
    check(c.call("LRANGE", "r", 0, -1), [b"a", b"b", b"c"], "LREM's list")
    check(c.call("LREM", "r", "0", "a"), 1, "LREM of every one")
    c.call("RPUSH", "t", "1", "2", "3", "4", "5")
    check(c.call("LTRIM", "t", "1", "-2"), "OK", "LTRIM")
    check(c.call("LRANGE", "t", 0, -1), [b"2", b"3", b"4"], "LTRIM's list")
    check(c.call("LMOVE", "t", "u", "LEFT", "RIGHT"), b"2", "LMOVE")
    check(c.call("RPOPLPUSH", "t", "u"), b"4", "RPOPLPUSH")
    check(c.call("LRANGE", "u", 0, -1), [b"4", b"2"], "the destination")
    check(c.call("LMOVE", "nope", "u", "LEFT", "LEFT"), None, "LMOVE of no key")
    check(c.call("LTRIM", "t", "5", "10"), "OK", "LTRIM of nothing")
    check(c.call("EXISTS", "t"), 0, "a list of no elements is gone")
    check(c.call("LPOP", "nope"), None, "LPOP of no key")
    check(c.call("LPOP", "nope", "2"), None, "LPOP of no key with a count")
    check(c.call("LPOP", "u", "0"), [], "LPOP of none")


def sets(c):
    c.call("FLUSHDB")
    check(c.call("SADD", "s", "a", "b", "c", "a"), 3, "SADD")
    check(c.call("SADD", "s", "c", "d"), 1, "SADD of one new")
    check(c.call("SADD", "s", "a", "c"), 0, "SADD of members there")
    # Up to 16 members a statement: 40 with repeats, some there.
    members = ["m%d" % (i % 23) for i in range(40)] + ["a", "b"]
    check(c.call("SADD", "sm", *members), 25, "SADD of 42 with repeats")
    check(c.call("SADD", "sm", *(members + ["new"])), 1, "SADD of 43, one new")
    check(c.call("SCARD", "sm"), 26, "SCARD after them")
    check(sorted(c.call("SMEMBERS", "sm")), sorted(set(v.encode() for v in members + ["new"])), "SMEMBERS of 26")
    # SREM, HDEL and ZREM take up to 16 a statement: 30 with repeats.
    gone = ["m%d" % (i % 20) for i in range(30)] + ["nope"]
    check(c.call("SREM", "sm", *gone), 20, "SREM of 31 with repeats")
    check(sorted(c.call("SMEMBERS", "sm")), [b"a", b"b", b"m20", b"m21", b"m22", b"new"], "SREM's rest")
    c.call("HSET", "hm", *sum([["f%d" % i, "v"] for i in range(25)], []))
    check(c.call("HDEL", "hm", *["f%d" % (i % 18) for i in range(36)]), 18, "HDEL of 36 with repeats")
    check(c.call("HLEN", "hm"), 7, "HDEL's rest")
    check(c.call("HMGET", "hm", *["f%d" % (24 - i % 10) for i in range(20)] + ["f1", "nope"]),
          [b"v" if 24 - i % 10 >= 18 else None for i in range(20)] + [None, None], "HMGET of 22")
    check(c.call("SMISMEMBER", "sm", *["m%d" % i for i in range(18, 24)] + ["a", "nope", "a"] * 4),
          [0, 0, 1, 1, 1, 0] + [1, 0, 1] * 4, "SMISMEMBER of 18")
    c.call("ZADD", "zm", *sum([[str(i), "z%d" % i] for i in range(25)], []))
    check(c.call("ZREM", "zm", *["z%d" % (24 - i) for i in range(20)] + ["z3", "nope"]), 21, "ZREM of 22")
    check(c.call("ZRANGE", "zm", 0, -1), [b"z0", b"z1", b"z2", b"z4"], "ZREM's rest")
    check(c.call("ZMSCORE", "zm", *["z%d" % (i % 6) for i in range(18)]),
          [None if i % 6 in (3, 5) else str(i % 6).encode() for i in range(18)], "ZMSCORE of 18")
    check(c.call("DEL", "sm", "hm", "zm"), 3, "DEL of the three")
    check(sorted(c.call("SMEMBERS", "s")), [b"a", b"b", b"c", b"d"], "SMEMBERS")
    check(c.call("SISMEMBER", "s", "a"), 1, "SISMEMBER")
    check(c.call("SMISMEMBER", "s", "a", "z"), [1, 0], "SMISMEMBER")
    check(c.call("SCARD", "s"), 4, "SCARD")
    check(c.call("SREM", "s", "a", "z"), 1, "SREM")
    c.call("SADD", "t", "c", "d", "e")
    check(sorted(c.call("SINTER", "s", "t")), [b"c", b"d"], "SINTER")
    check(sorted(c.call("SUNION", "s", "t")), [b"b", b"c", b"d", b"e"], "SUNION")
    check(sorted(c.call("SDIFF", "s", "t")), [b"b"], "SDIFF")
    check(c.call("SINTER", "s", "nope"), [], "SINTER with no key")
    popped = c.call("SPOP", "s", "2")
    check(len(popped), 2, "SPOP with a count")
    check(c.call("SCARD", "s"), 1, "SPOP removes")
    check(len(c.call("SRANDMEMBER", "t", "-5")), 5, "SRANDMEMBER with a negative count repeats")
    check(c.call("SCARD", "t"), 3, "SRANDMEMBER keeps")


def zsets(c):
    c.call("FLUSHDB")
    check(c.call("ZADD", "z", "1", "one", "2", "two", "3", "three"), 3, "ZADD")
    check(c.call("ZADD", "z", "NX", "5", "one", "4", "four"), 1, "ZADD NX")
    check(c.call("ZSCORE", "z", "one"), b"1", "NX kept the score")
    check(c.call("ZADD", "z", "XX", "CH", "10", "one", "5", "five"), 1, "ZADD XX CH")
    check(c.call("ZADD", "z", "GT", "CH", "2", "one", "20", "two"), 1, "ZADD GT")
    check(c.call("ZADD", "z", "LT", "CH", "5", "one"), 1, "ZADD LT")
    check(c.call("ZADD", "z", "INCR", "2.5", "one"), b"7.5", "ZADD INCR")
    check(c.call("ZADD", "z", "NX", "INCR", "1", "one"), None, "ZADD NX INCR of a member")
    check(str(c.call("ZADD", "z", "NX", "XX", "1", "a")),
          "ERR XX and NX options at the same time are not compatible", "ZADD NX XX")
    check(str(c.call("ZADD", "z", "1", "a", "x")), "ERR syntax error", "ZADD of an odd count")
    check(str(c.call("ZADD", "z", "x", "a")), "ERR value is not a valid float", "ZADD of a score of text")
    check(c.call("ZINCRBY", "z", "-0.5", "one"), b"7", "ZINCRBY")
    check(c.call("ZCARD", "z"), 4, "ZCARD")
    check(c.call("ZRANGE", "z", 0, -1), [b"three", b"four", b"one", b"two"], "ZRANGE")
    check(c.call("ZRANGE", "z", 0, 1, "WITHSCORES"), [b"three", b"3", b"four", b"4"], "ZRANGE WITHSCORES")
    check(c.call("ZREVRANGE", "z", 0, 0), [b"two"], "ZREVRANGE")
    check(c.call("ZRANGEBYSCORE", "z", "(3", "7"), [b"four", b"one"], "ZRANGEBYSCORE")
    check(c.call("ZRANGEBYSCORE", "z", "-inf", "+inf", "LIMIT", "1", "2"), [b"four", b"one"], "LIMIT")
    check(c.call("ZREVRANGEBYSCORE", "z", "+inf", "(4"), [b"two", b"one"], "ZREVRANGEBYSCORE")
    check(c.call("ZRANGE", "z", "(3", "+inf", "BYSCORE", "LIMIT", "0", "1"), [b"four"], "ZRANGE BYSCORE")
    check(c.call("ZRANGE", "z", "+inf", "(3", "BYSCORE", "REV"), [b"two", b"one", b"four"], "ZRANGE BYSCORE REV")
    check(c.call("ZCOUNT", "z", "4", "(20"), 2, "ZCOUNT")
    check(c.call("ZRANK", "z", "one"), 2, "ZRANK")
    check(c.call("ZREVRANK", "z", "one"), 1, "ZREVRANK")
    check(c.call("ZRANK", "z", "nope"), None, "ZRANK of no member")
    check(c.call("ZMSCORE", "z", "two", "nope"), [b"20", None], "ZMSCORE")
    check(c.call("ZPOPMIN", "z"), [b"three", b"3"], "ZPOPMIN")
    check(c.call("ZPOPMAX", "z", "2"), [b"two", b"20", b"one", b"7"], "ZPOPMAX")
    check(c.call("ZREM", "z", "four", "nope"), 1, "ZREM")
    check(c.call("EXISTS", "z"), 0, "a sorted set of no members is gone")
    c.call("ZADD", "lex", "0", "a", "0", "b", "0", "c", "0", "d")
    check(c.call("ZRANGEBYLEX", "lex", "-", "[b"), [b"a", b"b"], "ZRANGEBYLEX")
    check(c.call("ZRANGEBYLEX", "lex", "(a", "+", "LIMIT", "1", "5"), [b"c", b"d"], "ZRANGEBYLEX LIMIT")
    check(c.call("ZREVRANGEBYLEX", "lex", "+", "(b"), [b"d", b"c"], "ZREVRANGEBYLEX")
    check(c.call("ZLEXCOUNT", "lex", "[b", "[c"), 2, "ZLEXCOUNT")
    check(c.call("ZADD", "inf", "-inf", "low", "+inf", "high"), 2, "infinite scores")
    check(c.call("ZRANGE", "inf", 0, -1, "WITHSCORES"), [b"low", b"-inf", b"high", b"inf"], "written as Redis does")
    check(str(c.call("ZRANGEBYSCORE", "z", "x", "1")), "ERR min or max is not a float", "a bad bound")



def zset_algebra(c):
    """ZUNION, ZINTER, ZDIFF, their STOREs and ZINTERCARD, LMPOP and ZMPOP,
    with the replies redis-server gives."""
    c.call("FLUSHDB")
    c.calls([("ZADD", "a", "1", "x", "2", "y", "3", "z"), ("ZADD", "b", "10", "y", "20", "z", "30", "w"),
             ("SADD", "s", "y", "q"), ("SET", "str", "v"), ("ZADD", "c", "+inf", "y", "-inf", "z")])
    check(c.call("ZUNIONSTORE", "d", "2", "a", "b"), 4, "ZUNIONSTORE")
    check(c.call("ZRANGE", "d", 0, -1, "WITHSCORES"), [b"x", b"1", b"y", b"12", b"z", b"23", b"w", b"30"],
          "the union's sums")
    check(c.call("ZINTERSTORE", "d", "2", "a", "b", "WEIGHTS", "2", "3", "AGGREGATE", "MAX"), 2, "ZINTERSTORE")
    check(c.call("ZRANGE", "d", 0, -1, "WITHSCORES"), [b"y", b"30", b"z", b"60"], "weighted, the larger")
    check(c.call("ZUNION", "3", "a", "b", "s", "WITHSCORES"),
          [b"q", b"1", b"x", b"1", b"y", b"13", b"z", b"23", b"w", b"30"], "a set's members score 1")
    check(c.call("ZINTER", "2", "a", "s", "WITHSCORES"), [b"y", b"3"], "ZINTER with a set")
    check(c.call("ZDIFF", "2", "a", "b", "WITHSCORES"), [b"x", b"1"], "ZDIFF")
    check(c.call("ZDIFFSTORE", "d", "2", "b", "a"), 1, "ZDIFFSTORE")
    check(c.call("ZINTERCARD", "2", "a", "b"), 2, "ZINTERCARD")
    check(c.call("ZINTERCARD", "2", "a", "b", "LIMIT", "1"), 1, "ZINTERCARD LIMIT")
    check(c.call("ZINTERCARD", "2", "a", "b", "LIMIT", "1", "LIMIT", "0"), 2, "the last LIMIT counts")
    check(c.call("ZINTER", "2", "c", "a", "WEIGHTS", "0", "1", "WITHSCORES"), [b"y", b"2", b"z", b"3"],
          "0 times inf is 0")
    check(c.call("ZUNION", "2", "a", "c", "WEIGHTS", "1", "0", "AGGREGATE", "MIN", "WITHSCORES"),
          [b"y", b"0", b"z", b"0", b"x", b"1"], "the smaller input read first")
    c.calls([("ZADD", "i1", "+inf", "p"), ("ZADD", "i2", "-inf", "p"), ("ZADD", "zero", "0", "q")])
    check(c.call("ZUNION", "2", "i1", "i2", "WITHSCORES"), [b"p", b"0"], "inf and -inf sum to 0")
    check(c.call("ZUNION", "1", "zero", "WEIGHTS", "-1", "WITHSCORES"), [b"q", b"-0"], "a reply of -0")
    check(c.call("ZUNIONSTORE", "neg", "1", "zero", "WEIGHTS", "-1"), 1, "a store of -0")
    check(c.call("ZRANGE", "neg", 0, -1, "WITHSCORES"), [b"q", b"0"], "kept as 0")
    check(c.call("ZUNIONSTORE", "str", "1", "b"), 3, "a store replaces a key of another kind")
    check(c.call("ZINTERSTORE", "str", "2", "b", "none"), 0, "an empty result")
    check(c.call("EXISTS", "str"), 0, "removes the destination")
    c.call("SET", "str", "v")
    for command, error in [(("ZUNIONSTORE", "d", "0", "a"), "ERR at least 1 input key is needed for 'zunionstore' "
                            "command"), (("ZUNION", "-1", "a"), "ERR at least 1 input key is needed for 'zunion' "
                            "command"), (("ZUNION", "x", "a"), "ERR value is not an integer or out of range"),
                           (("ZUNIONSTORE", "d", "3", "a", "b"), "ERR syntax error"),
                           (("ZUNIONSTORE", "d", "2", "a", "b", "WEIGHTS", "1"), "ERR syntax error"),
                           (("ZUNIONSTORE", "d", "2", "a", "b", "AGGREGATE", "AVG"), "ERR syntax error"),
                           (("ZUNION", "2", "a", "b", "WEIGHTS", "1", "x"), "ERR weight value is not a float"),
                           (("ZUNION", "1", "a", "WEIGHTS", "nan"), "ERR weight value is not a float"),
                           (("ZUNION", "2", "a", "str", "WEIGHTS", "1", "x"),
                            "WRONGTYPE Operation against a key holding the wrong kind of value"),
                           (("ZDIFF", "1", "a", "WEIGHTS", "1"), "ERR syntax error"),
                           (("ZUNIONSTORE", "d", "2", "a", "b", "WITHSCORES"), "ERR syntax error"),
                           (("ZINTERCARD", "2", "a", "b", "WITHSCORES"), "ERR syntax error"),
                           (("ZINTERCARD", "0", "a"), "ERR at least 1 input key is needed for 'zintercard' command"),
                           (("ZINTERCARD", "2", "a", "b", "LIMIT", "-1"), "ERR LIMIT can't be negative")]:
        check(str(c.call(*command)), error, command)
    c.calls([("RPUSH", "l", "a", "b", "c"), ("ZADD", "m", "1", "one", "2", "two", "3", "three")])
    check(c.call("LMPOP", "2", "none", "l", "RIGHT", "COUNT", "2"), [b"l", [b"c", b"b"]], "LMPOP")
    check(c.call("LMPOP", "1", "none", "LEFT"), None, "LMPOP of nothing")
    check(c.call("ZMPOP", "2", "none", "m", "MIN", "COUNT", "2"), [b"m", [[b"one", b"1"], [b"two", b"2"]]], "ZMPOP")
    check(c.call("ZMPOP", "1", "m", "MAX", "COUNT", "5"), [b"m", [[b"three", b"3"]]], "ZMPOP of all")
    check(c.call("EXISTS", "m"), 0, "the sorted set gone")
    check(str(c.call("LMPOP", "2", "none", "a", "LEFT")),
          "WRONGTYPE Operation against a key holding the wrong kind of value", "LMPOP of a sorted set")
    for command, error in [(("LMPOP", "0", "l", "LEFT"), "ERR numkeys should be greater than 0"),
                           (("LMPOP", "2", "l", "LEFT"), "ERR syntax error"),
                           (("LMPOP", "1", "l", "UP"), "ERR syntax error"),
                           (("LMPOP", "1", "l", "LEFT", "COUNT", "1", "COUNT", "2"), "ERR syntax error"),
                           (("ZMPOP", "1", "a", "MIN", "COUNT", "0"), "ERR count should be greater than 0"),
                           (("BLMPOP", "x", "1", "l", "LEFT"), "ERR timeout is not a float or out of range"),
                           (("BLMPOP", "x", "0", "l", "LEFT"), "ERR numkeys should be greater than 0")]:
        check(str(c.call(*command)), error, command)



def bitmaps(c):
    """SETBIT, GETBIT, BITCOUNT, BITPOS, BITOP and BITFIELD as redis-server
    answers them."""
    c.call("FLUSHDB")
    c.calls([("SET", "s", "foobar"), ("RPUSH", "l", "a"), ("SET", "e", ""), ("ZADD", "z", "1", "m")])
    wrongtype = "WRONGTYPE Operation against a key holding the wrong kind of value"
    for command, want in [
            (("BITCOUNT", "s"), 26), (("BITCOUNT", "s", "1", "1"), 6), (("BITCOUNT", "s", "1", "1", "BIT"), 1),
            (("BITCOUNT", "s", "5", "30", "BIT"), 17), (("BITCOUNT", "s", "-5", "-10"), 0),
            (("BITCOUNT", "none", "a", "b"), 0), (("BITCOUNT", "s", "-1", "-5", "xx"), 0), (("BITCOUNT", "e"), 0),
            (("BITPOS", "s", "1", "7", "15", "BIT"), 9), (("BITPOS", "s", "0", "0", "-1", "BIT"), 0),
            (("BITPOS", "none", "0"), 0), (("BITPOS", "none", "1", "a"), -1), (("BITPOS", "e", "0"), -1),
            (("GETBIT", "s", "1"), 1), (("GETBIT", "s", "4294967295"), 0), (("SETBIT", "b", "7", "1"), 0),
            (("GET", "b"), b"\x01"), (("SETBIT", "b", "100", "1"), 0), (("STRLEN", "b"), 13),
            (("BITPOS", "b", "1", "2"), 100), (("BITOP", "AND", "d", "s", "none"), 6), (("GET", "d"), b"\0" * 6),
            (("BITOP", "NOT", "d", "s"), 6), (("GET", "d"), bytes(255 - b for b in b"foobar")),
            (("BITOP", "OR", "d", "none", "none"), 0), (("EXISTS", "d"), 0), (("BITOP", "OR", "l", "s"), 6),
            (("TYPE", "l"), "string"),
            (("BITFIELD", "f", "SET", "u8", "0", "255", "GET", "u8", "0", "GET", "i8", "0"), [0, 255, -1]),
            (("BITFIELD", "f", "OVERFLOW", "SAT", "INCRBY", "u8", "0", "300"), [255]),
            (("BITFIELD", "f", "OVERFLOW", "FAIL", "INCRBY", "u8", "0", "1", "GET", "u8", "0"), [None, 255]),
            (("BITFIELD", "f", "SET", "i64", "8", "-1", "GET", "u63", "8", "GET", "i64", "8"),
             [0, 9223372036854775807, -1]),
            (("BITFIELD", "f", "GET", "u8", "#2", "SET", "u8", "#2", "7", "GET", "u8", "16"), [255, 255, 7]),
            (("BITFIELD", "f", "OVERFLOW", "WRAP", "SET", "i8", "0", "200", "GET", "i8", "0"), [-1, -56]),
            (("BITFIELD", "f", "OVERFLOW", "SAT", "INCRBY", "i8", "0", "-300"), [-128]),
            (("BITFIELD", "g", "OVERFLOW", "FAIL", "INCRBY", "u2", "100", "5"), [None]), (("STRLEN", "g"), 13),
            (("BITFIELD_RO", "f", "GET", "u8", "0", "GET", "i4", "4"), [128, 0]), (("BITFIELD", "none"), []),
            (("EXISTS", "none"), 0)]:
        check(c.call(*command), want, command)
    for command, error in [
            (("BITCOUNT", "s", "1"), "ERR syntax error"),
            (("BITCOUNT", "s", "a", "b"), "ERR value is not an integer or out of range"),
            (("BITPOS", "s", "2"), "ERR The bit argument must be 1 or 0."),
            (("SETBIT", "s", "4294967296", "1"), "ERR bit offset is not an integer or out of range"),
            (("SETBIT", "s", "0", "2"), "ERR bit is not an integer or out of range"),
            (("BITOP", "NOT", "d", "s", "none"), "ERR BITOP NOT must be called with a single source key."),
            (("BITOP", "FOO", "d", "s"), "ERR syntax error"),
            (("BITFIELD", "f", "GET", "u64", "0"),
             "ERR Invalid bitfield type. Use something like i16 u8. Note that u64 is not supported but i64 is."),
            (("BITFIELD", "f", "OVERFLOW", "WHAT", "GET", "u8", "0"), "ERR Invalid OVERFLOW type specified"),
            (("BITFIELD_RO", "f", "SET", "u8", "0", "1"), "ERR BITFIELD_RO only supports the GET subcommand"),
            (("SETBIT", "z", "0", "1"), wrongtype), (("GETBIT", "z", "0"), wrongtype),
            (("BITFIELD", "z", "GET", "u8", "0"), wrongtype)]:
        check(str(c.call(*command)), error, command)


def hyperloglogs(c):
    """PFADD, PFCOUNT and PFMERGE: Redis's HyperLogLog, byte for byte."""
    c.call("FLUSHDB")
    check(c.call("PFADD", "h", "a", "b", "c"), 1, "PFADD")
    check(c.call("GET", "h"), b"HYLL\x01\0\0\0\0\0\0\0\0\0\0\x80`\xf3\x80P\xb1\x84K\xfb\x80BZ", "its sparse bytes")
    check(c.call("PFCOUNT", "h"), 3, "PFCOUNT")
    check(c.call("GET", "h"), b"HYLL\x01\0\0\0\x03\0\0\0\0\0\0\0`\xf3\x80P\xb1\x84K\xfb\x80BZ", "the count cached")
    check(c.call("PFADD", "h", "a"), 0, "an element already counted")
    check(c.call("PFADD", "h2", "x", "y"), 1, "another")
    check(c.call("PFMERGE", "h3", "h", "h2"), "OK", "PFMERGE")
    check(c.call("PFDEBUG", "DECODE", "h3"), b"Z:8436 v:1,1 Z:4274 v:2,1 Z:2220 v:3,1 Z:847 v:1,1 Z:593 v:2,1 z:9",
          "the merge's opcodes")
    check(c.call("PFCOUNT", "h", "h2", "none"), 5, "the count of a union")
    check(c.call("PFCOUNT", "none"), 0, "of no key")
    for i in range(0, 1000, 100):
        c.call("PFADD", "big", *["e%d" % j for j in range(i, i + 100)])
    check([c.call("PFDEBUG", "ENCODING", "big"), c.call("STRLEN", "big"), c.call("PFCOUNT", "big")],
          ["sparse", 1906, 1008], "1000 elements, sparse")
    for i in range(1000, 3000, 100):
        c.call("PFADD", "big", *["e%d" % j for j in range(i, i + 100)])
    check([c.call("PFDEBUG", "ENCODING", "big"), c.call("STRLEN", "big"), c.call("PFCOUNT", "big")],
          ["dense", 12304, 2979], "3000 elements, dense")
    check(hashlib.sha256(c.call("GET", "big")).hexdigest(),
          "a79c6647dea1e8570562e201a1bc6571d88845e7fb45f82fd0ea810e49c9d5ff", "the dense registers")
    c.calls([("SET", "s", "foobar"), ("RPUSH", "l", "a"), ("CONFIG", "SET", "hll-sparse-max-bytes", "100")])
    c.call("PFADD", "small", *["x%d" % i for i in range(40)])
    check(c.call("PFDEBUG", "ENCODING", "small"), "dense", "dense past hll-sparse-max-bytes")
    check(c.call("CONFIG", "SET", "hll-sparse-max-bytes", "3kb"), "OK", "a memory value")
    check(c.call("CONFIG", "GET", "hll-sparse-max-bytes"), [b"hll-sparse-max-bytes", b"3072"], "read back")
    c.call("CONFIG", "SET", "hll-sparse-max-bytes", "3000")
    for command, error in [(("PFADD", "s", "a"), "WRONGTYPE Key is not a valid HyperLogLog string value."),
                           (("PFMERGE", "h", "s"), "WRONGTYPE Key is not a valid HyperLogLog string value."),
                           (("PFCOUNT", "l"), "WRONGTYPE Operation against a key holding the wrong kind of value"),
                           (("PFDEBUG", "FOO", "h"), "ERR Unknown PFDEBUG subcommand 'FOO'"),
                           (("PFDEBUG", "ENCODING", "none"), "ERR The specified key does not exist"),
                           (("CONFIG", "SET", "hll-sparse-max-bytes", "-5"), "ERR CONFIG SET failed (possibly related "
                            "to argument 'hll-sparse-max-bytes') - argument must be a memory value")]:
        check(str(c.call(*command)), error, command)


def wrongtype(c):
    c.call("FLUSHDB")
    c.calls([("SET", "s", "v"), ("RPUSH", "l", "a"), ("HSET", "h", "f", "v"), ("SADD", "S", "m"),
             ("ZADD", "z", "1", "m")])
    for command in (("GET", "l"), ("INCR", "h"), ("APPEND", "S", "x"), ("HGET", "s", "f"), ("LPUSH", "h", "x"),
                    ("SADD", "z", "x"), ("ZADD", "S", "1", "x"), ("LRANGE", "s", 0, 1), ("SMEMBERS", "l"),
                    ("ZSCORE", "h", "f"), ("HGETALL", "z"), ("LLEN", "z"), ("SET", "h", "x", "GET")):
        check(str(c.call(*command)), "WRONGTYPE Operation against a key holding the wrong kind of value", command)
    check(c.call("SET", "l", "now a string"), "OK", "SET overwrites any type")
    check(c.call("TYPE", "l"), "string", "its type")
    check(c.call("MGET", "s", "l", "h"), [b"v", b"now a string", None], "MGET of a hash is nil")


def transactions(c, port):
    c.call("FLUSHDB")
    check(c.call("MULTI"), "OK", "MULTI")
    check(c.call("SET", "a", "1"), "QUEUED", "queued")
    check(c.call("INCR", "a"), "QUEUED", "queued")
    check(c.call("LPUSH", "a", "x"), "QUEUED", "queued")
    check(c.call("GET", "a"), "QUEUED", "queued")
    got = c.call("EXEC")
    check(got[:2] + got[3:], ["OK", 2, b"2"], "EXEC's replies")
    check(is_error(got[2], "WRONGTYPE"), True, "a failed command, the others kept")
    check(str(c.call("EXEC")), "ERR EXEC without MULTI", "EXEC alone")
    # MSET over a key of another kind inside EXEC: its one statement fails
    # and is undone, the pairs go one at a time, the block goes on.
    c.call("RPUSH", "ml", "x")
    c.call("MULTI")
    c.call("MSET", "m1", "1", "ml", "2", "m2", "3")
    c.call("GET", "ml")
    c.call("INCR", "m1")
    check(c.call("EXEC"), ["OK", b"2", 2], "MSET over a list in EXEC")
    check(c.call("MGET", "m1", "ml", "m2"), [b"2", b"2", b"3"], "MSET's keys after EXEC")
    c.call("MULTI")
    check(str(c.call("MULTI")), "ERR MULTI calls can not be nested", "nested MULTI")
    check(is_error(c.call("NOSUCH")), True, "an unknown command")
    check(c.call("SET", "b", "1"), "QUEUED", "queued after it")
    check(str(c.call("EXEC")), "EXECABORT Transaction discarded because of previous errors.", "EXECABORT")
    check(c.call("EXISTS", "b"), 0, "nothing ran")
    c.call("MULTI")
    c.call("SET", "b", "1")
    check(c.call("DISCARD"), "OK", "DISCARD")
    check(c.call("EXISTS", "b"), 0, "discarded")
    check(str(c.call("DISCARD")), "ERR DISCARD without MULTI", "DISCARD alone")
    # WATCH: another connection's write aborts EXEC.
    other = Conn(port)
    check(c.call("WATCH", "a"), "OK", "WATCH")
    other.call("SET", "a", "10")
    c.call("MULTI")
    c.call("INCR", "a")
    check(c.call("EXEC"), None, "EXEC after a watched key changed")
    check(c.call("GET", "a"), b"10", "nothing ran")
    c.call("WATCH", "a")
    c.call("MULTI")
    c.call("INCR", "a")
    check(c.call("EXEC"), [11], "EXEC of an unchanged watch")
    c.call("WATCH", "a")
    check(c.call("UNWATCH"), "OK", "UNWATCH")
    other.call("SET", "a", "20")
    c.call("MULTI")
    c.call("INCR", "a")
    check(c.call("EXEC"), [21], "after UNWATCH")
    c.call("MULTI")
    check(str(c.call("WATCH", "a")), "ERR WATCH inside MULTI is not allowed", "WATCH in MULTI")
    c.call("DISCARD")
    other.close()


# WATCH's cases: what the watching client sets up, how long it waits before WATCH,
# how long after, what another client does then, and EXEC's reply in Redis 7.
LEASE = [("SET", "lease", "held")]
SHORT = [("SET", "lease", "held", "PX", "100")]
GONE = [("SET", "lease", "held", "PX", "40")]
WATCH_CASES = [
    ("unchanged", LEASE, 0, 0, [], ["OK"]),
    ("written by another client", LEASE, 0, 0, [("SET", "lease", "x")], None),
    ("written with the same value", LEASE, 0, 0, [("SET", "lease", "held")], None),
    ("missing, left so", [], 0, 0, [], ["OK"]),
    ("missing, deleted", [], 0, 0, [("DEL", "lease")], ["OK"]),
    ("its deadline passed", SHORT, 0, 0.2, [], None),
    ("its deadline passed, then read", SHORT, 0, 0.2, [("GET", "lease")], None),
    ("past its deadline at WATCH", GONE, 0.15, 0, [], ["OK"]),
    ("past its deadline at WATCH, then read", GONE, 0.15, 0, [("GET", "lease")], ["OK"]),
    ("past its deadline at WATCH, then deleted", GONE, 0.15, 0, [("DEL", "lease")], ["OK"]),
    ("past its deadline at WATCH, then set", GONE, 0.15, 0, [("SET", "lease", "new")], None),
    ("past its deadline at WATCH, FLUSHALL", GONE, 0.15, 0, [("FLUSHALL",)], ["OK"]),
    ("FLUSHDB, the key missing", [("SET", "other", "1")], 0, 0, [("FLUSHDB",)], ["OK"]),
    ("FLUSHDB, the key there", LEASE, 0, 0, [("FLUSHDB",)], None),
    ("its name in another database", LEASE, 0, 0, [("SELECT", "2"), ("SET", "lease", "x"), ("SELECT", "0")],
     ["OK"]),
    ("EXPIRE", LEASE, 0, 0, [("EXPIRE", "lease", "100")], None),
    ("PERSIST", [("SET", "lease", "held", "EX", "100")], 0, 0, [("PERSIST", "lease")], None),
    ("an INCR that fails", [("SET", "lease", "abc")], 0, 0, [("INCR", "lease")], ["OK"]),
    ("an MSET of it among others", LEASE, 0, 0, [("MSET", "a", "1", "b", "2", "lease", "x", "c", "3")], None),
    ("an MSET of other keys", LEASE, 0, 0, [("MSET", "a", "1", "b", "2", "c", "3", "d", "4")], ["OK"]),
    ("a hash's new field", [("HSET", "lease", "f", "1")], 0, 0, [("HSET", "lease", "g", "2")], None),
    ("a hash past its deadline at WATCH, read", [("HSET", "lease", "f", "1"), ("PEXPIRE", "lease", "40")], 0.15, 0,
     [("HGET", "lease", "f")], ["OK"]),
    ("a list pushed", [("RPUSH", "lease", "a")], 0, 0, [("RPUSH", "lease", "b")], None),
    ("a list popped empty", [("RPUSH", "lease", "a")], 0, 0, [("LPOP", "lease")], None),
    ("renamed onto it", [("SET", "src", "1")], 0, 0, [("RENAME", "src", "lease")], None),
    ("renamed away", LEASE, 0, 0, [("RENAME", "lease", "dst")], None),
    ("a SETBIT that changes nothing", [("SETBIT", "lease", "3", "1")], 0, 0, [("SETBIT", "lease", "3", "1")],
     ["OK"]),
    ("a SETBIT that changes a bit", [("SETBIT", "lease", "3", "1")], 0, 0, [("SETBIT", "lease", "3", "0")], None),
    ("PFCOUNT caching its count", [("PFADD", "lease", "a")], 0, 0, [("PFCOUNT", "lease")], None),
    ("PFCOUNT of a cached count", [("PFADD", "lease", "a"), ("PFCOUNT", "lease")], 0, 0, [("PFCOUNT", "lease")],
     ["OK"]),
    ("PFADD of an element counted", [("PFADD", "lease", "a")], 0, 0, [("PFADD", "lease", "a")], ["OK"]),
    ("ZUNIONSTORE onto it", [("ZADD", "src", "1", "m")], 0, 0, [("ZUNIONSTORE", "lease", "1", "src")], None),
    ("an empty ZINTERSTORE, the key missing", [], 0, 0, [("ZINTERSTORE", "lease", "1", "none")], ["OK"]),
    ("an empty BITOP, the key missing", [], 0, 0, [("BITOP", "OR", "lease", "none")], ["OK"]),
    ("LMPOP of it", [("RPUSH", "lease", "a", "b")], 0, 0, [("LMPOP", "1", "lease", "LEFT")], None),
]


def watch_cases(port):
    """WATCH as Redis 7 has it: any change of a watched key aborts EXEC, and
    so does its deadline passing (Redis 6.0.9); a key past its deadline at
    WATCH is missing, and its deletion no change; other keys are nothing to
    it, however many are written. The replies, one list per case."""
    a, b = Conn(port), Conn(port)
    replies = []
    for name, setup, before, after, then, _ in WATCH_CASES:
        a.call("FLUSHALL")
        for command in setup:
            a.call(*command)
        time.sleep(before)
        a.call("WATCH", "lease")
        time.sleep(after)
        for command in then:
            b.call(*command)
        a.call("MULTI")
        a.call("SET", "marker", "published")
        replies.append([a.call("EXEC"), a.call("EXISTS", "marker")])
    a.call("FLUSHALL")
    a.calls([("SET", "k1", "1"), ("SET", "k2", "1")])
    a.call("WATCH", "k1", "k2")
    a.call("WATCH", "k1")
    b.call("INCR", "k2")
    a.call("MULTI")
    replies.append([a.call("EXEC")])
    a.call("WATCH", "k1")
    a.call("SET", "k1", "2")
    a.call("MULTI")
    replies.append([a.call("EXEC")])
    a.call("MULTI")
    replies.append([a.call("EXEC")])
    # Writes of other keys never abort it.
    watchers = [Conn(port) for _ in range(8)]
    aborted = 0
    for batch in range(2):
        for i, w in enumerate(watchers):
            w.call("SET", "customer:%d" % i, "v")
            w.call("WATCH", "customer:%d" % i)
            w.call("MULTI")
            w.call("GET", "customer:%d" % i)
        b.calls([("SET", "order:%d:%d" % (batch, j), "x") for j in range(4096)])
        aborted += sum(w.call("EXEC") is None for w in watchers)
    replies.append([aborted])
    for conn in [a, b] + watchers:
        conn.close()
    return replies


def watch_wanted():
    return ([[want, 1 if want else 0] for _, _, _, _, _, want in WATCH_CASES] +
            [[None], [None], [[]], [0]])


def watch_sql(program, server):
    """SQL's commits of the keys' rows end WATCH as Redis's writes do: a
    rollback, or a savepoint's, changes nothing; a change and its undoing
    in two commits still does. An EXEC waiting on SQL's lock of a watched
    key aborts once SQL commits. A BLPOP takes a list SQL makes."""
    a, b = Conn(server.redis), Conn(server.redis)
    url = "postgresql://dsadb@127.0.0.1:%d/dsadb" % server.port

    def sql(text):
        done = subprocess.run([program, url, "-c", text], stdin=subprocess.DEVNULL, capture_output=True,
                              text=True, timeout=60)
        check(done.returncode, 0, ("SQL", text, done.stderr))

    def update(value, key="k"):
        return "UPDATE redis.db0 SET v = '%s'::bytea WHERE k = '%s'::bytea" % (value, key)
    cases = [
        ("an SQL commit", "k", [update("20")], None),
        ("an SQL rollback", "k", ["BEGIN; " + update("20") + "; ROLLBACK"], ["OK"]),
        ("a savepoint's rollback", "k", ["BEGIN; SAVEPOINT s; " + update("20") + "; ROLLBACK TO SAVEPOINT s; COMMIT"],
         ["OK"]),
        ("a change and its undoing", "k", [update("20"), update("10")], None),
        ("another key's row", "k", [update("x", "other")], ["OK"]),
        ("the row deleted", "k", ["DELETE FROM redis.db0 WHERE k = 'k'::bytea"], None),
        ("TRUNCATE", "k", ["TRUNCATE redis.db0"], None),
        ("a missing key's row made", "new", ["INSERT INTO redis.db0 (k, kind, v) VALUES ('new'::bytea, 'string', "
                                             "'q'::bytea)"], None),
        ("a hash's field", "h", ["UPDATE redis.db0_hash SET v = '9'::bytea WHERE k = 'h'::bytea"], None),
    ]
    for name, key, statements, want in cases:
        a.call("FLUSHALL")
        a.calls([("SET", "k", "10"), ("SET", "other", "1"), ("HSET", "h", "f", "1")])
        a.call("WATCH", key)
        for text in statements:
            sql(text)
        a.call("MULTI")
        a.call("SET", "marker", "1")
        check(a.call("EXEC"), want, ("WATCH and SQL", name))
    a.call("FLUSHALL")
    a.call("SET", "k", "10")
    a.call("WATCH", "k")
    shell = subprocess.Popen([program, url, "--shell"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True)
    shell.stdin.write("BEGIN;\n" + update("20") + ";\n")
    shell.stdin.flush()
    while not shell.stdout.readline().startswith("UPDATE"):
        pass
    a.call("MULTI")
    a.call("SET", "k", "11")
    a.send_raw(Conn.encode(["EXEC"]))
    time.sleep(0.3)
    shell.stdin.write("COMMIT;\n")
    shell.stdin.close()
    shell.stdout.read()
    shell.wait()
    check(a.reply(), None, "an EXEC that waited on SQL's lock of a watched key")
    check(a.call("GET", "k"), b"20", "SQL's value kept")
    b.send_raw(Conn.encode(["BLPOP", "q", "5"]))
    time.sleep(0.2)
    sql("BEGIN; INSERT INTO redis.db0 (k, kind, n, lo, hi) VALUES ('q'::bytea, 'list', 1, 0, 0); "
        "INSERT INTO redis.db0_list (k, i, v) VALUES ('q'::bytea, 0, 'x'::bytea); COMMIT")
    check(b.reply(), [b"q", b"x"], "BLPOP of a list SQL made")
    a.close()
    b.close()


def more(c):
    """ZRANGESTORE, ZREMRANGEBY*, ZSCAN, S*STORE, SINTERCARD, SMOVE, LPOS,
    LINSERT, COPY, HRANDFIELD and ZRANDMEMBER."""
    c.call("FLUSHDB")
    c.call("ZADD", "z", "1", "a", "2", "b", "3", "c", "4", "d")
    check(c.call("ZRANGESTORE", "dst", "z", "1", "2"), 2, "ZRANGESTORE")
    check(c.call("ZRANGE", "dst", 0, -1, "WITHSCORES"), [b"b", b"2", b"c", b"3"], "the stored range")
    check(c.call("ZRANGESTORE", "dst", "z", "(1", "+inf", "BYSCORE", "LIMIT", "0", "1"), 1, "BYSCORE LIMIT")
    check(c.call("ZRANGESTORE", "dst", "nope", "0", "-1"), 0, "of no key")
    check(c.call("EXISTS", "dst"), 0, "the destination removed")
    check(c.call("ZREMRANGEBYSCORE", "z", "(1", "2"), 1, "ZREMRANGEBYSCORE")
    check(c.call("ZREMRANGEBYRANK", "z", "-1", "-1"), 1, "ZREMRANGEBYRANK")
    check(c.call("ZRANGE", "z", 0, -1), [b"a", b"c"], "what is left")
    c.call("ZADD", "lex", "0", "a", "0", "b", "0", "c")
    check(c.call("ZREMRANGEBYLEX", "lex", "[a", "(c"), 2, "ZREMRANGEBYLEX")
    check(c.call("ZSCAN", "z", "0"), [b"0", [b"a", b"1", b"c", b"3"]], "ZSCAN")
    check(c.call("ZSCAN", "z", "0", "MATCH", "c"), [b"0", [b"c", b"3"]], "ZSCAN MATCH")
    check(c.call("ZRANDMEMBER", "z") in (b"a", b"c"), True, "ZRANDMEMBER")
    check(len(c.call("ZRANDMEMBER", "z", "-5", "WITHSCORES")), 10, "ZRANDMEMBER with repeats")
    c.call("SADD", "s1", "a", "b", "c")
    c.call("SADD", "s2", "b", "c", "d")
    check(c.call("SINTERSTORE", "si", "s1", "s2"), 2, "SINTERSTORE")
    check(sorted(c.call("SMEMBERS", "si")), [b"b", b"c"], "its members")
    check(c.call("SUNIONSTORE", "su", "s1", "s2"), 4, "SUNIONSTORE")
    check(c.call("SDIFFSTORE", "sd", "s1", "s2"), 1, "SDIFFSTORE")
    check(c.call("SINTERCARD", "2", "s1", "s2"), 2, "SINTERCARD")
    check(c.call("SINTERCARD", "2", "s1", "s2", "LIMIT", "1"), 1, "SINTERCARD LIMIT")
    check(str(c.call("SINTERCARD", "0", "s1")), "ERR numkeys should be greater than 0", "SINTERCARD 0")
    check(c.call("SMOVE", "s1", "s3", "a"), 1, "SMOVE")
    check(c.call("SMOVE", "s1", "s3", "a"), 0, "SMOVE of a member gone")
    check(sorted(c.call("SMEMBERS", "s3")), [b"a"], "moved")
    c.call("RPUSH", "l", "a", "b", "c", "b", "d", "b")
    check(c.call("LPOS", "l", "b"), 1, "LPOS")
    check(c.call("LPOS", "l", "b", "RANK", "2"), 3, "LPOS RANK")
    check(c.call("LPOS", "l", "b", "RANK", "-1"), 5, "LPOS from the tail")
    check(c.call("LPOS", "l", "b", "COUNT", "0"), [1, 3, 5], "LPOS COUNT 0")
    check(c.call("LPOS", "l", "b", "COUNT", "2", "MAXLEN", "3"), [1], "LPOS MAXLEN")
    check(c.call("LPOS", "l", "z"), None, "LPOS of none")
    check(c.call("LINSERT", "l", "BEFORE", "c", "x"), 7, "LINSERT BEFORE")
    check(c.call("LINSERT", "l", "AFTER", "c", "y"), 8, "LINSERT AFTER")
    check(c.call("LINSERT", "l", "AFTER", "nope", "y"), -1, "LINSERT of no pivot")
    check(c.call("LINSERT", "none", "AFTER", "a", "y"), 0, "LINSERT of no key")
    for i in range(12):
        c.call("LINSERT", "l", "BEFORE", "d", "n%d" % i)
    check(c.call("LRANGE", "l", 0, 4), [b"a", b"b", b"x", b"c", b"y"], "the list in order")
    check(c.call("LRANGE", "l", 5, 7), [b"b", b"n0", b"n1"], "inserted many times")
    check(c.call("LLEN", "l"), 20, "its length")
    c.call("SET", "str", "v", "EX", "100")
    check(c.call("COPY", "str", "str2"), 1, "COPY")
    check((c.call("GET", "str2"), c.call("TTL", "str2") > 0), (b"v", True), "a copy with its deadline")
    check(c.call("COPY", "str", "str2"), 0, "COPY onto a key")
    check(c.call("COPY", "l", "str2", "REPLACE"), 1, "COPY REPLACE")
    check(c.call("LRANGE", "str2", 0, 2), [b"a", b"b", b"x"], "a list copied")
    check(c.call("COPY", "z", "z", "DB", "3"), 1, "COPY to another database")
    c.call("SELECT", "3")
    check(c.call("ZRANGE", "z", 0, -1, "WITHSCORES"), [b"a", b"1", b"c", b"3"], "there")
    c.call("FLUSHDB")
    c.call("SELECT", "0")
    c.call("HSET", "h", "f1", "v1", "f2", "v2")
    check(c.call("HRANDFIELD", "h") in (b"f1", b"f2"), True, "HRANDFIELD")
    check(sorted(c.call("HRANDFIELD", "h", "5")), [b"f1", b"f2"], "HRANDFIELD with a count")
    check(len(c.call("HRANDFIELD", "h", "-4", "WITHVALUES")), 8, "HRANDFIELD repeating")


def pubsub(port):
    """SUBSCRIBE, PSUBSCRIBE, PUBLISH, PUBSUB, the subscribed context, and
    RESP3's pushes."""
    a, b = Conn(port), Conn(port)
    check(a.call("SUBSCRIBE", "news", "sport"), [b"subscribe", b"news", 1], "SUBSCRIBE")
    check(a.reply(), [b"subscribe", b"sport", 2], "the second channel")
    check(a.call("PSUBSCRIBE", "ev:*"), [b"psubscribe", b"ev:*", 3], "PSUBSCRIBE")
    check(str(a.call("GET", "x")), "ERR Can't execute 'get': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / "
          "RESET are allowed in this context", "the subscribed context")
    check(a.call("PING"), [b"pong", b""], "PING while subscribed")
    check(b.call("PUBLISH", "news", "hello"), 1, "PUBLISH")
    check(a.reply(), [b"message", b"news", b"hello"], "the message")
    check(b.call("PUBLISH", "ev:1", "x"), 1, "PUBLISH to a pattern")
    check(a.reply(), [b"pmessage", b"ev:*", b"ev:1", b"x"], "the pattern's message")
    check(b.call("PUBLISH", "nobody", "x"), 0, "PUBLISH to none")
    check(sorted(b.call("PUBSUB", "CHANNELS")), [b"news", b"sport"], "PUBSUB CHANNELS")
    check(b.call("PUBSUB", "NUMSUB", "news", "nobody"), [b"news", 1, b"nobody", 0], "PUBSUB NUMSUB")
    check(b.call("PUBSUB", "NUMPAT"), 1, "PUBSUB NUMPAT")
    check(a.call("UNSUBSCRIBE", "news"), [b"unsubscribe", b"news", 2], "UNSUBSCRIBE")
    check(a.call("PUNSUBSCRIBE"), [b"punsubscribe", b"ev:*", 1], "PUNSUBSCRIBE all")
    check(a.call("UNSUBSCRIBE"), [b"unsubscribe", b"sport", 0], "UNSUBSCRIBE all")
    check(a.call("GET", "x"), None, "commands again")
    three = Conn(port)
    three.call("HELLO", "3")
    check(three.call("SUBSCRIBE", "n3"), [b"subscribe", b"n3", 1], "a push")
    check(three.call("GET", "x"), None, "RESP3 has no subscribed context")
    b.call("PUBLISH", "n3", "three")
    check(three.reply(), [b"message", b"n3", b"three"], "a message pushed")
    for conn in (a, b, three):
        conn.close()


def blocking(port):
    """BLPOP, BRPOP, BZPOPMIN, BLMOVE, BRPOPLPUSH, BLMPOP and BZMPOP: an
    element already there, one that comes later, a timeout, and MULTI."""
    a, b = Conn(port), Conn(port)
    a.call("DEL", "q", "q2", "z", "dst")
    a.call("RPUSH", "q", "first")
    check(a.call("BLPOP", "q", "0"), [b"q", b"first"], "BLPOP of one there")
    started = time.time()
    check(a.call("BLPOP", "q", "0.2"), None, "BLPOP's timeout")
    check(time.time() - started >= 0.15, True, "it waited")
    a.send_raw(Conn.encode(["BRPOP", "q", "q2", "5"]))
    time.sleep(0.2)
    b.call("RPUSH", "q2", "later")
    check(a.reply(), [b"q2", b"later"], "BRPOP of one pushed later")
    a.send_raw(Conn.encode(["BZPOPMIN", "z", "5"]))
    time.sleep(0.2)
    b.call("ZADD", "z", "2", "m", "1", "n")
    check(a.reply(), [b"z", b"n", b"1"], "BZPOPMIN")
    a.send_raw(Conn.encode(["BLMOVE", "q", "dst", "LEFT", "RIGHT", "5"]))
    time.sleep(0.2)
    b.call("LPUSH", "q", "moved")
    check(a.reply(), b"moved", "BLMOVE")
    check(a.call("BRPOPLPUSH", "none", "dst", "0.1"), None, "BRPOPLPUSH's timeout")
    check(str(a.call("BLPOP", "q", "-1")), "ERR timeout is negative", "a negative timeout")
    check(str(a.call("BLPOP", "q", "x")), "ERR timeout is not a float or out of range", "a bad timeout")
    a.send_raw(Conn.encode(["BLMPOP", "5", "2", "q", "q3", "RIGHT", "COUNT", "2"]))
    time.sleep(0.2)
    b.call("RPUSH", "q3", "x", "y", "z")
    check(a.reply(), [b"q3", [b"z", b"y"]], "BLMPOP of what was pushed later")
    a.send_raw(Conn.encode(["BZMPOP", "5", "1", "z2", "MAX"]))
    time.sleep(0.2)
    b.call("ZADD", "z2", "2", "m", "1", "n")
    check(a.reply(), [b"z2", [[b"m", b"2"]]], "BZMPOP")
    check(a.call("BZMPOP", "0.1", "1", "none", "MIN"), None, "BZMPOP's timeout")
    a.call("MULTI")
    a.call("BLPOP", "none", "0")
    a.call("BLMPOP", "0", "1", "none", "LEFT")
    check(a.call("EXEC"), [None, None], "MULTI does not block")
    # Two waiting: each gets one.
    c = Conn(port)
    a.send_raw(Conn.encode(["BLPOP", "w", "5"]))
    c.send_raw(Conn.encode(["BLPOP", "w", "5"]))
    time.sleep(0.2)
    b.call("RPUSH", "w", "x", "y")
    check(sorted([a.reply()[1], c.reply()[1]]), [b"x", b"y"], "two waiting")
    for conn in (a, b, c):
        conn.close()


def scan_while_deleting(c):
    """SCAN's cursor is a key's hash: keys removed during the scan make it
    skip none of the others."""
    c.call("FLUSHDB")
    names = ["key:%d" % i for i in range(300)]
    c.calls([("SET", k, "v") for k in names])
    seen, cursor, removed = set(), b"0", 0
    while True:
        cursor, batch = c.call("SCAN", cursor, "COUNT", "17")
        for k in batch:
            seen.add(k.decode())
        for k in batch[:5]:
            removed += c.call("DEL", k)
        if cursor == b"0":
            break
    check(seen, set(names), "every key seen once while others went")
    check(c.call("DBSIZE"), 300 - removed, "the rest left")


def protocol(c, port):
    c.call("FLUSHDB")
    # Pipelined commands, and inline ones.
    check(c.calls([("SET", "p", str(i)) for i in range(50)] + [("GET", "p")])[-1], b"49", "pipelined")
    c.send_raw(b"SET inline \"two words\"\r\nGET inline\r\n\r\nPING\r\n")
    check([c.reply(), c.reply(), c.reply()], ["OK", b"two words", "PONG"], "inline commands")
    check(str(c.call("NOSUCH", "a", "b")), "ERR unknown command 'NOSUCH', with args beginning with: 'a' 'b' ",
          "an unknown command")
    check(str(c.call("GET")), "ERR wrong number of arguments for 'get' command", "a wrong count")
    check(c.call("COMMAND", "COUNT") > 100, True, "COMMAND COUNT")
    check("redis_version" in c.call("INFO").decode(), True, "INFO")
    check(c.call("CLIENT", "SETNAME", "tester"), "OK", "CLIENT SETNAME")
    check(c.call("CLIENT", "GETNAME"), b"tester", "CLIENT GETNAME")
    check(isinstance(c.call("CLIENT", "ID"), int), True, "CLIENT ID")
    check(len(c.call("TIME")), 2, "TIME")
    check(c.call("CONFIG", "GET", "databases"), [b"databases", b"16"], "CONFIG GET")
    # RESP3 after HELLO 3: maps, nulls and doubles of their own.
    three = Conn(port)
    hello = dict(three.call("HELLO", "3"))
    check((hello[b"server"], hello[b"proto"]), (b"redis", 3), "HELLO 3")
    three.call("HSET", "h", "f", "v")
    check(three.call("HGETALL", "h"), [(b"f", b"v")], "a map")
    check(three.call("GET", "nope"), None, "RESP3's null")
    three.call("ZADD", "z", "1.5", "m")
    check(three.call("ZSCORE", "z", "m"), 1.5, "a double")
    check(three.call("ZRANGE", "z", 0, -1, "WITHSCORES"), [[b"m", 1.5]], "pairs")
    check(str(three.call("HELLO", "4")), "NOPROTO unsupported protocol version", "HELLO 4")
    three.close()
    # A protocol error closes the connection, as Redis does.
    bad = Conn(port)
    bad.send_raw(b"*1\r\n$x\r\n")
    check(str(bad.reply()), "ERR Protocol error: invalid bulk length", "a bad bulk length")
    try:
        bad.call("PING")
        closed = False
    except (EOFError, OSError):
        closed = True
    check(closed, True, "closed after it")
    bad.close()
    q = Conn(port)
    check(q.call("QUIT"), "OK", "QUIT")
    q.close()


def sql_and_restart(server, c):
    c.call("FLUSHALL")
    c.calls([("SET", "greeting", "hello"), ("HSET", "user:1", "name", "ada"), ("RPUSH", "jobs", "a", "b"),
             ("ZADD", "board", "5", "x"), ("SET", "temp", "t", "EX", "1000")])
    c.close()
    server.stop()
    server.start()
    c = Conn(server.redis)
    check(c.call("GET", "greeting"), b"hello", "a string after a restart")
    check(c.call("HGET", "user:1", "name"), b"ada", "a hash")
    check(c.call("LRANGE", "jobs", 0, -1), [b"a", b"b"], "a list")
    check(c.call("ZSCORE", "board", "x"), b"5", "a sorted set")
    check(900 < c.call("TTL", "temp") <= 1000, True, "a deadline")
    check(c.call("DBSIZE"), 5, "DBSIZE after a restart")
    check("db0:keys=5,expires=1" in c.call("INFO", "keyspace").decode(), True, "INFO keyspace after a restart")
    try:
        import psycopg
    except ImportError:
        psycopg = None
    if psycopg:
        with psycopg.connect(host="127.0.0.1", port=server.port, user="dsadb", dbname="dsadb",
                             autocommit=True) as pg:
            rows = pg.execute("SELECT k, kind, v FROM redis.db0 WHERE kind = 'string' ORDER BY k").fetchall()
            check([(bytes(k), kind, bytes(v)) for k, kind, v in rows],
                  [(b"greeting", "string", b"hello"), (b"temp", "string", b"t")], "the keys as SQL's rows")
            check(pg.execute("SELECT f, v FROM redis.db0_hash").fetchall(), [(b"name", b"ada")], "a hash's fields")
            pg.execute("INSERT INTO redis.db0 VALUES ('from sql'::bytea, 'string', 'written by SQL'::bytea, NULL)")
        check(c.call("GET", "from sql"), b"written by SQL", "a row SQL wrote")
        # A write of a row an SQL transaction holds waits for it, then runs.
        with psycopg.connect(host="127.0.0.1", port=server.port, user="dsadb", dbname="dsadb") as pg:
            pg.execute("UPDATE redis.db0 SET v = 'held'::bytea WHERE k = 'greeting'::bytea")
            c.send_raw(Conn.encode(["SET", "greeting", "from redis"]))
            time.sleep(0.3)
            c.sock.settimeout(0.2)
            try:
                early = c.reply()
            except socket.timeout:
                early = "waited"
            c.sock.settimeout(20)
            check(early, "waited", "the write waits for the SQL transaction")
            pg.commit()
        check(c.reply(), "OK", "then runs")
        check(c.call("GET", "greeting"), b"from redis", "its value")
    return c


# ---- against Redis itself -----------------------------------------------------------

KEYS = ["k%d" % i for i in range(6)]
VALUES = ["0", "1", "-5", "10", "007", "3.5", "abc", "", "x y", "9223372036854775807"]


def random_command(rng):
    k = rng.choice(KEYS)
    o = rng.choice(KEYS)
    v = rng.choice(VALUES)
    m = rng.choice(["a", "b", "c", "d"])
    n = str(rng.randint(-3, 5))
    e = str(rng.randint(-3, 6))
    kind = rng.random()
    if kind < 0.27:
        return rng.choice([
            ["SET", k, v] + rng.choice([[], ["NX"], ["XX"], ["GET"], ["EX", "1000"], ["KEEPTTL"], ["XX", "GET"]]),
            ["GET", k], ["GETSET", k, v], ["GETDEL", k], ["SETNX", k, v], ["MSET", k, v, o, v],
            ["MSET", o, v, k, n, o, e, rng.choice(KEYS), v, k, v],
            ["MSETNX", k, v, o, v], ["MGET", k, o], ["INCR", k], ["DECR", k], ["INCRBY", k, n],
            ["DECRBY", k, n], ["APPEND", k, v], ["STRLEN", k], ["GETRANGE", k, n, str(rng.randint(-3, 9))],
            ["SETRANGE", k, str(rng.randint(0, 6)), v], ["INCRBYFLOAT", k, rng.choice(["0.5", "-1.25", "3", "1e2"])]])
    if kind < 0.42:
        return rng.choice([
            ["DEL", k, o], ["EXISTS", k, o], ["TYPE", k], ["RENAME", k, o], ["RENAMENX", k, o],
            ["EXPIRE", k, "1000"] + rng.choice([[], ["NX"], ["XX"], ["GT"], ["LT"]]), ["PERSIST", k], ["TTL", k],
            ["DBSIZE"], ["KEYS", rng.choice(["*", "k[0-2]", "k?"])], ["COPY", k, o] + rng.choice([[], ["REPLACE"]])])
    if kind < 0.56:
        return rng.choice([
            ["HSET", k, m, v] + rng.choice([[], [rng.choice("abcd"), v]]), ["HSETNX", k, m, v], ["HGET", k, m],
            ["HMGET", k, m, "zz"], ["HDEL", k, m, rng.choice("abcd")], ["HLEN", k], ["HEXISTS", k, m],
            ["HSTRLEN", k, m], ["HINCRBY", k, m, n], ["HINCRBYFLOAT", k, m, rng.choice(["0.5", "2"])], ["HKEYS", k],
            ["HVALS", k], ["HGETALL", k]])
    if kind < 0.72:
        return rng.choice([
            [rng.choice(["LPUSH", "RPUSH", "LPUSHX", "RPUSHX"]), k, v] + rng.choice([[], [m]]),
            [rng.choice(["LPOP", "RPOP"]), k] + rng.choice([[], [str(rng.randint(0, 3))]]), ["LLEN", k],
            ["LRANGE", k, n, e], ["LINDEX", k, n], ["LSET", k, n, v], ["LTRIM", k, n, e], ["LREM", k, n, v],
            ["LMOVE", k, o, rng.choice(["LEFT", "RIGHT"]), rng.choice(["LEFT", "RIGHT"])], ["RPOPLPUSH", k, o],
            ["LINSERT", k, rng.choice(["BEFORE", "AFTER"]), rng.choice(VALUES + ["a", "b"]), m],
            ["LPOS", k, rng.choice(VALUES + ["a", "b"])] + rng.choice([[], ["RANK", rng.choice(["1", "2", "-1"])],
                                                                    ["COUNT", rng.choice(["0", "2"])],
                                                                    ["RANK", "-1", "COUNT", "0", "MAXLEN", "3"]])])
    if kind < 0.84:
        return rng.choice([
            ["SADD", k, m] + rng.choice([[], [rng.choice("abcd")]]), ["SREM", k, m], ["SMEMBERS", k],
            ["SISMEMBER", k, m], ["SMISMEMBER", k, m, "zz"], ["SCARD", k], ["SINTER", k, o], ["SUNION", k, o],
            ["SDIFF", k, o], [rng.choice(["SINTERSTORE", "SUNIONSTORE", "SDIFFSTORE"]), rng.choice(KEYS), k, o],
            ["SINTERCARD", "2", k, o] + rng.choice([[], ["LIMIT", "1"]]), ["SMOVE", k, o, m]])
    if kind < 0.88:
        return algebra(rng, k, o)
    if kind < 0.93:
        return bits(rng, k, o)
    flags = rng.choice([[], ["NX"], ["XX"], ["GT"], ["LT"], ["CH"], ["XX", "CH"], ["GT", "CH"]])
    score = rng.choice(["1", "2.5", "-1", "0", "3", "+inf", "-inf"])
    lo = rng.choice(["-inf", "0", "(1", "2.5", "(-1", "+inf", "(-inf"])
    hi = rng.choice(["+inf", "3", "(2.5", "1", "-inf", "(+inf"])
    lex_lo = rng.choice(["-", "[a", "(b", "[c"])
    lex_hi = rng.choice(["+", "[b", "(c", "[d"])
    return rng.choice([
        ["ZADD", k] + flags + [score, m] + rng.choice([[], ["2", rng.choice("abcd")]]),
        ["ZADD", k, "INCR", rng.choice(["1", "-0.5"]), m], ["ZINCRBY", k, rng.choice(["1", "2.5"]), m],
        ["ZSCORE", k, m], ["ZMSCORE", k, m, "zz"], ["ZCARD", k], ["ZREM", k, m], ["ZRANK", k, m], ["ZREVRANK", k, m],
        ["ZRANGE", k, n, e] + rng.choice([[], ["WITHSCORES"]]),
        ["ZREVRANGE", k, n, e] + rng.choice([[], ["WITHSCORES"]]),
        ["ZRANGEBYSCORE", k, lo, hi] + rng.choice([[], ["WITHSCORES"], ["LIMIT", "1", "2"]]),
        ["ZREVRANGEBYSCORE", k, hi, lo] + rng.choice([[], ["WITHSCORES"]]), ["ZCOUNT", k, lo, hi],
        ["ZRANGE", k, lo, hi, "BYSCORE"] + rng.choice([[], ["LIMIT", "0", "1"], ["WITHSCORES"]]),
        ["ZRANGE", k, hi, lo, "BYSCORE", "REV"] + rng.choice([[], ["LIMIT", "1", "-1"]]),
        ["ZRANGEBYLEX", k, lex_lo, lex_hi], ["ZLEXCOUNT", k, lex_lo, lex_hi],
        [rng.choice(["ZPOPMIN", "ZPOPMAX"]), k] + rng.choice([[], [str(rng.randint(0, 3))]]),
        ["ZRANGESTORE", o, k, n, e], ["ZRANGESTORE", o, k, lo, hi, "BYSCORE"],
        ["ZREMRANGEBYSCORE", k, lo, hi], ["ZREMRANGEBYRANK", k, n, e], ["ZREMRANGEBYLEX", k, lex_lo, lex_hi],
        ["ZSCAN", k, "0"]])


def bits(rng, k, o):
    """Bitmaps and HyperLogLogs, of the same keys."""
    n = str(rng.randint(-3, 40))
    unit = rng.choice([[], ["BIT"], ["BYTE"]])
    field = rng.choice(["u8", "i8", "u3", "i16", "i64", "u63"])
    offset = rng.choice(["0", "5", "#1", "17"])
    return rng.choice([
        ["SETBIT", k, str(rng.randint(0, 40)), rng.choice("01")], ["GETBIT", k, str(rng.randint(0, 40))],
        ["BITCOUNT", k] + rng.choice([[], [n, str(rng.randint(-3, 40))] + unit]),
        ["BITPOS", k, rng.choice("01")] + rng.choice([[], [n], [n, str(rng.randint(-3, 40))] + unit]),
        ["BITOP", rng.choice(["AND", "OR", "XOR"]), o, k, rng.choice(KEYS)], ["BITOP", "NOT", o, k],
        ["BITFIELD", k] + rng.choice([[], ["OVERFLOW", rng.choice(["WRAP", "SAT", "FAIL"])]]) +
        rng.choice([["GET", field, offset], ["SET", field, offset, rng.choice(["-1", "200", "5"])],
                    ["INCRBY", field, offset, rng.choice(["1", "-100", "9223372036854775807"])]]),
        ["PFADD", k] + [rng.choice("abcdefgh") for _ in range(rng.randint(0, 3))], ["PFCOUNT", k],
        ["PFCOUNT", k, o], ["PFMERGE", o, k]])


def algebra(rng, k, o):
    """ZUNION's family and the M-pops, of the same keys."""
    keys = [rng.choice(KEYS) for _ in range(rng.randint(1, 3))]
    weights = rng.choice([[], ["WEIGHTS"] + [rng.choice(["1", "0", "-1", "2", "0.5", "inf"]) for _ in keys]])
    aggregate = rng.choice([[], ["AGGREGATE", rng.choice(["SUM", "MIN", "MAX"])]])
    count = rng.choice([[], ["COUNT", str(rng.randint(1, 3))]])
    return rng.choice([
        [rng.choice(["ZUNION", "ZINTER"]), str(len(keys))] + keys + weights + aggregate +
        rng.choice([[], ["WITHSCORES"]]),
        [rng.choice(["ZUNIONSTORE", "ZINTERSTORE"]), o, str(len(keys))] + keys + weights + aggregate,
        ["ZDIFF", str(len(keys))] + keys + rng.choice([[], ["WITHSCORES"]]), ["ZDIFFSTORE", o, str(len(keys))] + keys,
        ["ZINTERCARD", str(len(keys))] + keys + rng.choice([[], ["LIMIT", str(rng.randint(0, 2))]]),
        ["LMPOP", str(len(keys))] + keys + [rng.choice(["LEFT", "RIGHT"])] + count,
        ["ZMPOP", str(len(keys))] + keys + [rng.choice(["MIN", "MAX"])] + count,
        ["BLMPOP", "0.01", "1", k, rng.choice(["LEFT", "RIGHT"])] + count, ["BZMPOP", "0.01", "1", k, "MIN"] + count])


UNORDERED = {"SMEMBERS", "SINTER", "SUNION", "SDIFF", "KEYS", "HKEYS", "HVALS"}


def normal(command, reply):
    """A reply as both servers can agree on it: an error by its kind, a
    set's members sorted, a hash's pairs sorted, numbers of text as
    numbers, a TTL by its sign."""
    name = command[0].upper()
    if isinstance(reply, Error):
        return ("error", str(reply).split(" ")[0])
    if isinstance(reply, str):
        return reply
    if name == "TTL":
        return min(reply, 0) if reply < 0 else "ttl"
    if name in UNORDERED and isinstance(reply, list):
        return sorted(reply)
    if name == "HGETALL" and isinstance(reply, list):
        return sorted(zip(reply[::2], reply[1::2]))
    if name == "ZSCAN" and isinstance(reply, list):
        return [reply[0], [round(float(r), 9) if i % 2 else r for i, r in enumerate(reply[1])]]
    if name in ("INCRBYFLOAT", "HINCRBYFLOAT", "ZSCORE", "ZINCRBY") and isinstance(reply, bytes):
        return round(float(reply), 9)
    if name == "ZADD" and isinstance(reply, bytes):
        return round(float(reply), 9)
    if name in ("ZMSCORE",) and isinstance(reply, list):
        return [None if r is None else round(float(r), 9) for r in reply]
    if "WITHSCORES" in [str(a).upper() for a in command] or name in ("ZPOPMIN", "ZPOPMAX"):
        if isinstance(reply, list):
            return [round(float(r), 9) if i % 2 else r for i, r in enumerate(reply)]
    return reply


def start_redis():
    """redis-server on a free port, or None without one."""
    server = shutil.which("redis-server")
    if not server:
        return None, None
    theirs = free_port()
    proc = subprocess.Popen([server, "--port", str(theirs), "--save", "", "--appendonly", "no", "--bind",
                             "127.0.0.1"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            stdin=subprocess.DEVNULL)
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", theirs), timeout=0.2).close()
            break
        except OSError:
            time.sleep(0.05)
    return proc, theirs


def watch_against_redis():
    """WATCH's cases in redis-server itself: the replies the checks want."""
    proc, theirs = start_redis()
    if not proc:
        print("redis: no redis-server, WATCH's cases not run in it")
        return
    try:
        check(watch_cases(theirs), watch_wanted(), "WATCH's cases in redis-server")
    finally:
        proc.terminate()
        proc.wait()


def against_redis(port, rng, steps):
    """The same random commands to redis-server and to dsadb: the same
    replies."""
    proc, theirs = start_redis()
    if not proc:
        print("redis: no redis-server, the comparison skipped")
        return 0
    try:
        ref, mine = Conn(theirs), Conn(port)
        ref.call("FLUSHALL")
        mine.call("FLUSHALL")
        count = 0
        for step in range(steps):
            if rng.random() < 0.08:
                block = [random_command(rng) for _ in range(rng.randint(1, 4))]
                commands = [["MULTI"]] + block + [["EXEC"]]
            else:
                commands = [random_command(rng)]
            for command in commands:
                a, b = ref.call(*command), mine.call(*command)
                if command[0] == "EXEC" and isinstance(a, list) and isinstance(b, list) and len(a) == len(b):
                    for q, x, y in zip(block, a, b):
                        check(normal(q, y), normal(q, x), ("EXEC's reply", step, q))
                    continue
                check(normal(command, b), normal(command, a), (step, command))
                count += 1
        for k in KEYS:
            check(mine.call("TYPE", k), ref.call("TYPE", k), ("the same keys at the end", k))
        ref.close()
        mine.close()
        return count
    finally:
        proc.terminate()
        proc.wait()


def redis_py(port):
    try:
        import redis
    except ImportError:
        print("redis: no redis-py, its checks skipped")
        return
    r = redis.Redis(port=port, decode_responses=True)
    r.flushdb()
    check(r.set("x", "1"), True, "redis-py SET")
    check(r.incr("x"), 2, "redis-py INCR")
    with r.pipeline() as pipe:
        pipe.watch("x")
        value = int(pipe.get("x"))
        pipe.multi()
        pipe.set("x", value * 10)
        check(pipe.execute(), [True], "redis-py's optimistic transaction")
    check(r.get("x"), "20", "its write")
    r.hset("user:1", mapping={"name": "ada", "age": "36"})
    check(r.hgetall("user:1"), {"name": "ada", "age": "36"}, "redis-py hgetall")
    r.rpush("q", 1, 2, 3)
    check((r.lpop("q"), r.lrange("q", 0, -1)), ("1", ["2", "3"]), "redis-py lists")
    r.zadd("board", {"a": 10, "b": 20, "c": 15})
    check(r.zrange("board", 0, -1, withscores=True), [("a", 10.0), ("c", 15.0), ("b", 20.0)], "redis-py zrange")
    check(sorted(r.scan_iter(match="*")), ["board", "q", "user:1", "x"], "redis-py scan_iter")
    r3 = redis.Redis(port=port, protocol=3, decode_responses=True)
    check(r3.hgetall("user:1"), {"name": "ada", "age": "36"}, "redis-py over RESP3")
    check(r3.zscore("board", "c"), 15.0, "a RESP3 double")
    r.close()
    r3.close()


def redis_cli(port):
    cli = shutil.which("redis-cli")
    if not cli:
        print("redis: no redis-cli, its checks skipped")
        return
    script = "FLUSHDB\nSET cli hello\nAPPEND cli \" world\"\nGET cli\nRPUSH l a b\nLRANGE l 0 -1\nDBSIZE\n"
    done = subprocess.run([cli, "-p", str(port)], input=script, capture_output=True, text=True, timeout=30)
    check(done.stdout.split("\n")[:8], ["OK", "OK", "11", "hello world", "2", "a", "b", "2"], "redis-cli")


def main():
    program = os.path.abspath(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    steps = int(sys.argv[3]) if len(sys.argv) > 3 else 1500
    rng = random.Random(seed)
    root = tempfile.mkdtemp(prefix="dsadb-redis-")
    try:
        server = Server(program, os.path.join(root, "live"))
        try:
            c = Conn(server.redis)
            strings(c)
            keys(c)
            hashes(c)
            lists(c)
            sets(c)
            zsets(c)
            zset_algebra(c)
            bitmaps(c)
            hyperloglogs(c)
            wrongtype(c)
            transactions(c, server.redis)
            for (name, *_), got, want in zip(WATCH_CASES + [("two keys",), ("its own write",), ("no WATCH",),
                                                            ("other keys written",)],
                                             watch_cases(server.redis), watch_wanted()):
                check(got, want, ("WATCH", name))
            watch_sql(program, server)
            memory = Server(program, None)
            try:
                watch_sql(program, memory)
            finally:
                memory.stop()
            more(c)
            pubsub(server.redis)
            blocking(server.redis)
            scan_while_deleting(c)
            protocol(c, server.redis)
            c = sql_and_restart(server, c)
            c.close()
            compared = against_redis(server.redis, rng, steps)
            watch_against_redis()
            redis_py(server.redis)
            redis_cli(server.redis)
        finally:
            server.stop()
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("Redis's protocol: %d checks (%d commands beside redis-server)" % (CHECKS[0], compared))


if __name__ == "__main__":
    main()
