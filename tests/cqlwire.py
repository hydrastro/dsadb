#!/usr/bin/env python3
"""dsadb --serve --cql-port: Cassandra's native protocol (version 4).

A client of the protocol's own, frame by frame: OPTIONS, STARTUP, the
version a driver tries first, every CQL type sent and read back in its
binary form (random values, seeded), marker names and dict binding,
paging (from the result a connection keeps, and from another
connection's paging state), named values, BATCH all or nothing,
UNPREPARED, the error codes, Schema_change and Set_keyspace, functions
and aggregates (their schema changes and FunctionFailure),
system.local, system.peers and system_schema against the tables made,
a statement waiting for another connection's row lock, passwords
(PasswordAuthenticator), and TLS when openssl is there. Compression:
lz4 and snappy frames both ways, read and written by codecs of this
file's own (and by the lz4 and snappy modules when they are there),
a frame that does not decompress, a password with compression. Then
random statements, the same through the wire and through the embedded
module (SET language = cql), compared. With cassandra-driver installed,
the DataStax driver too, with its default settings and with each
compression it has: a materialized view and indexes of elements in its
metadata and its queries; with cqlsh, its DESCRIBE of them.

Usage: cqlwire.py DSADB_CLI PYTHON_MODULE [SEED] [STEPS]
"""
import datetime
import decimal
import importlib.util
import ipaddress
import json
import os
import random
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import uuid

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, program, directory, extra=()):
        self.port = free_port()
        self.cql = free_port()
        args = [program, directory, "--serve", "--port", str(self.port), "--cql-port", str(self.cql),
                "--no-socket"] + list(extra)
        # Its log to a file: read at the end, for what a sanitizer found.
        self.log = tempfile.TemporaryFile(mode="w+")
        self.process = subprocess.Popen(args, stderr=self.log, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.cql), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server did not start")

    def stop(self):
        self.process.terminate()
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.log.seek(0)
        log = self.log.read()
        self.log.close()
        assert "ERROR: AddressSanitizer" not in log and "runtime error" not in log, log[-4000:]


# ---- frames ---------------------------------------------------------------

OPTIONS, STARTUP, READY, AUTHENTICATE, SUPPORTED, QUERY, RESULT, PREPARE, EXECUTE, REGISTER, BATCH = (
    0x05, 0x01, 0x02, 0x03, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0D)
ERROR, AUTH_RESPONSE, AUTH_SUCCESS = 0x00, 0x0F, 0x10


def short(n):
    return struct.pack(">H", n)


def string(s):
    b = s.encode()
    return short(len(b)) + b


def long_string(s):
    b = s.encode()
    return struct.pack(">i", len(b)) + b


def bytes_value(b):
    if b is None:
        return struct.pack(">i", -1)
    return struct.pack(">i", len(b)) + b


def string_map(d):
    out = short(len(d))
    for k, v in d.items():
        out += string(k) + string(v)
    return out


# ---- compression: literal-only packers and full decoders of our own -------

def lz4_pack(body):
    """An LZ4 block of literals alone, with its size first (big-endian)."""
    out = bytearray(struct.pack(">I", len(body)))
    if len(body) >= 15:
        out.append(0xF0)
        rest = len(body) - 15
        while rest >= 255:
            out.append(255)
            rest -= 255
        out.append(rest)
    else:
        out.append(len(body) << 4)
    return bytes(out + body)


def lz4_unpack(data):
    size = struct.unpack(">I", data[:4])[0]
    src, out, i = data[4:], bytearray(), 0

    def more(n, i):
        while True:
            b = src[i]
            i += 1
            n += b
            if b != 255:
                return n, i
    while i < len(src):
        token = src[i]
        i += 1
        n = token >> 4
        if n == 15:
            n, i = more(n, i)
        out += src[i:i + n]
        i += n
        if i >= len(src):
            break
        offset = src[i] | (src[i + 1] << 8)
        i += 2
        assert 0 < offset <= len(out), "an LZ4 offset"
        n = token & 15
        if n == 15:
            n, i = more(n, i)
        for _ in range(n + 4):
            out.append(out[-offset])
    assert len(out) == size, ("an LZ4 block's size", len(out), size)
    return bytes(out)


def snappy_pack(body):
    out, v = bytearray(), len(body)
    while v >= 128:
        out.append((v & 127) | 128)
        v >>= 7
    out.append(v)
    for i in range(0, len(body), 65536):
        chunk = body[i:i + 65536]
        m = len(chunk) - 1
        out += bytes([m << 2]) if m < 60 else bytes([60 << 2, m]) if m < 256 else bytes([61 << 2, m & 255, m >> 8])
        out += chunk
    return bytes(out)


def snappy_unpack(data):
    size, shift, i = 0, 0, 0
    while True:
        b = data[i]
        i += 1
        size |= (b & 127) << shift
        shift += 7
        if not b & 128:
            break
    out = bytearray()
    while i < len(data):
        tag = data[i]
        i += 1
        if tag & 3 == 0:
            n = tag >> 2
            if n >= 60:
                n, i = int.from_bytes(data[i:i + n - 59], "little"), i + n - 59
            out += data[i:i + n + 1]
            i += n + 1
            continue
        if tag & 3 == 1:
            n, offset, i = 4 + ((tag >> 2) & 7), ((tag >> 5) << 8) | data[i], i + 1
        elif tag & 3 == 2:
            n, offset, i = (tag >> 2) + 1, int.from_bytes(data[i:i + 2], "little"), i + 2
        else:
            n, offset, i = (tag >> 2) + 1, int.from_bytes(data[i:i + 4], "little"), i + 4
        assert 0 < offset <= len(out), "a Snappy offset"
        for _ in range(n):
            out.append(out[-offset])
    assert len(out) == size, ("a Snappy block's size", len(out), size)
    return bytes(out)


def library_codecs():
    """The lz4 and snappy modules' own, when installed: blocks with matches."""
    found = {}
    try:
        import lz4.block as block
        found["lz4"] = (lambda b: struct.pack(">I", len(b)) + block.compress(b, store_size=False),
                        lambda d: block.decompress(d[4:], uncompressed_size=struct.unpack(">I", d[:4])[0]))
    except ImportError:
        pass
    try:
        import snappy
        found["snappy"] = (snappy.compress, snappy.decompress)
    except ImportError:
        pass
    return found


CODECS = {"lz4": (lz4_pack, lz4_unpack), "snappy": (snappy_pack, snappy_unpack)}


class Reader:
    def __init__(self, data):
        self.data = data
        self.at = 0

    def take(self, n):
        out = self.data[self.at:self.at + n]
        assert len(out) == n, ("short frame", n, len(out))
        self.at += n
        return out

    def byte(self):
        return self.take(1)[0]

    def short(self):
        return struct.unpack(">H", self.take(2))[0]

    def int(self):
        return struct.unpack(">i", self.take(4))[0]

    def string(self):
        return self.take(self.short()).decode()

    def long_string(self):
        return self.take(self.int()).decode()

    def bytes(self):
        n = self.int()
        return None if n < 0 else self.take(n)

    def short_bytes(self):
        return self.take(self.short())

    def string_list(self):
        return [self.string() for _ in range(self.short())]

    def string_multimap(self):
        return {self.string(): self.string_list() for _ in range(self.short())}

    def option(self):
        kind = self.short()
        if kind in (0x20, 0x22):
            return (kind, self.option())
        if kind == 0x21:
            return (kind, self.option(), self.option())
        if kind == 0x30:
            keyspace, name = self.string(), self.string()
            fields = tuple((self.string(), self.option()) for _ in range(self.short()))
            return (kind, keyspace, name, fields)
        if kind == 0x31:
            return (kind, tuple(self.option() for _ in range(self.short())))
        if kind == 0x00:
            return (kind, self.string())
        return (kind,)


class Error(Exception):
    def __init__(self, code, message, rest):
        super().__init__("%#06x %s" % (code, message))
        self.code = code
        self.message = message
        self.rest = rest


class Conn:
    def __init__(self, port, tls=None, startup=True, auth=None, compression=None, packer=None):
        raw = socket.create_connection(("127.0.0.1", port), timeout=20)
        self.sock = tls.wrap_socket(raw, server_hostname="localhost") if tls else raw
        self.stream = 0
        # Compression: frames out packed past STARTUP, frames in read by their flag.
        self.codec = compression
        self.packer = packer or (CODECS[compression][0] if compression else None)
        self.packing = False
        self.packed_in = self.plain_in = 0
        if startup:
            options = {"CQL_VERSION": "3.4.5", "DRIVER_NAME": "cqlwire.py"}
            if compression:
                options["COMPRESSION"] = compression
            op, body = self.request(STARTUP, string_map(options))
            self.packing = compression is not None
            if op == AUTHENTICATE:
                assert auth, "a password is asked for"
                user, password = auth
                op, body = self.request(AUTH_RESPONSE, bytes_value(b"\0" + user.encode() + b"\0" + password.encode()))
                check(op, AUTH_SUCCESS, "authenticated")
            else:
                check(op, READY, "STARTUP answers READY")

    def close(self):
        self.sock.close()

    def read(self, n):
        out = b""
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise ConnectionError("closed")
            out += chunk
        return out

    def send(self, opcode, body, version=4, flags=0, stream=None):
        if stream is None:
            self.stream = (self.stream + 1) % 32768
            stream = self.stream
        if self.packing and body:
            body = self.packer(body)
            flags |= 0x01
        self.sock.sendall(struct.pack(">BBhBi", version, flags, stream, opcode, len(body)) + body)
        return stream

    def receive(self):
        version, flags, stream, opcode, length = struct.unpack(">BBhBi", self.read(9))
        data = self.read(length)
        if flags & 0x01:
            assert self.codec, "a compressed frame on a connection without compression"
            self.packed_in += 1
            self.last_packed = len(data)
            data = CODECS[self.codec][1](data)
        else:
            self.plain_in += 1
        return version, flags & ~0x01, stream, opcode, data

    def request(self, opcode, body, raise_error=False):
        stream = self.send(opcode, body)
        version, flags, got, op, data = self.receive()
        check(version, 0x84, "a response in version 4")
        check(got, stream, "the response's stream")
        if op == ERROR and raise_error:
            r = Reader(data)
            raise Error(r.int(), r.string(), r)
        return op, data

    def query(self, cql, values=None, names=None, page_size=None, state=None, skip_metadata=False, types=None):
        flags = 0
        body = long_string(cql) + short(1)
        tail = b""
        if values is not None:
            flags |= 0x01
            tail += short(len(values))
            for i, v in enumerate(values):
                if names:
                    flags |= 0x40
                    tail += string(names[i])
                tail += bytes_value(v if types is None else encode(types[i], v))
        if skip_metadata:
            flags |= 0x02
        if page_size:
            flags |= 0x04
            tail += struct.pack(">i", page_size)
        if state is not None:
            flags |= 0x08
            tail += bytes_value(state)
        op, data = self.request(QUERY, body + bytes([flags]) + tail, raise_error=True)
        check(op, RESULT, "QUERY answers RESULT")
        return result(data)

    def prepare(self, cql):
        op, data = self.request(PREPARE, long_string(cql), raise_error=True)
        check(op, RESULT, "PREPARE answers RESULT")
        r = Reader(data)
        check(r.int(), 0x0004, "a Prepared result")
        pid = r.short_bytes()
        markers = metadata(r, prepared=True)
        columns = metadata(r)
        return pid, markers, columns

    def execute(self, pid, values, markers, page_size=None, state=None, skip_metadata=False):
        flags = 0x01
        tail = short(len(values))
        for v, (name, ks, table, option) in zip(values, markers["columns"]):
            tail += bytes_value(encode(option, v))
        if skip_metadata:
            flags |= 0x02
        if page_size:
            flags |= 0x04
            tail += struct.pack(">i", page_size)
        if state is not None:
            flags |= 0x08
            tail += bytes_value(state)
        op, data = self.request(EXECUTE, short(len(pid)) + pid + short(1) + bytes([flags]) + tail, raise_error=True)
        check(op, RESULT, "EXECUTE answers RESULT")
        return result(data)


def metadata(r, prepared=False):
    flags = r.int()
    count = r.int()
    out = {"flags": flags, "count": count, "columns": [], "state": None}
    if prepared:
        out["pk"] = [r.short() for _ in range(r.int())]
    if flags & 0x0002:
        out["state"] = r.bytes()
    if flags & 0x0004:
        return out
    ks = table = None
    if flags & 0x0001:
        ks, table = r.string(), r.string()
    for _ in range(count):
        if flags & 0x0001:
            cks, ctable = ks, table
        else:
            cks, ctable = r.string(), r.string()
        name = r.string()
        out["columns"].append((name, cks, ctable, r.option()))
    return out


def result(data, columns=None):
    r = Reader(data)
    kind = r.int()
    if kind == 0x0001:
        return ("void",)
    if kind == 0x0003:
        return ("keyspace", r.string())
    if kind == 0x0005:
        change, target = r.string(), r.string()
        rest = [r.string()]
        if target != "KEYSPACE":
            rest.append(r.string())
        if target in ("FUNCTION", "AGGREGATE"):
            rest.append(r.string_list())
        return ("schema", change, target) + tuple(rest)
    check(kind, 0x0002, "a Rows result")
    meta = metadata(r)
    rows = []
    for _ in range(r.int()):
        rows.append(tuple(r.bytes() for _ in range(meta["count"])))
    return ("rows", meta, rows)


def decoded(res, options=None):
    """A Rows result's rows as Python values."""
    _, meta, rows = res
    options = options or [c[3] for c in meta["columns"]]
    return [tuple(decode(o, v) for o, v in zip(options, row)) for row in rows]


# ---- values ---------------------------------------------------------------

TYPE_IDS = {"ascii": 0x01, "bigint": 0x02, "blob": 0x03, "boolean": 0x04, "counter": 0x05, "decimal": 0x06,
            "double": 0x07, "float": 0x08, "int": 0x09, "timestamp": 0x0B, "uuid": 0x0C, "text": 0x0D,
            "varint": 0x0E, "timeuuid": 0x0F, "inet": 0x10, "date": 0x11, "time": 0x12, "smallint": 0x13,
            "tinyint": 0x14, "duration": 0x15}
VECTOR = "org.apache.cassandra.db.marshal.VectorType"
MARSHAL = "org.apache.cassandra.db.marshal."
CLASSES = {"ascii": "AsciiType", "bigint": "LongType", "blob": "BytesType", "boolean": "BooleanType",
           "date": "SimpleDateType", "decimal": "DecimalType", "double": "DoubleType", "duration": "DurationType",
           "float": "FloatType", "inet": "InetAddressType", "int": "Int32Type", "smallint": "ShortType",
           "text": "UTF8Type", "time": "TimeType", "timestamp": "TimestampType", "timeuuid": "TimeUUIDType",
           "tinyint": "ByteType", "uuid": "UUIDType", "varint": "IntegerType"}
# A vector's elements of these types have no length before them, as in
# Cassandra 5 and its drivers.
WIDTHS = {"boolean": 1, "int": 4, "float": 4, "bigint": 8, "double": 8, "timestamp": 8, "uuid": 16, "timeuuid": 16}


def vector_option(cql_type):
    """vector<float, 3>: Cassandra 5's custom VectorType."""
    element, size = cql_type[7:-1].replace(" ", "").split(",")
    return (0x00, "%s(%s%s, %s)" % (VECTOR, MARSHAL, CLASSES[element], size))


def vector_parts(option):
    """The element type and dimension of a VectorType's option."""
    inner = option[1][len(VECTOR) + 1:-1]
    name, size = inner.rsplit(",", 1)
    element = next(t for t, c in CLASSES.items() if MARSHAL + c == name.strip())
    return element, int(size)


def vint(n):
    """A signed value as Cassandra's VIntCoding writes it: zigzag, then
    the count of the bytes after the first in its leading ones."""
    return uvint((n << 1) ^ (n >> 63))


def uvint(z):
    size = (639 - (64 - (z | 1).bit_length()) * 9) >> 6
    if size == 1:
        return bytes([z])
    out = bytearray(z.to_bytes(size, "big")) if size < 9 else bytearray(b"\0" + z.to_bytes(8, "big"))
    out[0] |= ~(0xFF >> (size - 1)) & 0xFF
    return bytes(out)


def read_uvint(b, at):
    first = b[at]
    extra = 0
    while extra < 8 and first & (0x80 >> extra):
        extra += 1
    z = first & (0xFF >> extra) if extra < 8 else 0
    for i in range(extra):
        z = (z << 8) | b[at + 1 + i]
    return z, at + 1 + extra


def read_vint(b, at):
    z, at = read_uvint(b, at)
    return (z >> 1) ^ -(z & 1), at


def option_of(cql_type):
    t = cql_type.replace(" ", "")
    if t.startswith("frozen<"):
        return option_of(t[7:-1])
    if t.startswith("vector<"):
        return vector_option(t)
    for kind, word in ((0x20, "list<"), (0x22, "set<")):
        if t.startswith(word):
            return (kind, option_of(t[len(word):-1]))
    if t.startswith("map<"):
        inner, depth = t[4:-1], 0
        for i, ch in enumerate(inner):
            depth += ch == "<"
            depth -= ch == ">"
            if ch == "," and not depth:
                return (0x21, option_of(inner[:i]), option_of(inner[i + 1:]))
    return (TYPE_IDS[t],)


def varint_bytes(n):
    length = max(1, (n.bit_length() + 8) // 8)
    return n.to_bytes(length, "big", signed=True)


def encode(option, v):
    if v is None:
        return None
    kind = option[0]
    if kind == 0x15:
        return b"".join(vint(x) for x in v)
    if kind == 0x00 and option[1].startswith(VECTOR):
        element, size = vector_parts(option)
        check(len(v), size, "a vector of its dimension")
        parts = [encode(option_of(element), x) for x in v]
        return b"".join(p if element in WIDTHS else uvint(len(p)) + p for p in parts)
    if kind == 0x31:
        return b"".join(bytes_value(encode(o, x)) for o, x in zip(option[1], v))
    if kind == 0x30:
        # As many fields as the value has: the rest null.
        return b"".join(bytes_value(encode(o, x)) for (_, o), x in zip(option[3], v))
    if kind in (0x20, 0x22):
        items = list(v)
        return struct.pack(">i", len(items)) + b"".join(bytes_value(encode(option[1], x)) for x in items)
    if kind == 0x21:
        out = struct.pack(">i", len(v))
        for k, x in v.items():
            out += bytes_value(encode(option[1], k)) + bytes_value(encode(option[2], x))
        return out
    if kind in (0x01, 0x0D):
        return v.encode()
    if kind in (0x02, 0x05):
        return struct.pack(">q", v)
    if kind == 0x03:
        return v
    if kind == 0x04:
        return b"\x01" if v else b"\x00"
    if kind == 0x06:
        sign, digits, exponent = v.as_tuple()
        unscaled = int("".join(map(str, digits)) or "0") * (-1 if sign else 1)
        return struct.pack(">i", -exponent) + varint_bytes(unscaled)
    if kind == 0x07:
        return struct.pack(">d", v)
    if kind == 0x08:
        return struct.pack(">f", v)
    if kind == 0x09:
        return struct.pack(">i", v)
    if kind == 0x0B:
        return struct.pack(">q", v)
    if kind in (0x0C, 0x0F):
        return v.bytes
    if kind == 0x0E:
        return varint_bytes(v)
    if kind == 0x10:
        return ipaddress.ip_address(v).packed
    if kind == 0x11:
        return struct.pack(">I", v + 2 ** 31)
    if kind == 0x12:
        return struct.pack(">q", v)
    if kind == 0x13:
        return struct.pack(">h", v)
    if kind == 0x14:
        return struct.pack(">b", v)
    raise ValueError(option)


def decode(option, b):
    if b is None:
        return None
    kind = option[0]
    if kind == 0x15:
        at, out = 0, []
        for _ in range(3):
            value, at = read_vint(b, at)
            out.append(value)
        check(at, len(b), "a duration's bytes, all read")
        return tuple(out)
    if kind == 0x00 and option[1].startswith(VECTOR):
        element, size = vector_parts(option)
        out, at = [], 0
        for _ in range(size):
            width = WIDTHS.get(element)
            if width is None:
                width, at = read_uvint(b, at)
            out.append(decode(option_of(element), b[at:at + width]))
            at += width
        check(at, len(b), "a vector's bytes, all read")
        return out
    if kind in (0x30, 0x31):
        # A tuple's elements, or a user type's fields: those there are.
        r = Reader(b)
        parts = option[1] if kind == 0x31 else [o for _, o in option[3]]
        out = []
        for o in parts:
            if r.at == len(b):
                break
            out.append(decode(o, r.bytes()))
        check(r.at, len(b), "a tuple's or user type's bytes, all read")
        return tuple(out)
    if kind in (0x20, 0x22):
        r = Reader(b)
        items = [decode(option[1], r.bytes()) for _ in range(r.int())]
        check(r.at, len(b), "a collection's bytes, all read")
        return items if kind == 0x20 else frozenset(items)
    if kind == 0x21:
        r = Reader(b)
        out = {}
        for _ in range(r.int()):
            k = decode(option[1], r.bytes())
            out[k] = decode(option[2], r.bytes())
        check(r.at, len(b), "a map's bytes, all read")
        return out
    if kind in (0x01, 0x0D):
        return b.decode()
    if kind in (0x02, 0x05, 0x0B, 0x12):
        check(len(b), 8, "an eight-byte value")
        return struct.unpack(">q", b)[0]
    if kind == 0x03:
        return b
    if kind == 0x04:
        return b != b"\x00"
    if kind == 0x06:
        scale = struct.unpack(">i", b[:4])[0]
        return decimal.Decimal(int.from_bytes(b[4:], "big", signed=True)).scaleb(-scale, decimal.Context(prec=100))
    if kind == 0x07:
        return struct.unpack(">d", b)[0]
    if kind == 0x08:
        return struct.unpack(">f", b)[0]
    if kind == 0x09:
        return struct.unpack(">i", b)[0]
    if kind in (0x0C, 0x0F):
        return uuid.UUID(bytes=b)
    if kind == 0x0E:
        check(b, varint_bytes(int.from_bytes(b, "big", signed=True)), "a varint in its shortest form")
        return int.from_bytes(b, "big", signed=True)
    if kind == 0x10:
        return str(ipaddress.ip_address(b))
    if kind == 0x11:
        return struct.unpack(">I", b)[0] - 2 ** 31
    if kind == 0x13:
        return struct.unpack(">h", b)[0]
    if kind == 0x14:
        return struct.unpack(">b", b)[0]
    raise ValueError(option)


def random_text(rng, n=None):
    alphabet = "ab'\"\\ \n\té€😀z,;:{}[]0"
    return "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 12) if n is None else n))


def random_value(rng, t):
    if t == "int":
        return rng.randint(-2 ** 31, 2 ** 31 - 1)
    if t == "bigint":
        return rng.randint(-2 ** 63, 2 ** 63 - 1)
    if t == "smallint":
        return rng.randint(-2 ** 15, 2 ** 15 - 1)
    if t == "tinyint":
        return rng.randint(-128, 127)
    if t == "varint":
        return rng.randint(-10 ** 37, 10 ** 37)
    if t == "decimal":
        with decimal.localcontext() as context:
            context.prec = 60
            whole = rng.randint(-10 ** 19, 10 ** 19)
            scale = rng.randint(0, 18)
            return decimal.Decimal(rng.randint(-10 ** 18, 10 ** 18)).scaleb(-scale) + whole
    if t == "float":
        return struct.unpack(">f", struct.pack(">f", rng.uniform(-1e30, 1e30)))[0]
    if t == "double":
        return rng.choice([rng.uniform(-1e300, 1e300), rng.random(), -0.0, 1e-300, 2.0 ** 52 + 1])
    if t == "boolean":
        return rng.random() < 0.5
    if t == "text":
        return random_text(rng)
    if t == "ascii":
        return "".join(chr(rng.randint(32, 126)) for _ in range(rng.randint(0, 10)))
    if t == "blob":
        return bytes(rng.randint(0, 255) for _ in range(rng.randint(0, 12)))
    if t == "uuid":
        return uuid.UUID(int=rng.getrandbits(128), version=4)
    if t == "timeuuid":
        return uuid.UUID(fields=(rng.getrandbits(32), rng.getrandbits(16), (rng.getrandbits(12) | 0x1000),
                                 0x80 | rng.getrandbits(6), rng.getrandbits(8), rng.getrandbits(48)))
    if t == "timestamp":
        return rng.randint(-2208988800000, 4102444800000)
    if t == "date":
        return rng.randint(-25567, 47482)
    if t == "time":
        return rng.randrange(0, 86400 * 10 ** 6) * 1000
    if t == "inet":
        if rng.random() < 0.5:
            return str(ipaddress.IPv4Address(rng.getrandbits(32)))
        return str(ipaddress.IPv6Address(rng.getrandbits(128)))
    if t == "list<int>":
        return [random_value(rng, "int") for _ in range(rng.randint(1, 4))]
    if t == "list<timestamp>":
        return [random_value(rng, "timestamp") for _ in range(rng.randint(1, 3))]
    if t == "set<text>":
        return frozenset(random_text(rng) for _ in range(rng.randint(1, 4)))
    if t == "set<uuid>":
        return frozenset(random_value(rng, "uuid") for _ in range(rng.randint(1, 3)))
    if t == "map<text, int>":
        return {random_text(rng): random_value(rng, "int") for _ in range(rng.randint(1, 4))}
    if t == "map<int, text>":
        return {random_value(rng, "int"): random_text(rng) for _ in range(rng.randint(1, 4))}
    if t == "map<text, double>":
        return {random_text(rng): rng.uniform(-1e6, 1e6) for _ in range(rng.randint(1, 3))}
    raise ValueError(t)


TYPES = ["int", "bigint", "smallint", "tinyint", "varint", "decimal", "float", "double", "boolean", "text", "ascii",
         "blob", "uuid", "timeuuid", "timestamp", "date", "time", "inet", "list<int>", "list<timestamp>",
         "set<text>", "set<uuid>", "map<text, int>", "map<int, text>", "map<text, double>"]


def same(t, got, want):
    if want is None or t not in ("decimal", "set<text>", "set<uuid>"):
        return got == want
    if t == "decimal":
        return got is not None and got == want
    return frozenset(got) == frozenset(want)


# ---- the protocol ---------------------------------------------------------

def handshake(port):
    c = Conn(port, startup=False)
    op, data = c.request(OPTIONS, b"")
    check(op, SUPPORTED, "OPTIONS answers SUPPORTED")
    supported = Reader(data).string_multimap()
    check(supported["PROTOCOL_VERSIONS"], ["4/v4"], "version 4 only")
    check(supported["COMPRESSION"], ["lz4", "snappy"], "lz4 and snappy")
    check(supported["CQL_VERSION"], ["3.4.5"], "CQL 3.4.5")
    op, data = c.request(QUERY, long_string("SELECT * FROM system.local") + short(1) + b"\0")
    check(op, ERROR, "a query before STARTUP fails")
    check(Reader(data).int(), 0x000A, "as a protocol error")
    op, data = c.request(STARTUP, string_map({"CQL_VERSION": "3.4.5", "COMPRESSION": "zstd"}))
    r = Reader(data)
    check((op, r.int(), r.string()), (ERROR, 0x000A, "COMPRESSION takes lz4 or snappy"), "zstd refused")
    op, data = c.request(STARTUP, string_map({"CQL_VERSION": "3.4.5"}))
    check(op, READY, "STARTUP answers READY")
    op, data = c.request(REGISTER, short(1) + string("SCHEMA_CHANGE"))
    check(op, READY, "REGISTER answers READY")
    c.send(QUERY, long_string("SELECT * FROM system.local") + short(1) + b"\0", flags=0x01)
    _, _, _, op, data = c.receive()
    check((op, Reader(data).int()), (ERROR, 0x000A), "a compressed frame refused")
    c.close()
    # A driver tries 5 first, and reads the versions it may use.
    for version in (5, 3):
        c = Conn(port, startup=False)
        c.send(STARTUP, string_map({"CQL_VERSION": "3.4.5"}), version=version)
        got_version, _, _, op, data = c.receive()
        r = Reader(data)
        check((got_version, op, r.int()), (0x80 | version, ERROR, 0x000A), "version %d refused" % version)
        check("4/v4" in r.string(), True, "naming version 4")
        c.close()


def compression(port, rng):
    """Each codec both ways: STARTUP and READY in the clear, then every
    frame packed; a large value whose answer comes back smaller than
    itself; frames packed by the codec modules (with matches) when they
    are installed, their answers read by those modules too; a frame
    that does not decompress, answered, and the connection still good."""
    libraries = library_codecs()
    for codec in ("lz4", "snappy"):
        for packer in [CODECS[codec][0]] + ([libraries[codec][0]] if codec in libraries else []):
            c = Conn(port, compression=codec, packer=packer)
            check((c.plain_in, c.packed_in), (1, 0), "READY in the clear (%s)" % codec)
            c.query("CREATE KEYSPACE IF NOT EXISTS packed WITH replication = "
                    "{'class': 'SimpleStrategy', 'replication_factor': 1}")
            c.query("USE packed")
            c.query("CREATE TABLE IF NOT EXISTS docs (k int PRIMARY KEY, body text)")
            check(c.packed_in, 3, "answers packed (%s)" % codec)
            words = ["alpha", "beta", "gamma", "delta", "epsilon"]
            big = " ".join(rng.choice(words) for _ in range(60000))
            k = rng.randrange(1 << 30)
            c.query("INSERT INTO docs (k, body) VALUES (?, ?)", values=[struct.pack(">i", k), big.encode()])
            got = c.query("SELECT body FROM docs WHERE k = ?", values=[struct.pack(">i", k)])
            check(got[2][0][0].decode(), big, "a large value both ways (%s)" % codec)
            check(c.last_packed < len(big) // 2, True, ("the answer packed small", codec, c.last_packed))
            pid, markers, columns = c.prepare("SELECT k, body FROM docs WHERE k = ?")
            rows = c.execute(pid, [k], markers)
            check(rows[2][0][1].decode(), big, "a prepared statement packed (%s)" % codec)
            if codec in libraries:
                op, data = c.request(QUERY, long_string("SELECT body FROM docs WHERE k = %d" % k) + short(1) + b"\0")
                check(op, RESULT, "an answer the module reads")
                c.send(QUERY, long_string("SELECT body FROM docs WHERE k = %d" % k) + short(1) + b"\0")
                version, flags, stream, opcode, length = struct.unpack(">BBhBi", c.read(9))
                packed = c.read(length)
                check(flags & 0x01, 0x01, "packed (%s)" % codec)
                check(libraries[codec][1](packed), data, "the module reads the server's %s" % codec)
            c.packing = False
            c.send(QUERY, b"\0\0\0\x09not a block at all", flags=0x01)
            _, _, _, op, data = c.receive()
            r = Reader(data)
            check((op, r.int(), r.string()), (ERROR, 0x000A, "a compressed frame that does not decompress"),
                  "a damaged frame (%s)" % codec)
            c.packing = True
            check(decoded(c.query("SELECT key FROM system.local")), [("local",)], "still good (%s)" % codec)
            c.close()
    c = Conn(port)
    c.query("DROP KEYSPACE packed")
    c.close()


def schema_changes(port):
    c = Conn(port)
    check(c.query("CREATE KEYSPACE wire WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}"),
          ("schema", "CREATED", "KEYSPACE", "wire"), "CREATE KEYSPACE")
    check(c.query("CREATE KEYSPACE IF NOT EXISTS wire WITH replication = {'class': 'SimpleStrategy', "
                  "'replication_factor': 1}"), ("schema", "CREATED", "KEYSPACE", "wire"), "IF NOT EXISTS")
    try:
        c.query("CREATE KEYSPACE wire WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
        raise AssertionError("a second keyspace of the name")
    except Error as e:
        check(e.code, 0x2400, "AlreadyExists")
    check(c.query("USE wire"), ("keyspace", "wire"), "Set_keyspace")
    check(c.query('USE "wire"'), ("keyspace", "wire"), "Set_keyspace of a quoted name")
    check(c.query("CREATE TABLE t (k int, c int, v text, PRIMARY KEY (k, c)) WITH CLUSTERING ORDER BY (c DESC)"),
          ("schema", "CREATED", "TABLE", "wire", "t"), "CREATE TABLE")
    check(c.query("CREATE INDEX t_v ON t (v)"), ("schema", "UPDATED", "TABLE", "wire", "t"), "CREATE INDEX")
    check(c.query("CREATE INDEX t_w ON t (c)"), ("schema", "UPDATED", "TABLE", "wire", "t"), "another")
    check(c.query("DROP INDEX t_w"), ("schema", "UPDATED", "TABLE", "wire", "t"), "DROP INDEX: its table")
    check(c.query("CREATE TABLE gone (k int PRIMARY KEY)"), ("schema", "CREATED", "TABLE", "wire", "gone"), "made")
    check(c.query("DROP TABLE gone"), ("schema", "DROPPED", "TABLE", "wire", "gone"), "DROP TABLE")
    try:
        c.query("USE nowhere")
        raise AssertionError("USE of no keyspace")
    except Error as e:
        check(e.code, 0x2200, "USE of no keyspace")
    c.query("USE wire")
    check(c.query("ALTER TABLE t ADD w int"), ("schema", "UPDATED", "TABLE", "wire", "t"), "ALTER TABLE")
    try:
        c.query("CREATE TABLE t (k int PRIMARY KEY)")
        raise AssertionError("a second table of the name")
    except Error as e:
        check(e.code, 0x2400, "AlreadyExists for a table")
    for bad, code in (("SELEC * FROM t", 0x2000), ("SELECT * FROM nowhere", 0x2200),
                      ("SELECT * FROM t WHERE v = 'x' AND w = 1", 0x2200), ("INSERT INTO t (k) VALUES (1)", 0x2200)):
        try:
            c.query(bad)
            raise AssertionError(bad)
        except Error as e:
            check(e.code, code, bad)
    check(c.query("INSERT INTO t (k, c, v) VALUES (1, 1, 'a')"), ("void",), "Void")
    c.close()


def system_tables(port):
    c = Conn(port)
    local = c.query("SELECT * FROM system.local WHERE key = 'local'")
    names = [col[0] for col in local[1]["columns"]]
    row = dict(zip(names, decoded(local)[0]))
    check(row["key"], "local", "system.local's row")
    check(row["partitioner"], "org.apache.cassandra.dht.Murmur3Partitioner", "the partitioner")
    check(row["native_protocol_version"], "4", "the protocol")
    check(len(row["tokens"]), 1, "one token owns the ring")
    check(isinstance(row["host_id"], uuid.UUID) and isinstance(row["schema_version"], uuid.UUID), True, "uuids")
    check(local[1]["columns"][0][1:3], ("system", "local"), "the columns' table")
    check(decoded(c.query("SELECT * FROM system.peers")), [], "no peers")
    check(decoded(c.query("SELECT peer, peer_port, native_address FROM system.peers_v2")), [], "no peers_v2")
    version = decoded(c.query("SELECT schema_version FROM system.local"))[0][0]
    c.query("CREATE TABLE IF NOT EXISTS wire.extra (a int, b text, c double, d set<int>, PRIMARY KEY ((a, b), c))")
    check(decoded(c.query("SELECT schema_version FROM system.local"))[0][0] != version, True,
          "the schema version follows the schema")
    keyspaces = [r[0] for r in decoded(c.query("SELECT keyspace_name FROM system_schema.keyspaces"))]
    check("wire" in keyspaces and "public" in keyspaces, True, "the keyspaces")
    check(keyspaces, sorted(keyspaces), "in order")
    rows = decoded(c.query("SELECT keyspace_name, durable_writes, replication FROM system_schema.keyspaces "
                           "WHERE keyspace_name = 'wire'"))
    check(rows, [("wire", True, {"class": "org.apache.cassandra.locator.SimpleStrategy",
                                 "replication_factor": "1"})], "a keyspace's row")
    tables = decoded(c.query("SELECT table_name, flags FROM system_schema.tables WHERE keyspace_name = ?",
                             ["wire"], types=[(0x0D,)]))
    check([t[0] for t in tables], ["extra", "t"], "the keyspace's tables")
    check(tables[0][1], frozenset(["compound"]), "compound tables")
    cols = decoded(c.query("SELECT column_name, kind, position, clustering_order, type FROM system_schema.columns "
                           "WHERE keyspace_name = 'wire' AND table_name IN ('extra', 't')"))
    check(sorted(cols), sorted([("a", "partition_key", 0, "none", "int"), ("b", "partition_key", 1, "none", "text"),
                                ("c", "clustering", 0, "asc", "double"), ("d", "regular", -1, "none", "set<int>"),
                                ("k", "partition_key", 0, "none", "int"), ("c", "clustering", 0, "desc", "int"),
                                ("v", "regular", -1, "none", "text"), ("w", "regular", -1, "none", "int")]),
          "system_schema.columns")
    indexes = decoded(c.query("SELECT index_name, kind, options FROM system_schema.indexes "
                              "WHERE keyspace_name = 'wire'"))
    check(indexes, [("t_v", "COMPOSITES", {"target": "v"})], "the CQL index, not the partition key's own")
    for empty in ("views", "types", "functions", "aggregates", "triggers"):
        check(decoded(c.query("SELECT * FROM system_schema.%s" % empty)), [], empty)
    check(decoded(c.query("SELECT * FROM system_virtual_schema.keyspaces")), [], "no virtual keyspaces")
    try:
        c.query("SELECT * FROM system_schema.nothing")
        raise AssertionError("an unknown system table")
    except Error as e:
        check(e.code, 0x2200, "an unknown system table")
    pid, markers, columns = c.prepare("SELECT table_name FROM system_schema.tables WHERE keyspace_name = ?")
    check([m[0] for m in markers["columns"]], ["keyspace_name"], "a system marker's name")
    check(decoded(c.execute(pid, ["wire"], markers)), [("extra",), ("t",)], "prepared")
    c.query("CREATE TABLE wire.later (k int PRIMARY KEY)")
    check(decoded(c.execute(pid, ["wire"], markers)), [("extra",), ("later",), ("t",)],
          "prepared again as it runs, it sees the later table")
    # A statement whose columns changed: UNPREPARED, and a driver prepares it again.
    c.query("CREATE TABLE wire.shape (k int PRIMARY KEY, a int)")
    c.query("INSERT INTO wire.shape (k, a) VALUES (1, 2)")
    pid, markers, columns = c.prepare("SELECT * FROM wire.shape WHERE k = ?")
    check([col[0] for col in columns["columns"]], ["k", "a"], "the columns as prepared")
    c.query("ALTER TABLE wire.shape ADD b text")
    try:
        c.execute(pid, [1], markers)
        raise AssertionError("a statement whose columns changed")
    except Error as e:
        check(e.code, 0x2500, "its columns changed: UNPREPARED")
        check(e.rest.short_bytes(), pid, "naming its id")
    again, markers, columns = c.prepare("SELECT * FROM wire.shape WHERE k = ?")
    check((again, [col[0] for col in columns["columns"]]), (pid, ["k", "a", "b"]), "prepared again, the same id")
    check(decoded(c.execute(pid, [1], markers)), [(1, 2, None)], "then its new columns")
    # Another connection's USE changes no statement's shape here.
    other = Conn(port)
    other.query("USE wire")
    check(decoded(c.execute(pid, [1], markers)), [(1, 2, None)], "after another connection's USE")
    other.close()
    c.close()


def describe(port):
    """DESCRIBE as Cassandra 4 answers it, cqlsh's way to show the schema."""
    c = Conn(port)
    c.query("CREATE KEYSPACE shown WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    c.query('CREATE TABLE shown.ev (k int, b text, at timeuuid, "Odd" list<int>, v map<text, int>, '
            'PRIMARY KEY ((k, b), at)) WITH CLUSTERING ORDER BY (at DESC)')
    c.query("CREATE TABLE shown.one (id uuid PRIMARY KEY, name text, tags set<text>)")
    c.query("CREATE INDEX one_name ON shown.one (name)")
    res = c.query("DESCRIBE KEYSPACES")
    check([col[0] for col in res[1]["columns"]], ["keyspace_name", "type", "name"], "DESCRIBE KEYSPACES' columns")
    rows = decoded(res)
    check(("shown", "keyspace", "shown") in rows and ("public", "keyspace", "public") in rows, True, "keyspaces")
    tables = decoded(c.query("DESCRIBE TABLES"))
    check([t for t in tables if t[0] == "shown"], [("shown", "table", "ev"), ("shown", "table", "one")], "tables")
    check([t[0] for t in tables], sorted(t[0] for t in tables), "by keyspace")
    c.query("USE shown")
    check(decoded(c.query("DESCRIBE TABLES")), [("shown", "table", "ev"), ("shown", "table", "one")],
          "the keyspace in use's tables")
    res = c.query("DESCRIBE TABLE ev")
    check([col[0] for col in res[1]["columns"]], ["keyspace_name", "type", "name", "create_statement"],
          "DESCRIBE TABLE's columns")
    ev = decoded(res)
    check(ev, [("shown", "table", "ev", 'CREATE TABLE shown.ev (\n    k int,\n    b text,\n    at timeuuid,\n'
                '    "Odd" list<int>,\n    v map<text, int>,\n    PRIMARY KEY ((k, b), at)\n'
                ') WITH CLUSTERING ORDER BY (at DESC);')], "a table's statement")
    one = decoded(c.query("DESCRIBE shown.one"))
    check([r[1:3] for r in one], [("table", "one"), ("index", "one_name")], "a table and its index")
    check(one[1][3], "CREATE INDEX one_name ON shown.one (name);", "an index's statement")
    check(decoded(c.query("DESCRIBE INDEX one_name")), one[1:], "DESCRIBE INDEX")
    whole = decoded(c.query("DESCRIBE KEYSPACE shown"))
    check([r[1:3] for r in whole], [("keyspace", "shown"), ("table", "ev"), ("table", "one"), ("index", "one_name")],
          "a keyspace's statements")
    check(whole[0][3].startswith("CREATE KEYSPACE shown WITH replication"), True, "the keyspace's statement")
    check(decoded(c.query("DESCRIBE shown")), whole, "DESCRIBE of a keyspace's name")
    # The statements make the same tables again.
    c.query("DROP TABLE ev")
    c.query(ev[0][3])
    check(decoded(c.query("DESCRIBE TABLE ev")), ev, "made again from its statement")
    check(decoded(c.query("DESCRIBE CLUSTER")), [("dsadb", "org.apache.cassandra.dht.Murmur3Partitioner",
                                                  "org.apache.cassandra.locator.SimpleSnitch")], "DESCRIBE CLUSTER")
    for empty in ("TYPES", "FUNCTIONS", "AGGREGATES"):
        check(decoded(c.query("DESCRIBE " + empty)), [], empty)
    for missing in ("DESCRIBE TABLE nothing", "DESCRIBE KEYSPACE nothing", "DESCRIBE INDEX nothing"):
        try:
            c.query(missing)
            raise AssertionError(missing)
        except Error as e:
            check(e.code, 0x2200, missing)
    c.close()


def types_round_trip(port, rng):
    c = Conn(port)
    c.query("USE wire")
    columns = ", ".join("c%d %s" % (i, t) for i, t in enumerate(TYPES))
    c.query("CREATE TABLE types (k int PRIMARY KEY, %s)" % columns)
    names = ", ".join("c%d" % i for i in range(len(TYPES)))
    marks = ", ".join("?" for _ in TYPES)
    pid, markers, cols = c.prepare("INSERT INTO types (k, %s) VALUES (?, %s)" % (names, marks))
    check([m[0] for m in markers["columns"]], ["k"] + ["c%d" % i for i in range(len(TYPES))], "marker names")
    check([m[3] for m in markers["columns"]], [(0x09,)] + [option_of(t) for t in TYPES], "marker types")
    check(markers["columns"][0][1:3], ("wire", "types"), "the markers' table")
    check(cols["count"], 0, "an INSERT has no columns")
    star = c.prepare("SELECT * FROM types WHERE k = ?")[2]
    check([col[0] for col in star["columns"]], ["k"] + sorted("c%d" % i for i in range(len(TYPES))),
          "*: the key, then the others by name")
    sel, smarkers, scols = c.prepare("SELECT k, %s FROM types WHERE k = ?" % names)
    check([col[3] for col in scols["columns"]], [(0x09,)] + [option_of(t) for t in TYPES], "column types")
    expected = {}
    for k in range(60):
        row = [None if rng.random() < 0.15 else random_value(rng, t) for t in TYPES]
        if k == 0:
            row = [random_value(rng, t) for t in TYPES]
        check(c.execute(pid, [k] + row, markers), ("void",), "INSERT")
        expected[k] = row
    for k, row in expected.items():
        got = decoded(c.execute(sel, [k], smarkers))
        check(len(got), 1, "one row")
        for t, value, want in zip(TYPES, got[0][1:], row):
            CHECKS[0] += 1
            assert same(t, value, want), (k, t, value, want)
    # skip_metadata: rows only, read with the prepared columns.
    res = c.execute(sel, [0], smarkers, skip_metadata=True)
    check(res[1]["flags"] & 0x0004, 0x0004, "No_metadata")
    check(len(decoded(res, [col[3] for col in scols["columns"]])[0]), len(TYPES) + 1, "the row, all of it")
    # NaN and the infinities: SQL's DOUBLE PRECISION holds finite numbers.
    dpid, dmarkers, _ = c.prepare("INSERT INTO types (k, c7) VALUES (?, ?)")
    for k, v in ((1000, float("inf")), (1001, float("-inf")), (1002, float("nan"))):
        try:
            c.execute(dpid, [k, v], dmarkers)
            raise AssertionError("a double that is no number")
        except Error as e:
            check(e.code, 0x2200, "%r refused" % v)
    # Values that are no values of their type.
    try:
        c.request(EXECUTE, short(len(dpid)) + dpid + short(1) + b"\x01" + short(2) + bytes_value(b"\0\0\0\1") +
                  bytes_value(b"\1\2"), raise_error=True)
        raise AssertionError("a two-byte double")
    except Error as e:
        check(e.code, 0x2200, "a two-byte double")
    try:
        c.request(EXECUTE, short(len(dpid)) + dpid + short(1) + b"\x01" + short(1) + bytes_value(b"\0\0\0\1"),
                  raise_error=True)
        raise AssertionError("too few values")
    except Error as e:
        check(e.code, 0x2200, "too few values")
    # Counters.
    c.query("CREATE TABLE hits (k int PRIMARY KEY, n counter)")
    upd, umarkers, _ = c.prepare("UPDATE hits SET n = n + ? WHERE k = ?")
    check([m[0] for m in umarkers["columns"]], ["n", "k"], "a counter's markers")
    total = 0
    for _ in range(20):
        step = rng.randint(-1000, 1000)
        total += step
        c.execute(upd, [step, 7], umarkers)
    check(decoded(c.query("SELECT n FROM hits WHERE k = 7")), [(total,)], "a counter")
    # IN ? and LIMIT ?, by name.
    pin, pmarkers, _ = c.prepare("SELECT k FROM types WHERE k IN ? LIMIT ?")
    check([m[0] for m in pin and pmarkers["columns"]], ["in(k)", "[limit]"], "IN and LIMIT markers")
    check(decoded(c.execute(pin, [[3, 1, 2, 999], 2], pmarkers)), [(1,), (2,)], "IN ? LIMIT ?")
    c.close()
    return expected


def composites(port, rng):
    """Tuples and user types: the type options a statement's metadata
    gives (a user type's keyspace, name and fields), random values bound
    in their binary forms and read back, nested ones, lists and maps of
    them, and the schema changes CREATE, ALTER and DROP TYPE announce."""
    c = Conn(port)
    c.query("USE wire")
    check(c.query("CREATE TYPE point (x int, y double, label text)"), ("schema", "CREATED", "TYPE", "wire",
                                                                       "point"), "CREATE TYPE announced")
    c.query("CREATE TYPE shape (name text, at frozen<point>, corners frozen<list<int>>, extra blob)")
    c.query("CREATE TABLE shapes (k int PRIMARY KEY, p frozen<point>, s shape, t tuple<int, text, frozen<point>>, "
            "ps list<frozen<point>>, named map<text, frozen<tuple<bigint, boolean>>>)")
    point = (0x30, "wire", "point", (("x", (0x09,)), ("y", (0x07,)), ("label", (0x0D,))))
    shape = (0x30, "wire", "shape", (("name", (0x0D,)), ("at", point), ("corners", (0x20, (0x09,))),
                                     ("extra", (0x03,))))
    types = [point, shape, (0x31, ((0x09,), (0x0D,), point)), (0x20, point),
             (0x21, (0x0D,), (0x31, ((0x02,), (0x04,))))]
    pid, markers, _ = c.prepare("INSERT INTO shapes (k, p, s, t, ps, named) VALUES (?, ?, ?, ?, ?, ?)")
    check([m[3] for m in markers["columns"]], [(0x09,)] + types, "the markers' type options")
    sel, smarkers, scols = c.prepare("SELECT p, s, t, ps, named FROM shapes WHERE k = ?")
    check([col[3] for col in scols["columns"]], types, "the columns' type options")

    def a_point():
        return (rng.randint(-2 ** 31, 2 ** 31 - 1), rng.choice([0.5, -1e300, 2.0 ** 52 + 1, None]),
                random_text(rng) if rng.random() < 0.8 else None)

    def kept(v):
        # A user type's trailing null fields are left out; a tuple's stay.
        v = list(v)
        while v and v[-1] is None:
            v.pop()
        return tuple(v)

    expected = {}
    for k in range(40):
        p = a_point()
        s = (random_text(rng), a_point() if rng.random() < 0.7 else None,
             [rng.randint(-9, 9) for _ in range(rng.randint(1, 3))] if rng.random() < 0.6 else None,
             bytes(rng.randint(0, 255) for _ in range(rng.randint(1, 5))) if rng.random() < 0.5 else None)
        t = (rng.randint(-99, 99), random_text(rng) if rng.random() < 0.8 else None, a_point())
        ps = [a_point() for _ in range(rng.randint(1, 3))]
        named = {random_text(rng): (rng.randint(-2 ** 63, 2 ** 63 - 1), rng.random() < 0.5)
                 for _ in range(rng.randint(1, 3))}
        row = [p, s, t, ps, named]
        if rng.random() < 0.2:
            row[rng.randrange(5)] = None
        check(c.execute(pid, [k] + row, markers), ("void",), "INSERT of tuples and user types")
        want = [kept(p) if row[0] is not None else None,
                kept((s[0], kept(s[1]) if s[1] is not None else None, s[2], s[3])) if row[1] is not None else None,
                (t[0], t[1], kept(t[2])) if row[2] is not None else None,
                [kept(x) for x in ps] if row[3] is not None else None,
                named if row[4] is not None else None]
        expected[k] = want
    for k, want in expected.items():
        got = decoded(c.execute(sel, [k], smarkers))
        check(len(got), 1, "one row")
        check(list(got[0]), want, ("tuples and user types read back", k))
    # A field read is its own column, named as Cassandra names it.
    res = c.query("SELECT p.x, s.at FROM shapes WHERE k = 0")
    check([(col[0], col[3]) for col in res[1]["columns"]], [("p.x", (0x09,)), ("s.at", point)], "fields' columns")
    check(decoded(res), [(expected[0][0][0] if expected[0][0] else None,
                          expected[0][1][1] if expected[0][1] and len(expected[0][1]) > 1 else None)],
          "fields read")
    # A value with fewer fields than its type: the rest null.
    pp, pmarkers, _ = c.prepare("INSERT INTO shapes (k, p) VALUES (?, ?)")
    c.execute(pp, [100, (5,)], pmarkers)
    check(decoded(c.query("SELECT p FROM shapes WHERE k = 100")), [((5,),)], "a short user type value")
    four = {"columns": [pmarkers["columns"][0], ("p", "wire", "shapes", (0x31, ((0x09,), (0x07,), (0x0D,),
                                                                             (0x0D,))))]}
    try:
        c.execute(pp, [101, (1, 2.0, "x", "too many")], four)
        raise AssertionError("a user type value with too many fields")
    except Error as e:
        check(e.code, 0x2200, "too many fields refused")
    check(c.query("ALTER TYPE point ADD z int"), ("schema", "UPDATED", "TYPE", "wire", "point"), "ALTER TYPE")
    res = c.query("SELECT p FROM shapes WHERE k = 100")
    check(res[1]["columns"][0][3][3][-1], ("z", (0x09,)), "the field added in the metadata")
    check(decoded(res), [((5,),)], "a value written before the field was added")
    c.query("DROP TABLE shapes")
    c.query("DROP TYPE shape")
    check(c.query("DROP TYPE point"), ("schema", "DROPPED", "TYPE", "wire", "point"), "DROP TYPE")
    c.close()


def statics(port, rng):
    """Static columns: markers named and ordered as the statement has
    them, though it is written as several; a partition's static columns
    read with each row and alone; prepared batches of them."""
    c = Conn(port)
    c.query("USE wire")
    c.query("CREATE TABLE board (team int, at int, score int static, motto text static, note text, "
            "PRIMARY KEY (team, at))")
    pid, markers, _ = c.prepare("INSERT INTO board (team, motto, at, note, score) VALUES (?, ?, ?, ?, ?)")
    check([(m[0], m[3]) for m in markers["columns"]],
          [("team", (0x09,)), ("motto", (0x0D,)), ("at", (0x09,)), ("note", (0x0D,)), ("score", (0x09,))],
          "a static table's markers, in the statement's order")
    upd, umarkers, _ = c.prepare("UPDATE board USING TTL ? SET score = ?, note = ? WHERE team = ? AND at = ?")
    check([m[0] for m in umarkers["columns"]], ["[ttl]", "score", "note", "team", "at"], "UPDATE's markers")
    only, omarkers, _ = c.prepare("INSERT INTO board (team, score) VALUES (?, ?)")
    model = {}
    for _ in range(60):
        team, at = rng.randint(0, 5), rng.randint(0, 3)
        kind = rng.random()
        if kind < 0.4:
            motto, note, score = random_text(rng, 4), random_text(rng, 3), rng.randint(-99, 99)
            c.execute(pid, [team, motto, at, note, score], markers)
            p = model.setdefault(team, {"rows": {}, "score": None, "motto": None})
            p["rows"][at] = note
            p["score"], p["motto"] = score, motto
        elif kind < 0.7:
            score, note = rng.randint(-99, 99), random_text(rng, 3)
            c.execute(upd, [600, score, note, team, at], umarkers)
            p = model.setdefault(team, {"rows": {}, "score": None, "motto": None})
            p["rows"][at] = note
            p["score"] = score
        else:
            score = rng.randint(-99, 99)
            c.execute(only, [team, score], omarkers)
            model.setdefault(team, {"rows": {}, "score": None, "motto": None})["score"] = score
    sel, smarkers, scols = c.prepare("SELECT * FROM board WHERE team = ?")
    check([col[0] for col in scols["columns"]], ["team", "at", "motto", "score", "note"],
          "*: the key, the static columns, then the others")
    for team in range(6):
        p = model.get(team)
        want = []
        if p and p["rows"]:
            want = [(team, at, p["motto"], p["score"], note) for at, note in sorted(p["rows"].items())]
        elif p and (p["score"] is not None or p["motto"] is not None):
            want = [(team, None, p["motto"], p["score"], None)]
        check(decoded(c.execute(sel, [team], smarkers)), want, ("a partition with static columns", team))
    # A prepared batch: its markers in order across the statements.
    bid, bmarkers, _ = c.prepare("BEGIN BATCH UPDATE board SET motto = ? WHERE team = ?; "
                                 "INSERT INTO board (team, at, note) VALUES (?, ?, ?) APPLY BATCH")
    check([m[0] for m in bmarkers["columns"]], ["motto", "team", "team", "at", "note"], "a batch's markers")
    c.execute(bid, ["batched", 9, 9, 1, "n"], bmarkers)
    check(decoded(c.query("SELECT team, at, motto, score, note FROM board WHERE team = 9")),
          [(9, 1, "batched", None, "n")], "a prepared batch of static and other columns")
    c.query("DROP TABLE board")
    c.close()


def elements(port, rng):
    """A collection's elements as cells: writetime, ttl, maxwritetime and
    minwritetime of non-frozen collections as Cassandra 5 types them
    (list<bigint>, list<int> with nulls, bigint), element writes and
    deletions bound by markers, a conditional one's in order."""
    c = Conn(port)
    c.query("USE wire")
    c.query("CREATE TABLE cells (k int PRIMARY KEY, s set<text>, l list<int>, m map<text, int>, v int)")
    add, amarkers, _ = c.prepare("UPDATE cells USING TIMESTAMP ? AND TTL ? SET s = s + ?, m[?] = ? WHERE k = ?")
    check([m[0] for m in amarkers["columns"]], ["[timestamp]", "[ttl]", "s", "key(m)", "value(m)", "k"],
          "an element write's markers")
    model = {}
    for _ in range(40):
        k, t = rng.randint(0, 3), rng.randint(100, 200)
        ttl = rng.choice([0, 0, 900])
        word, key, value = rng.choice("abc"), rng.choice("xyz"), rng.randint(0, 9)
        c.execute(add, [t, ttl, frozenset([word]), key, value, k], amarkers)
        row = model.setdefault(k, {"s": {}, "m": {}})
        if not (word in row["s"] and row["s"][word][0] > t):
            row["s"][word] = (t, ttl)
        if not (key in row["m"] and row["m"][key][1] > t):
            row["m"][key] = (value, t, ttl)
    res = c.query("SELECT k, s, writetime(s), ttl(s), maxwritetime(s), minwritetime(m), writetime(m), m FROM cells")
    options = [col[3] for col in res[1]["columns"]]
    check(options[2:7], [(0x20, (0x02,)), (0x20, (0x09,)), (0x02,), (0x02,), (0x20, (0x02,))],
          "the types of the elements' times")
    check([col[0] for col in res[1]["columns"]][2:6],
          ["writetime(s)", "ttl(s)", "maxwritetime(s)", "minwritetime(m)"], "their names")
    for k, s, times, ttls, most, least, mtimes, m in decoded(res):
        row = model[k]
        words = sorted(row["s"])
        check((sorted(s), times), (words, [row["s"][w][0] for w in words]), ("a set's elements' times", k))
        check([t is None for t in ttls], [not row["s"][w][1] for w in words], ("which elements have TTLs", k))
        check(all(t is None or 880 <= t <= 900 for t in ttls), True, ("their TTLs", ttls))
        check(most, max(row["s"][w][0] for w in words), "maxwritetime")
        keys = sorted(row["m"])
        check(mtimes, [row["m"][key][1] for key in keys], ("a map's", k))
        check(least, min(mtimes), "minwritetime")
        check(m, dict((key, row["m"][key][0]) for key in keys), ("the map", k))
    # An element deleted by a marker; a conditional write's markers in order.
    gone, gmarkers, _ = c.prepare("DELETE m[?] FROM cells WHERE k = ?")
    c.execute(gone, ["x", 0], gmarkers)
    check(decoded(c.query("SELECT m FROM cells WHERE k = 0"))[0][0].get("x"), None, "an element deleted")
    cond, cmarkers, _ = c.prepare("UPDATE cells USING TTL ? SET v = ?, s = s + ?, l = l + ? WHERE k = ? IF EXISTS")
    check([m[0] for m in cmarkers["columns"]], ["[ttl]", "v", "s", "l", "k"], "a conditional write's markers")
    c.execute(cond, [700, 5, frozenset(["q"]), [3, 4], 1], cmarkers)
    got = decoded(c.query("SELECT v, l, ttl(l), s FROM cells WHERE k = 1"))[0]
    check((got[0], got[1], "q" in got[3]), (5, [3, 4], True), ("bound in order", got))
    check(all(690 <= t <= 700 for t in got[2]), True, ("its TTL", got[2]))
    c.query("DROP TABLE cells")
    c.close()


def f32(x):
    return struct.unpack(">f", struct.pack(">f", x))[0]


def random_duration_fields(rng):
    sign = rng.choice([1, -1])
    months = rng.choice([0, rng.randint(0, 50), rng.randint(0, 2 ** 31 - 1)])
    days = rng.choice([0, rng.randint(0, 50), rng.randint(0, 2 ** 31 - 1)])
    nanos = rng.choice([0, rng.randint(0, 10 ** 12), rng.randint(0, 2 ** 63 - 1)])
    return (sign * months, sign * days, sign * nanos)


def durations_and_vectors(port, rng):
    """Durations and vectors on the wire, as Cassandra 5 sends them: a
    duration as three zigzag vints, a vector as the custom VectorType with
    its elements' bytes alone; their markers, a list of durations; values
    that are none refused; ANN by a marker; a similarity's float."""
    c = Conn(port)
    c.query("USE wire")
    c.query("CREATE TABLE dv (k int PRIMARY KEY, d duration, v vector<float, 3>, w vector<double, 2>, "
            "l list<duration>)")
    c.query("CREATE CUSTOM INDEX dv_v ON dv (v) USING 'StorageAttachedIndex' "
            "WITH OPTIONS = {'similarity_function': 'euclidean'}")
    pid, markers, _ = c.prepare("INSERT INTO dv (k, d, v, w, l) VALUES (?, ?, ?, ?, ?)")
    check([m[3] for m in markers["columns"]], [(0x09,), (0x15,), option_of("vector<float, 3>"),
                                               option_of("vector<double, 2>"), (0x20, (0x15,))], "their markers")
    check(option_of("vector<float, 3>"), (0x00, VECTOR + "(org.apache.cassandra.db.marshal.FloatType, 3)"),
          "a vector's custom type")
    model = {}
    for k in range(60):
        row = [random_duration_fields(rng), [f32(rng.uniform(-1, 1)) for _ in range(3)],
               [rng.uniform(-100, 100) for _ in range(2)],
               [random_duration_fields(rng) for _ in range(rng.randint(1, 3))]]
        if k % 9 == 8:
            row = [None, None, None, None]
        c.execute(pid, [k] + row, markers)
        model[k] = tuple(row)
    sel, smarkers, scols = c.prepare("SELECT d, v, w, l FROM dv WHERE k = ?")
    check([col[3] for col in scols["columns"]], [m[3] for m in markers["columns"][1:]], "their columns' types")
    for k, want in model.items():
        check(decoded(c.execute(sel, [k], smarkers)), [want], ("durations and vectors read back", k))
    # The text Cassandra writes of the vints.
    c.execute(pid, [100, (14, 3, 3723004005006), [1.0, 0.0, 0.0], [0.5, 2.0], [(0, 0, -5)]], markers)
    check(decoded(c.query("SELECT toJson(d), toJson(l) FROM dv WHERE k = 100")),
          [('"1y2mo3d1h2m3s4ms5us6ns"', '["-5ns"]')], "the text of a duration")
    model[100] = ((14, 3, 3723004005006), [1.0, 0.0, 0.0], [0.5, 2.0], [(0, 0, -5)])
    # Values that are none: mixed signs, short vectors, months past 32 bits.
    for d, v in (((1, -1, 0), [0.0, 0.0, 0.0]), ((2 ** 31, 0, 0), [0.0, 0.0, 0.0])):
        try:
            c.execute(pid, [900, d, v, None, None], markers)
            raise AssertionError(("a duration that is none", d))
        except Error as e:
            check(e.code, 0x2200, ("a duration that is none", d))
    try:
        c.request(EXECUTE, short(len(pid)) + pid + short(1) + b"\x01" + short(5) + bytes_value(b"\0\0\0\1") +
                  bytes_value(vint(0) * 3) + bytes_value(b"\0" * 8) + bytes_value(None) + bytes_value(None),
                  raise_error=True)
        raise AssertionError("a vector of two floats for three")
    except Error as e:
        check(e.code, 0x2200, "a vector of two floats for three")
    # ANN by a marker, nearest by the index's similarity, with each one's.
    ann, amarkers, acols = c.prepare("SELECT k, similarity_euclidean(v, ?) FROM dv ORDER BY v ANN OF ? LIMIT 3")
    check([m[3] for m in amarkers["columns"]], [option_of("vector<float, 3>")] * 2, "ANN's markers")
    check([col[3] for col in acols["columns"]], [(0x09,), (0x08,)], "a similarity is a float")
    for _ in range(5):
        query = [f32(rng.uniform(-1, 1)) for _ in range(3)]
        got = decoded(c.execute(ann, [query, query], amarkers))
        ranked = sorted((1 / (1 + sum((x - y) ** 2 for x, y in zip(row[1], query))), k)
                        for k, row in model.items() if row[1] is not None)[::-1]
        check([k for k, _ in got], [k for _, k in ranked[:3]], ("ANN's nearest", query))
        for (k, similarity), (want, _) in zip(got, ranked):
            check(abs(similarity - want) < 1e-5, True, ("a similarity", k, similarity, want))
    c.query("DROP TABLE dv")
    # Vectors of other scalars: fixed elements alone, others after their
    # lengths as unsigned vints.
    kinds = ["int", "bigint", "text", "boolean", "uuid", "timestamp", "date", "smallint", "varint", "decimal",
             "inet", "blob", "duration", "ascii", "tinyint", "time", "timeuuid", "double"]
    c.query("CREATE TABLE vo (k int PRIMARY KEY, %s)" % ", ".join("c%d vector<%s, %d>" % (i, t, 1 + i % 3)
                                                                 for i, t in enumerate(kinds)))
    pid, markers, _ = c.prepare("INSERT INTO vo (k, %s) VALUES (?, %s)" %
                                (", ".join("c%d" % i for i in range(len(kinds))), ", ".join("?" for _ in kinds)))
    check([m[3] for m in markers["columns"][1:]], [option_of("vector<%s, %d>" % (t, 1 + i % 3))
                                                   for i, t in enumerate(kinds)], "the vectors' markers")
    check(markers["columns"][3][3], (0x00, VECTOR + "(org.apache.cassandra.db.marshal.UTF8Type, 3)"),
          "a vector of text's custom type")
    sel, smarkers, _ = c.prepare("SELECT %s FROM vo WHERE k = ?" % ", ".join("c%d" % i for i in range(len(kinds))))
    for k in range(30):
        row = []
        for i, t in enumerate(kinds):
            values = []
            for _ in range(1 + i % 3):
                values.append(random_duration_fields(rng) if t == "duration" else random_value(rng, t))
            row.append(values)
        c.execute(pid, [k] + row, markers)
        got = decoded(c.execute(sel, [k], smarkers))[0]
        for t, value, want in zip(kinds, got, row):
            CHECKS[0] += 1
            assert all(same(t, x, y) for x, y in zip(value, want)) and len(value) == len(want), (k, t, value, want)
    try:
        c.request(EXECUTE, short(len(pid)) + pid + short(1) + b"\x01" + short(1 + len(kinds)) +
                  bytes_value(b"\0\0\0\1") + bytes_value(b"\0\0\0\1\0") +
                  b"".join(bytes_value(None) for _ in kinds[1:]), raise_error=True)
        raise AssertionError("a vector of ints with a byte too many")
    except Error as e:
        check(e.code, 0x2200, "a vector of ints with a byte too many")
    c.query("DROP TABLE vo")
    c.close()


def operators_and_functions(port):
    """Operators and Cassandra 5's functions on the wire: each column's
    type as Cassandra's table gives it, and its name as Cassandra's."""
    c = Conn(port)
    c.query("USE wire")
    c.query("CREATE TABLE ops (k int PRIMARY KEY, n int, b bigint, f float, d double, v varint, x text, "
            "l list<int>, m map<int, text>, at timestamp)")
    c.query("INSERT INTO ops (k, n, b, f, d, v, x, l, m, at) VALUES (1, 7, 10, 1.5, 2.5, 100, 'a', [1, 2], "
            "{2: 'two'}, '2026-01-31 00:00:00')")
    columns = ["n + 1", "n * f", "b + f", "n + v", "-n", "x + 'z'", "at + 1mo", "abs(n)", "round(d)", "exp(f)",
               "map_keys(m)", "map_values(m)", "collection_count(l)", "collection_sum(l)", "to_unix_timestamp(at)",
               "intAsBlob(n)", "blob_as_int(0x00000005)", "mask_inner(x, 1, null)", "mask_hash(x)"]
    _, _, cols = c.prepare("SELECT %s FROM ops WHERE k = 1" % ", ".join(columns))
    check([col[0] for col in cols["columns"]],
          ["n + 1", "n * f", "b + f", "n + v", "-n", "x + 'z'", "at + 1mo", "system.abs(n)", "system.round(d)",
           "system.exp(f)", "system.map_keys(m)", "system.map_values(m)", "system.collection_count(l)",
           "system.collection_sum(l)", "system.to_unix_timestamp(at)", "system.intasblob(n)",
           "system.blob_as_int(0x00000005)", "system.mask_inner(x, 1, null)", "system.mask_hash(x)"],
          "the columns' names, as Cassandra's")
    check([col[3] for col in cols["columns"]],
          [(0x09,), (0x08,), (0x07,), (0x0E,), (0x09,), (0x0D,), (0x0B,), (0x09,), (0x07,), (0x08,),
           (0x22, (0x09,)), (0x20, (0x0D,)), (0x09,), (0x09,), (0x02,), (0x03,), (0x09,), (0x0D,), (0x03,)],
          "the columns' types, as Cassandra's")
    got = decoded(c.query("SELECT %s FROM ops WHERE k = 1" % ", ".join(columns)))[0]
    check(got[:6] + got[7:9] + got[10:14] + got[15:18],
          (8, 10.5, 11.5, 107, -7, "az", 7, 3.0, frozenset([2]), ["two"], 2, 3, b"\0\0\0\7", 5, "a"),
          "their values")
    c.query("DROP TABLE ops")
    c.close()


def functions(port):
    """User-defined functions and aggregates on the wire: their schema
    changes (keyspace, name, argument types), a function's failure as
    Cassandra's FunctionFailure (keyspace, function, argument types),
    their columns' names and types, and their system_schema rows."""
    c = Conn(port)
    c.query("USE wire")
    check(c.query("CREATE FUNCTION twice(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java "
                  "AS 'return x * 2;'"), ("schema", "CREATED", "FUNCTION", "wire", "twice", ["int"]), "CREATE FUNCTION")
    check(c.query("CREATE OR REPLACE FUNCTION twice(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java "
                  "AS 'return x + x;'"), ("schema", "UPDATED", "FUNCTION", "wire", "twice", ["int"]), "replaced")
    check(c.query("CREATE FUNCTION IF NOT EXISTS twice(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java "
                  "AS 'return 0;'"), ("void",), "IF NOT EXISTS of one that is")
    check(c.query("CREATE FUNCTION acc(s tuple<int, bigint>, v int) CALLED ON NULL INPUT RETURNS tuple<int, bigint> "
                  "LANGUAGE java AS 'if (v != null) { s.setInt(0, s.getInt(0) + 1); s.setLong(1, s.getLong(1) + v); } "
                  "return s;'"),
          ("schema", "CREATED", "FUNCTION", "wire", "acc", ["frozen<tuple<int, bigint>>", "int"]), "a tuple argument")
    c.query("CREATE FUNCTION mean(s tuple<int, bigint>) CALLED ON NULL INPUT RETURNS double LANGUAGE java "
            "AS 'return s.getInt(0) == 0 ? null : Double.valueOf((double) s.getLong(1) / s.getInt(0));'")
    check(c.query("CREATE AGGREGATE average(int) SFUNC acc STYPE tuple<int, bigint> FINALFUNC mean "
                  "INITCOND (0, 0)"), ("schema", "CREATED", "AGGREGATE", "wire", "average", ["int"]),
          "CREATE AGGREGATE")
    c.query("CREATE FUNCTION fails(x int) CALLED ON NULL INPUT RETURNS int LANGUAGE java "
            "AS 'throw new IllegalStateException(\"no \" + x);'")
    c.query("CREATE TABLE nums (k int PRIMARY KEY, v int)")
    for k in range(1, 5):
        c.query("INSERT INTO nums (k, v) VALUES (%d, %d)" % (k, k * 10))
    res = c.query("SELECT twice(v), average(v), wire.twice(k) FROM nums WHERE k IN (1, 2, 3, 4)")
    check([col[0] for col in res[1]["columns"]], ["wire.twice(v)", "wire.average(v)", "wire.twice(k)"],
          "their columns' names")
    check([col[3] for col in res[1]["columns"]], [(0x09,), (0x07,), (0x09,)], "their columns' types")
    res = c.query("SELECT twice(v) FROM nums WHERE k = 2")
    check(decoded(res), [(40,)], "a function's value")
    res = c.query("SELECT average(v) FROM nums")
    check(decoded(res), [(25.0,)], "an aggregate's value")
    try:
        c.query("SELECT fails(v) FROM nums WHERE k = 3")
        raise AssertionError("a function that throws")
    except Error as e:
        check((e.code, e.message, e.rest.string(), e.rest.string(), e.rest.string_list()),
              (0x1400, "execution of 'wire.fails[int]' failed: java.lang.IllegalStateException: no 30", "wire",
               "fails", ["int"]), "FunctionFailure")
    try:
        c.query("CREATE FUNCTION bad(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java AS 'return x +;'")
        raise AssertionError("Java that does not compile")
    except Error as e:
        check((e.code, e.message.split("\n")[0]), (0x2200, "Java source compilation failed:"), "InvalidRequest")
    res = c.query("SELECT function_name, argument_types, argument_names, return_type FROM system_schema.functions "
                  "WHERE keyspace_name = 'wire'")
    pair = "frozen<tuple<int, bigint>>"
    check(sorted(decoded(res)), [("acc", [pair, "int"], ["s", "v"], pair), ("fails", ["int"], ["x"], "int"),
                                 ("mean", [pair], ["s"], "double"), ("twice", ["int"], ["x"], "int")],
          "system_schema.functions")
    check(c.query("DROP AGGREGATE average"), ("schema", "DROPPED", "AGGREGATE", "wire", "average", ["int"]),
          "DROP AGGREGATE")
    check(c.query("DROP FUNCTION twice"), ("schema", "DROPPED", "FUNCTION", "wire", "twice", ["int"]),
          "DROP FUNCTION")
    check(c.query("DROP FUNCTION IF EXISTS twice"), ("void",), "DROP of none")
    c.query("DROP TABLE nums")
    c.close()


def paging(port, rng):
    c = Conn(port)
    c.query("USE wire")
    c.query("CREATE TABLE pages (k int, c int, v text, PRIMARY KEY (k, c))")
    pid, markers, _ = c.prepare("INSERT INTO pages (k, c, v) VALUES (?, ?, ?)")
    want = []
    for k in range(3):
        for i in range(37):
            v = random_text(rng)
            c.execute(pid, [k, i, v], markers)
            want.append((k, i, v))
    want_by_key = {k: [w for w in want if w[0] == k] for k in range(3)}
    for size in (1, 5, 36, 37, 38, 1000):
        state, got, pages = None, [], 0
        while True:
            assert pages <= 40, "too many pages"
            res = c.query("SELECT k, c, v FROM pages WHERE k = 1", page_size=size, state=state)
            got += decoded(res)
            pages += 1
            state = res[1]["state"]
            if not res[1]["flags"] & 0x0002:
                check(state, None, "no state on the last page")
                break
            check(len(res[2]), size, "a full page")
        check(got, want_by_key[1], "page size %d" % size)
        check(pages, max(1, -(-37 // size)) if size < 1000 else 1, "pages of %d" % size)
    # Prepared, with skip_metadata on the pages after the first.
    sel, smarkers, scols = c.prepare("SELECT k, c, v FROM pages WHERE k = ?")
    res = c.execute(sel, [2], smarkers, page_size=10)
    got, state = decoded(res), res[1]["state"]
    options = [col[3] for col in scols["columns"]]
    while state:
        assert len(got) <= 37, "rows past the result's"
        res = c.execute(sel, [2], smarkers, page_size=10, state=state, skip_metadata=True)
        got += decoded(res, options)
        state = res[1]["state"]
    check(got, want_by_key[2], "prepared pages")
    # A paging state taken to another connection: the statement runs again.
    res = c.query("SELECT k, c, v FROM pages WHERE k = 0", page_size=7)
    first = decoded(res)
    other = Conn(port)
    other.query("USE wire")
    rest = []
    state = res[1]["state"]
    while state:
        assert len(rest) <= 37, "rows past the result's"
        r = other.query("SELECT k, c, v FROM pages WHERE k = 0", page_size=7, state=state)
        rest += decoded(r)
        state = r[1]["state"]
    check(first + rest, want_by_key[0], "pages on another connection")
    try:
        other.query("SELECT k, c, v FROM pages WHERE k = 2", page_size=7, state=res[1]["state"])
        raise AssertionError("a paging state of another query")
    except Error as e:
        check(e.code, 0x000A, "a paging state of another query")
    # Pages taken in turn on two connections: each one runs the statement again.
    for size in (1, 4, 9):
        conns, rows, state, turn = (c, other), [], None, 0
        while True:
            assert len(rows) <= 37, "rows past the result's"
            r = conns[turn % 2].query("SELECT k, c, v FROM pages WHERE k = 1", page_size=size, state=state)
            rows += decoded(r)
            state, turn = r[1]["state"], turn + 1
            if not state:
                break
        check(rows, want_by_key[1], "pages of %d on two connections in turn" % size)
    # The same statement with other values: their paging states are not each other's.
    r1 = c.execute(sel, [1], smarkers, page_size=5)
    r2 = c.execute(sel, [2], smarkers, page_size=5)
    try:
        c.execute(sel, [2], smarkers, page_size=5, state=r1[1]["state"])
        raise AssertionError("a paging state of other values")
    except Error as e:
        check(e.code, 0x000A, "a paging state of other values")
    check(decoded(c.execute(sel, [2], smarkers, page_size=5, state=r2[1]["state"])), want_by_key[2][5:10],
          "the right one")
    other.close()
    # Many results paged at once: the oldest give way, and run again.
    states = []
    for k in (0, 1, 2) * 4:
        r = c.query("SELECT k, c, v FROM pages WHERE k = %d" % k, page_size=3)
        states.append((k, r[1]["state"]))
    for k, state in states:
        got = []
        while state:
            assert len(got) <= 37, "rows past the result's"
            r = c.query("SELECT k, c, v FROM pages WHERE k = %d" % k, page_size=3, state=state)
            got += decoded(r)
            state = r[1]["state"]
        check(got, want_by_key[k][3:], "a result paged among many")
    c.close()


def named_values_and_batches(port):
    c = Conn(port)
    c.query("USE wire")
    c.query("CREATE TABLE nv (k int PRIMARY KEY, a text, b int)")
    c.query("INSERT INTO nv (k, a, b) VALUES (:k, :a, :b)", values=["x", 5, 1], names=["a", "b", "k"],
            types=[(0x0D,), (0x09,), (0x09,)])
    check(decoded(c.query("SELECT k, a, b FROM nv WHERE k = :key", values=[1], names=["key"], types=[(0x09,)])),
          [(1, "x", 5)], "named values, in another order")
    c.query("INSERT INTO nv (k, a, b) VALUES (?, ?, ?)", values=[2, "y", 6], names=["k", "a", "b"],
            types=[(0x09,), (0x0D,), (0x09,)])
    check(decoded(c.query("SELECT a FROM nv WHERE k = 2")), [("y",)], "values named after the columns")
    try:
        c.query("SELECT a FROM nv WHERE k = :key", values=[1], names=["nope"], types=[(0x09,)])
        raise AssertionError("an unknown name")
    except Error as e:
        check(e.code, 0x2200, "an unknown name")
    pid, markers, _ = c.prepare("INSERT INTO nv (k, a, b) VALUES (?, ?, ?)")

    def batch(statements, kind=0):
        body = bytes([kind]) + short(len(statements))
        for s in statements:
            if isinstance(s, tuple):
                body += b"\x01" + short(len(s[0])) + s[0] + short(len(s[1]))
                for v, m in zip(s[1], markers["columns"]):
                    body += bytes_value(encode(m[3], v))
            else:
                body += b"\x00" + long_string(s) + short(0)
        return c.request(BATCH, body + short(1) + b"\0")

    op, data = batch(["INSERT INTO nv (k, a, b) VALUES (10, 'p', 1)", (pid, [11, "q", 2]),
                      "UPDATE nv SET b = 3 WHERE k = 10"])
    check((op, result(data)), (RESULT, ("void",)), "a BATCH")
    check(decoded(c.query("SELECT k, a, b FROM nv WHERE k IN (10, 11)")), [(10, "p", 3), (11, "q", 2)],
          "the BATCH's rows")
    op, data = batch(["INSERT INTO nv (k, a, b) VALUES (20, 'r', 1)", "INSERT INTO nv (k, a, b) VALUES (21, 's', 'x')"])
    check((op, Reader(data).int()), (ERROR, 0x2200), "a BATCH that fails")
    check(decoded(c.query("SELECT k FROM nv WHERE k IN (20, 21)")), [], "changes nothing")
    op, data = batch(["INSERT INTO nv (k, a, b) VALUES (22, 't', 1)", (b"\0" * 16, [23, "u", 2])])
    r = Reader(data)
    check((op, r.int()), (ERROR, 0x2500), "an unprepared statement in a BATCH")
    r.string()
    check(r.short_bytes(), b"\0" * 16, "names its id")
    check(decoded(c.query("SELECT k FROM nv WHERE k = 22")), [], "and changes nothing")
    op, data = c.request(EXECUTE, short(16) + b"\1" * 16 + short(1) + b"\0")
    r = Reader(data)
    check((op, r.int()), (ERROR, 0x2500), "EXECUTE of an unknown id")
    r.string()
    check(r.short_bytes(), b"\1" * 16, "names its id")
    again, _, _ = c.prepare("INSERT INTO nv (k, a, b) VALUES (?, ?, ?)")
    check(again, pid, "preparing again finds it")
    # Lightweight transactions answer [applied].
    res = c.query("INSERT INTO nv (k, a, b) VALUES (30, 'v', 1) IF NOT EXISTS")
    check((res[1]["columns"][0][0], decoded(res)), ("[applied]", [(True,)]), "IF NOT EXISTS")
    check(decoded(c.query("INSERT INTO nv (k, a, b) VALUES (30, 'w', 1) IF NOT EXISTS")), [(False,)], "not applied")
    # JSON: INSERT JSON's one marker, named [json]; SELECT JSON's one column.
    pid, markers, _ = c.prepare("INSERT INTO nv JSON ?")
    check([(m[0], m[3]) for m in markers["columns"]], [("[json]", (0x0D,))], "INSERT JSON's marker")
    c.execute(pid, ['{"k": 40, "a": "j\u00e9", "b": 7}'], markers)
    res = c.query("SELECT JSON k, a, b FROM nv WHERE k = 40")
    check([(m[0], m[3]) for m in res[1]["columns"]], [("[json]", (0x0D,))], "SELECT JSON's column")
    check([json.loads(v) for (v,) in decoded(res)], [{"k": 40, "a": "j\u00e9", "b": 7}], "a row as JSON")
    pid, markers, _ = c.prepare("INSERT INTO nv JSON ? DEFAULT UNSET")
    c.execute(pid, ['{"k": 40, "b": 8}'], markers)
    check(decoded(c.query("SELECT a, b FROM nv WHERE k = 40")), [("j\u00e9", 8)], "DEFAULT UNSET keeps a")
    try:
        c.execute(pid, ['{"k": 40, "zz": 1}'], markers)
        raise AssertionError("an unknown member")
    except Error as e:
        check((e.code, "unrecognized column: zz" in e.message), (0x2200, True), "an unknown member")
    c.close()


def lock_wait(port):
    """A statement waits for another connection's transaction, and runs once it ends."""
    a, b = Conn(port), Conn(port)
    a.query("USE wire")
    b.query("USE wire")
    a.query("CREATE TABLE locked (k int PRIMARY KEY, v int)")
    a.query("INSERT INTO locked (k, v) VALUES (1, 0)")
    a.query("BEGIN")
    a.query("UPDATE locked SET v = 1 WHERE k = 1")
    stream = b.send(QUERY, long_string("UPDATE locked SET v = 11 WHERE k = 1") + short(1) + b"\0")
    b.sock.settimeout(0.5)
    try:
        b.receive()
        raise AssertionError("the UPDATE did not wait")
    except socket.timeout:
        pass
    CHECKS[0] += 1
    b.sock.settimeout(20)
    a.query("COMMIT")
    _, _, got, op, data = b.receive()
    check((got, op, result(data)), (stream, RESULT, ("void",)), "it ran once the other committed")
    check(decoded(a.query("SELECT v FROM locked WHERE k = 1")), [(11,)], "after the other's change")
    a.close()
    b.close()


def passwords(program, root):
    directory = os.path.join(root, "auth")
    os.makedirs(directory)
    subprocess.run([program, directory, "-e", "CREATE ROLE alice LOGIN PASSWORD 'secret'"], check=True,
                   capture_output=True)
    server = Server(program, directory, ["--auth", "scram-sha-256"])
    try:
        c = Conn(server.cql, auth=("alice", "secret"))
        check(c.query("SELECT key FROM system.local")[0], "rows", "a password that matches")
        c.close()
        for codec in ("lz4", "snappy"):
            c = Conn(server.cql, auth=("alice", "secret"), compression=codec)
            check(c.query("SELECT key FROM system.local")[0], "rows", "a password, then %s" % codec)
            check((c.plain_in, c.packed_in), (2, 1), "AUTHENTICATE and AUTH_SUCCESS in the clear (%s)" % codec)
            c.close()
        driver(server.cql, auth=("alice", "secret"))
        for user, password in (("alice", "wrong"), ("nobody", "secret")):
            c = Conn(server.cql, startup=False)
            op, data = c.request(STARTUP, string_map({"CQL_VERSION": "3.4.5"}))
            r = Reader(data)
            check((op, r.string()), (AUTHENTICATE, "org.apache.cassandra.auth.PasswordAuthenticator"),
                  "a password asked for")
            op, data = c.request(AUTH_RESPONSE, bytes_value(b"\0" + user.encode() + b"\0" + password.encode()))
            check((op, Reader(data).int()), (ERROR, 0x0100), "bad credentials for %s" % user)
            c.close()
        c = Conn(server.cql, startup=False)
        c.request(STARTUP, string_map({"CQL_VERSION": "3.4.5"}))
        op, data = c.request(QUERY, long_string("SELECT key FROM system.local") + short(1) + b"\0")
        check((op, Reader(data).int()), (ERROR, 0x000A), "nothing runs before the password")
        c.close()
    finally:
        server.stop()


def tls(program, root):
    if not shutil.which("openssl"):
        print("cqlwire: no openssl, TLS skipped")
        return
    key, cert = os.path.join(root, "key.pem"), os.path.join(root, "cert.pem")
    made = subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert,
                           "-days", "1", "-subj", "/CN=localhost"], capture_output=True)
    if made.returncode:
        print("cqlwire: openssl could not make a certificate, TLS skipped")
        return
    directory = os.path.join(root, "tls")
    os.makedirs(directory)
    for require in (False, True):
        extra = ["--tls-cert", cert, "--tls-key", key] + (["--require-tls"] if require else [])
        server = Server(program, directory, extra)
        try:
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            c = Conn(server.cql, tls=context)
            check(c.sock.version() is not None, True, "TLS")
            check(decoded(c.query("SELECT key FROM system.local")), [("local",)], "a query over TLS")
            c.close()
            c = Conn(server.cql, startup=False)
            op, data = c.request(STARTUP, string_map({"CQL_VERSION": "3.4.5"}))
            if require:
                check((op, Reader(data).int()), (ERROR, 0x000A), "--require-tls refuses the clear")
            else:
                check(op, READY, "the clear, beside TLS")
            c.close()
        finally:
            server.stop()


# ---- the same statements through the wire and the module --------------------

def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def normal(v):
    """A value as both sides can show it."""
    if v is None:
        return None
    if isinstance(v, (list, tuple)):
        return [normal(x) for x in v]
    if isinstance(v, (set, frozenset)):
        return sorted(normal(x) for x in v)
    if isinstance(v, dict):
        return sorted((str(k), normal(x)) for k, x in v.items())
    if isinstance(v, decimal.Decimal):
        return str(v.normalize()) if v else "0"
    if isinstance(v, uuid.UUID):
        return str(v)
    if isinstance(v, float):
        return repr(v)
    return v


def differential(port, module_path, rng, steps):
    module = load(module_path)
    db = module.connect(memory_limit=1 << 30)
    db.execute("SET language = cql")
    c = Conn(port)
    c.query("CREATE KEYSPACE diff WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    db.execute("CREATE KEYSPACE diff WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    c.query("USE diff")
    db.execute("USE diff")
    ddl = ("CREATE TABLE d (p int, c int, t text, n bigint, x double, s set<int>, m map<text, int>, l list<text>, "
           "PRIMARY KEY (p, c)) WITH CLUSTERING ORDER BY (c DESC)")
    c.query(ddl)
    db.execute(ddl)
    statements = 0
    for step in range(steps):
        p, k = rng.randint(0, 4), rng.randint(0, 9)
        choice = rng.random()
        if choice < 0.3:
            cql = "INSERT INTO d (p, c, t, n, x) VALUES (%d, %d, '%s', %d, %r)" % (
                p, k, random_text(rng, 3).replace("'", "''"), rng.randint(-10 ** 12, 10 ** 12), rng.uniform(-9, 9))
        elif choice < 0.45:
            cql = "UPDATE d SET s = s + {%d, %d}, m['%s'] = %d WHERE p = %d AND c = %d" % (
                rng.randint(0, 9), rng.randint(0, 9), rng.choice("abc"), rng.randint(0, 99), p, k)
        elif choice < 0.55:
            cql = "UPDATE d SET l = l + ['%s'], n = %d WHERE p = %d AND c = %d" % (
                rng.choice("xyz"), rng.randint(0, 9), p, k)
        elif choice < 0.65:
            cql = "DELETE FROM d WHERE p = %d AND c = %d" % (p, k)
        elif choice < 0.7:
            cql = "DELETE s FROM d WHERE p = %d AND c = %d" % (p, k)
        elif choice < 0.85:
            cql = "SELECT * FROM d WHERE p = %d" % p
        elif choice < 0.95:
            cql = "SELECT p, c, t, s, m FROM d WHERE p = %d AND c >= %d" % (p, k)
        else:
            cql = "SELECT * FROM d"
        try:
            want = db.execute(cql)
            want_error = None
        except Exception as e:
            want, want_error = None, e
        options = None
        try:
            got = c.query(cql, page_size=rng.choice([None, 1, 3, 100]))
            if got[0] == "rows":
                options = [col[3] for col in got[1]["columns"]]
                rows = decoded(got)
                state = got[1]["state"]
                while state:
                    assert len(rows) <= 1000, "rows past the result's"
                    more = c.query(cql, page_size=rng.choice([1, 3, 100]), state=state)
                    rows += decoded(more)
                    state = more[1]["state"]
                got = rows
            else:
                got = []
            got_error = None
        except Error as e:
            got, got_error = None, e
        check(got_error is None, want_error is None, (cql, got_error, want_error))
        if want_error is None:
            # The module gives a map as the JSON object CQL keeps it as.
            want = [[json.loads(v) if options and o[0] == 0x21 and isinstance(v, str) else v
                     for v, o in zip(r, options or [None] * len(r))] for r in want or []]
            check([normal(list(r)) for r in got], [normal(list(r)) for r in want], cql)
        statements += 1
    c.close()
    return statements


def driver_compressed(port, auth=None):
    """The driver with each compression it has, its codec counted: frames
    go out packed and come back packed."""
    try:
        from cassandra.cluster import Cluster
        from cassandra.auth import PlainTextAuthProvider
        import cassandra.connection as connection
    except ImportError:
        return
    for codec in ("lz4", "snappy"):
        if codec not in connection.locally_supported_compressions:
            print("cqlwire: the driver has no %s, skipped" % codec)
            continue
        packs, unpacks = [0], [0]
        pack, unpack = connection.locally_supported_compressions[codec]

        def counted_pack(b, pack=pack, packs=packs):
            packs[0] += 1
            return pack(b)

        def counted_unpack(b, unpack=unpack, unpacks=unpacks):
            unpacks[0] += 1
            return unpack(b)
        connection.locally_supported_compressions[codec] = (counted_pack, counted_unpack)
        provider = PlainTextAuthProvider(username=auth[0], password=auth[1]) if auth else None
        cluster = Cluster(["127.0.0.1"], port=port, connect_timeout=10, control_connection_timeout=10,
                          compression=codec, auth_provider=provider)
        try:
            session = cluster.connect()
            session.execute("CREATE KEYSPACE IF NOT EXISTS drvz WITH replication = "
                            "{'class': 'SimpleStrategy', 'replication_factor': 1}")
            session.set_keyspace("drvz")
            session.execute("CREATE TABLE IF NOT EXISTS notes (k int PRIMARY KEY, body text)")
            insert = session.prepare("INSERT INTO notes (k, body) VALUES (?, ?)")
            bodies = {k: ("note %d " % k) * (50 + k) for k in range(120)}
            for k, body in bodies.items():
                session.execute(insert, (k, body))
            from cassandra.query import SimpleStatement
            got = {r.k: r.body for r in session.execute(SimpleStatement("SELECT k, body FROM notes", fetch_size=17))}
            check(got, bodies, "rows through %s, paged" % codec)
            session.execute("DROP KEYSPACE drvz")
            check((packs[0] > 100, unpacks[0] > 100), (True, True), ("frames packed both ways", codec, packs, unpacks))
        finally:
            cluster.shutdown()
            connection.locally_supported_compressions[codec] = (pack, unpack)


def driver(port, auth=None):
    try:
        from cassandra.cluster import Cluster
        from cassandra.query import SimpleStatement, BatchStatement
    except ImportError:
        print("cqlwire: no cassandra-driver, the DataStax driver skipped")
        return
    if auth:
        driver_compressed(port, auth)
        return
    cluster = Cluster(["127.0.0.1"], port=port, connect_timeout=10, control_connection_timeout=10)
    try:
        session = cluster.connect()
        check(cluster.protocol_version, 4, "the driver settles on version 4")
        session.execute("CREATE KEYSPACE IF NOT EXISTS drv WITH replication = "
                        "{'class': 'SimpleStrategy', 'replication_factor': 1}")
        session.set_keyspace("drv")
        session.execute("CREATE TABLE IF NOT EXISTS users (id uuid PRIMARY KEY, name text, born date, "
                        "tags set<text>, score decimal)")
        session.execute("CREATE TABLE IF NOT EXISTS feed (k int, at timeuuid, v text, PRIMARY KEY (k, at)) "
                        "WITH CLUSTERING ORDER BY (at DESC)")
        table = cluster.metadata.keyspaces["drv"].tables["feed"]
        check(([c.name for c in table.partition_key], [c.name for c in table.clustering_key]), (["k"], ["at"]),
              "the driver's table metadata")
        check(table.clustering_key[0].cql_type, "timeuuid", "a clustering column's type")
        check("CLUSTERING ORDER BY (at DESC)" in table.export_as_string(), True, "its clustering order")
        insert = session.prepare("INSERT INTO users (id, name, born, tags, score) VALUES (?, ?, ?, ?, ?)")
        ids = [uuid.uuid4() for _ in range(25)]
        for i, uid in enumerate(ids):
            session.execute(insert, {"id": uid, "name": "n%d" % i, "born": datetime.date(1990, 1, 1 + i % 28),
                                     "tags": {"a", "b%d" % i}, "score": decimal.Decimal("%d.25" % i)})
        rows = list(session.execute(SimpleStatement("SELECT * FROM users", fetch_size=4)))
        check(sorted(r.id for r in rows), sorted(ids), "paged by the driver")
        session.execute("UPDATE users USING TIMESTAMP 5 SET tags = tags + {'c'} WHERE id = %s", (ids[0],))
        session.execute("UPDATE users USING TTL 600 SET tags = {'x', 'y'} WHERE id = %s", (ids[1],))
        row = session.execute("SELECT writetime(tags), maxwritetime(tags), minwritetime(tags) FROM users "
                              "WHERE id = %s", (ids[0],)).one()
        check((len(row[0]), row[0][2], row[1] == max(row[0]), row[2]), (3, 5, True, 5),
              ("the driver reads the elements' times", row))
        row = session.execute("SELECT ttl(tags) FROM users WHERE id = %s", (ids[1],)).one()
        check(all(590 <= t <= 600 for t in row[0]), True, ("and their TTLs", row))
        row = session.execute("SELECT * FROM users WHERE id = %s", (ids[3],)).one()
        check((row.name, row.score, sorted(row.tags)), ("n3", decimal.Decimal("3.25"), ["a", "b3"]), "a row")
        batch = BatchStatement()
        for i in range(5):
            batch.add(SimpleStatement("INSERT INTO feed (k, at, v) VALUES (%s, now(), %s)"), (1, "v%d" % i))
        session.execute(batch)
        feed = [r.v for r in session.execute("SELECT v FROM feed WHERE k = 1")]
        check(feed, ["v4", "v3", "v2", "v1", "v0"], "newest first")
        # A BEGIN BATCH text prepared with markers: its parameters, in order.
        texts = session.prepare("BEGIN BATCH INSERT INTO feed (k, at, v) VALUES (?, now(), ?); "
                                "INSERT INTO feed (k, at, v) VALUES (?, now(), ?) APPLY BATCH")
        session.execute(texts, (2, "x", 2, "y"))
        check(sorted(r.v for r in session.execute("SELECT v FROM feed WHERE k = 2")), ["x", "y"],
              "a prepared batch text")
        # Every type the driver binds and reads back, prepared and by name.
        session.execute("CREATE TABLE IF NOT EXISTS kinds (id int PRIMARY KEY, b boolean, i bigint, d double, "
                        "t timestamp, bl blob, l list<int>, m map<text, int>, s smallint, ti tinyint, "
                        "u timeuuid, a ascii, vi varint, f float, ip inet)")
        put = session.prepare("INSERT INTO kinds (id, b, i, d, t, bl, l, m, s, ti, u, a, vi, f, ip) "
                              "VALUES (:id, :b, :i, :d, :t, :bl, :l, :m, :s, :ti, :u, :a, :vi, :f, :ip)")
        stamp = datetime.datetime(2026, 12, 19, 12, 30, 15, 250000)
        moment = uuid.uuid1()
        values = {"id": 1, "b": True, "i": -2 ** 62, "d": 2.5, "t": stamp, "bl": b"\x00\xffraw",
                  "l": [3, 1, 2], "m": {"x": 1, "y": -2}, "s": -300, "ti": 7, "u": moment, "a": "plain",
                  "vi": 10 ** 30, "f": 1.5, "ip": "192.168.0.1"}
        session.execute(put, values)
        row = session.execute("SELECT * FROM kinds WHERE id = 1").one()
        check((row.b, row.i, row.d, row.t, row.bl, row.l, dict(row.m), row.s, row.ti, row.u, row.a, row.vi,
               row.f, row.ip),
              (True, -2 ** 62, 2.5, stamp, b"\x00\xffraw", [3, 1, 2], {"x": 1, "y": -2}, -300, 7, moment,
               "plain", 10 ** 30, 1.5, "192.168.0.1"), "every type, read back")
        # Conditional writes answer [applied]; asynchronous calls; a page resumed by its state.
        first = session.execute("INSERT INTO kinds (id, a) VALUES (2, 'once') IF NOT EXISTS").one()
        again = session.execute("INSERT INTO kinds (id, a) VALUES (2, 'twice') IF NOT EXISTS").one()
        check((first[0], again[0]), (True, False), "IF NOT EXISTS applied once")
        future = session.execute_async("SELECT a FROM kinds WHERE id = 2")
        check(future.result().one().a, "once", "an asynchronous query")
        statement = SimpleStatement("SELECT id FROM users", fetch_size=10)
        page = session.execute(statement)
        seen = [r.id for r in page.current_rows]
        rest = session.execute(statement, paging_state=page.paging_state)
        seen += [r.id for r in rest]
        check(sorted(seen), sorted(ids), "a page resumed from its paging state")
        # Tuples and user types: the driver's own classes, a registered one,
        # its schema metadata and what it exports.
        session.execute("CREATE TYPE IF NOT EXISTS address (street text, city text, zip int)")
        session.execute("CREATE TABLE IF NOT EXISTS places (id int PRIMARY KEY, home frozen<address>, "
                        "work address, at tuple<double, double>, past list<frozen<address>>)")
        place = session.prepare("INSERT INTO places (id, home, work, at, past) VALUES (?, ?, ?, ?, ?)")
        session.execute(place, (1, ("Main", "Rome", 100), (None, "Milan", None), (41.9, 12.5),
                                [("Old", None, 7)]))
        row = session.execute("SELECT * FROM places WHERE id = 1").one()
        check((tuple(row.home), (row.work.city, row.work.zip), row.at, [tuple(x) for x in row.past]),
              (("Main", "Rome", 100), ("Milan", None), (41.9, 12.5), [("Old", None, 7)]), "user types, read back")
        session.execute("UPDATE places SET work.zip = 20100 WHERE id = 1")
        check(session.execute("SELECT work.zip FROM places WHERE id = 1").one()[0], 20100, "a field updated")
        meta = cluster.metadata.keyspaces["drv"]
        check((meta.user_types["address"].field_names, meta.user_types["address"].field_types),
              (["street", "city", "zip"], ["text", "text", "int"]), "the driver's user type metadata")
        check(meta.tables["places"].columns["home"].cql_type, "frozen<address>", "a frozen user type column")
        check("CREATE TYPE drv.address" in meta.export_as_string(), True, "exported with the keyspace")

        class Address(object):
            def __init__(self, street=None, city=None, zip=None):
                self.street, self.city, self.zip = street, city, zip

        cluster.register_user_type("drv", "address", Address)
        session.execute(place, (2, Address("Via", "Turin", 10121), None, None, None))
        home = session.execute("SELECT home FROM places WHERE id = 2").one().home
        check((type(home).__name__, home.street, home.city, home.zip), ("Address", "Via", "Turin", 10121),
              "a registered class, both ways")
        # Static columns: the driver's metadata, and a partition's static
        # column read with its rows.
        session.execute("CREATE TABLE IF NOT EXISTS games (league int, round int, season text static, "
                        "home text, PRIMARY KEY (league, round))")
        game = session.prepare("INSERT INTO games (league, season, round, home) VALUES (?, ?, ?, ?)")
        session.execute(game, (1, "2026", 1, "Rome"))
        session.execute(game, (1, "2027", 2, "Turin"))
        check([tuple(r) for r in session.execute("SELECT round, season, home FROM games WHERE league = 1")],
              [(1, "2027", "Rome"), (2, "2027", "Turin")], "a static column through the driver")
        games = cluster.metadata.keyspaces["drv"].tables["games"]
        check((games.columns["season"].is_static, games.columns["home"].is_static), (True, False),
              "the driver sees a static column")
        check("season text static" in games.export_as_string(), True, "exported as static")
        # Materialized views and indexes of elements: queried through the
        # driver, and in its schema metadata.
        session.execute("CREATE TABLE IF NOT EXISTS people (id int PRIMARY KEY, email text, tags set<text>, "
                        "attrs map<text, int>)")
        session.execute("CREATE MATERIALIZED VIEW IF NOT EXISTS people_by_email AS SELECT * FROM people "
                        "WHERE email IS NOT NULL AND id IS NOT NULL PRIMARY KEY (email, id)")
        session.execute("CREATE INDEX IF NOT EXISTS ON people (tags)")
        session.execute("CREATE INDEX IF NOT EXISTS ON people (tags)")
        session.execute("CREATE INDEX IF NOT EXISTS ON people (keys(attrs))")
        put_person = session.prepare("INSERT INTO people (id, email, tags, attrs) VALUES (?, ?, ?, ?)")
        for i in range(10):
            session.execute(put_person, (i, "p%d@x" % (i % 3), {"t%d" % (i % 2), "all"}, {"k%d" % i: i}))
        by_email = session.prepare("SELECT id FROM people_by_email WHERE email = ?")
        check(sorted(r.id for r in session.execute(by_email, ("p1@x",))), [1, 4, 7], "a view through the driver")
        session.execute("UPDATE people SET email = 'p1@x' WHERE id = 0")
        check(sorted(r.id for r in session.execute(by_email, ("p1@x",))), [0, 1, 4, 7], "the view kept by a write")
        tagged = session.prepare("SELECT id FROM people WHERE tags CONTAINS ?")
        check(sorted(r.id for r in session.execute(tagged, ("t1",))), [1, 3, 5, 7, 9], "CONTAINS by an index")
        keyed = session.prepare("SELECT id FROM people WHERE attrs CONTAINS KEY ?")
        check([r.id for r in session.execute(keyed, ("k4",))], [4], "CONTAINS KEY by an index")
        cluster.refresh_schema_metadata()
        meta = cluster.metadata.keyspaces["drv"]
        view = meta.views["people_by_email"]
        check((view.base_table_name, [c.name for c in view.partition_key], [c.name for c in view.clustering_key],
               view.include_all_columns, view.where_clause),
              ("people", ["email"], ["id"], True, "email IS NOT NULL AND id IS NOT NULL"), "the driver's view")
        check("people_by_email" in meta.tables["people"].views, True, "the table knows its view")
        targets = {i.name: i.index_options["target"] for i in meta.tables["people"].indexes.values()}
        check(targets, {"people_tags_idx": "values(tags)", "people_attrs_idx": "keys(attrs)"}, "its indexes")
        check("CREATE MATERIALIZED VIEW drv.people_by_email" in meta.export_as_string(), True, "a view exported")
        try:
            session.execute("INSERT INTO people_by_email (email, id) VALUES ('z', 1)")
            check(True, False, "a write to a view")
        except Exception as e:
            check("directly modify" in str(e), True, ("a write to a view refused", str(e)))
        session.execute("DROP MATERIALIZED VIEW people_by_email")
        cluster.refresh_schema_metadata()
        check("people_by_email" in cluster.metadata.keyspaces["drv"].views, False, "a dropped view")
        # JSON both ways, a prepared INSERT JSON and fromJson() bound.
        session.execute("CREATE TABLE IF NOT EXISTS docs (id int PRIMARY KEY, tags set<text>, at timestamp, "
                        "n decimal, m map<int, text>)")
        put_json = session.prepare("INSERT INTO docs JSON ?")
        check([c.name for c in put_json.column_metadata], ["[json]"], "the driver sees INSERT JSON's marker")
        session.execute(put_json, ['{"id": 1, "tags": ["b", "a"], "at": 1700000000123, "n": "1.50", '
                                   '"m": {"2": "two", "1": "one"}}'])
        row = session.execute("SELECT JSON * FROM docs WHERE id = 1").one()
        check(json.loads(row[0]), {"id": 1, "at": "2023-11-14 22:13:20.123Z", "m": {"1": "one", "2": "two"},
                                   "n": 1.5, "tags": ["a", "b"]}, "SELECT JSON through the driver")
        session.execute(session.prepare("UPDATE docs SET tags = fromJson(?) WHERE id = ?"), ['["z"]', 1])
        row = session.execute("SELECT id, toJson(tags) AS t FROM docs WHERE id = 1").one()
        check((row.id, row.t), (1, '["z"]'), "fromJson bound, toJson read")
        session.execute(put_json, ['{"id": 1}'])
        check(session.execute("SELECT tags, at FROM docs WHERE id = 1").one(), (None, None), "DEFAULT NULL")
        # The driver's client timestamps are its writes' times: the later
        # wins, a statement's USING TIMESTAMP over the driver's; a batch's.
        session.execute("CREATE TABLE IF NOT EXISTS stamped (k int PRIMARY KEY, v text)")
        generator = cluster.timestamp_generator
        try:
            for stamp, value in ((2000, "first"), (1500, "older"), (2500, "later")):
                cluster.timestamp_generator = lambda stamp=stamp: stamp
                session.execute("INSERT INTO stamped (k, v) VALUES (1, %s) USING TTL 600", (value,))
            row = session.execute("SELECT v, writetime(v), ttl(v) FROM stamped WHERE k = 1").one()
            check((row[0], row[1], 590 <= row[2] <= 600), ("later", 2500, True), "client timestamps")
            cluster.timestamp_generator = lambda: 9000
            session.execute("UPDATE stamped USING TIMESTAMP 3000 SET v = 'own' WHERE k = 1")
            check(tuple(session.execute("SELECT v, writetime(v) FROM stamped WHERE k = 1").one()), ("own", 3000),
                  "a statement's own timestamp first")
            cluster.timestamp_generator = lambda: 4000
            stamped = BatchStatement()
            stamped.add(SimpleStatement("UPDATE stamped SET v = %s WHERE k = 1"), ("batched",))
            stamped.add(SimpleStatement("INSERT INTO stamped (k, v) VALUES (2, %s)"), ("two",))
            session.execute(stamped)
            check(sorted(tuple(r) for r in session.execute("SELECT k, writetime(v) FROM stamped")),
                  [(1, 4000), (2, 4000)], "a batch's timestamp")
        finally:
            cluster.timestamp_generator = generator
        prepared_ttl = session.prepare("INSERT INTO stamped (k, v) VALUES (?, ?) USING TTL ? AND TIMESTAMP ?")
        check([c.name for c in prepared_ttl.column_metadata], ["k", "v", "[ttl]", "[timestamp]"],
              "USING's markers, as Cassandra names them")
        session.execute(prepared_ttl, (3, "t", 100, 5))
        row = session.execute("SELECT writetime(v), ttl(v) FROM stamped WHERE k = 3").one()
        check((row[0], 90 <= row[1] <= 100), (5, True), "USING's markers bound")
        # Durations and vectors as the driver binds and reads them; ANN by
        # markers; the vector index in the driver's metadata.
        from cassandra.util import Duration
        session.execute("CREATE TABLE IF NOT EXISTS emb (id int PRIMARY KEY, took duration, v vector<float, 3>, "
                        "w vector<double, 2>, at timestamp)")
        session.execute("CREATE CUSTOM INDEX IF NOT EXISTS ON emb (v) USING 'StorageAttachedIndex' "
                        "WITH OPTIONS = {'similarity_function': 'dot_product'}")
        put = session.prepare("INSERT INTO emb (id, took, v, w, at) VALUES (?, ?, ?, ?, ?)")
        vectors = {1: [0.5, 0.25, 0.0], 2: [1.0, 0.0, 0.0], 3: [0.0, 0.0, 1.0]}
        for k, v in vectors.items():
            session.execute(put, (k, Duration(k, 2 * k, 10 ** 9 * k) if k != 3 else Duration(0, 0, -5), v,
                                  [k / 3, -k * 1e10], datetime.datetime(2026, 1, 31)))
        rows = {r.id: r for r in session.execute("SELECT id, took, v, w FROM emb")}
        check({k: (r.took, r.v, r.w) for k, r in rows.items()},
              {k: (Duration(k, 2 * k, 10 ** 9 * k) if k != 3 else Duration(0, 0, -5), vectors[k], [k / 3, -k * 1e10])
               for k in vectors}, "durations and vectors through the driver")
        ann = session.prepare("SELECT id, similarity_dot_product(v, ?) AS s FROM emb ORDER BY v ANN OF ? LIMIT 2")
        check([tuple(r) for r in session.execute(ann, ([1.0, 0.0, 0.0], [1.0, 0.0, 0.0]))], [(2, 1.0), (1, 0.75)],
              "ANN through the driver")
        moved = session.execute("SELECT at + 1mo, at - 1d FROM emb WHERE id = 1")
        check((moved.column_names, tuple(moved.one())),
              (["at + 1mo", "at - 1d"], (datetime.datetime(2026, 2, 28), datetime.datetime(2026, 1, 30))),
              "a timestamp moved by durations")
        from cassandra.util import Date
        session.execute("CREATE TABLE IF NOT EXISTS mixed (id int PRIMARY KEY, t vector<text, 2>, i vector<int, 3>, "
                        "d vector<date, 1>)")
        session.execute(session.prepare("INSERT INTO mixed (id, t, i, d) VALUES (?, ?, ?, ?)"),
                        (1, ["a", "bé"], [1, -2, 3], [Date(20000)]))
        check(tuple(session.execute("SELECT t, i, d FROM mixed WHERE id = 1").one()),
              (["a", "bé"], [1, -2, 3], [Date(20000)]), "vectors of other scalars through the driver")
        cluster.refresh_schema_metadata()
        table = cluster.metadata.keyspaces["drv"].tables["emb"]
        check((table.columns["took"].cql_type, table.columns["v"].cql_type), ("duration", "vector<float, 3>"),
              "the driver's types")
        index = table.indexes["emb_v_idx"]
        check((index.kind, dict(index.index_options)),
              ("CUSTOM", {"class_name": "org.apache.cassandra.index.sai.StorageAttachedIndex",
                          "similarity_function": "dot_product", "target": "v"}), "a vector index's metadata")
        check("CREATE CUSTOM INDEX emb_v_idx ON drv.emb (v) USING 'org.apache.cassandra.index.sai."
              "StorageAttachedIndex' WITH OPTIONS = {'similarity_function': 'dot_product'};" in
              table.export_as_string(), True, "the driver writes the vector index")
        # Functions and aggregates: in the driver's metadata as its schema
        # changes refresh it, and a failure as its FunctionFailure.
        from cassandra import FunctionFailure
        session.execute("CREATE FUNCTION plus(s bigint, v int) RETURNS NULL ON NULL INPUT RETURNS bigint "
                        "LANGUAGE java AS 'return s + v;'")
        session.execute("CREATE AGGREGATE total(int) SFUNC plus STYPE bigint INITCOND 0")
        session.execute("CREATE FUNCTION fails(v int) CALLED ON NULL INPUT RETURNS int LANGUAGE java "
                        "AS 'throw new ArithmeticException(\"no \" + v);'")
        meta = cluster.metadata.keyspaces["drv"]
        for _ in range(100):
            if "total(int)" in meta.aggregates and "fails(int)" in meta.functions:
                break
            time.sleep(0.05)
        check((sorted(meta.functions), sorted(meta.aggregates)), (["fails(int)", "plus(bigint,int)"], ["total(int)"]),
              "the driver's functions and aggregates")
        check(meta.functions["plus(bigint,int)"].as_cql_query(),
              "CREATE FUNCTION drv.plus(s bigint, v int) RETURNS NULL ON NULL INPUT RETURNS bigint LANGUAGE java "
              "AS $$return s + v;$$", "the driver writes the function")
        check(meta.aggregates["total(int)"].as_cql_query(),
              "CREATE AGGREGATE drv.total(int) SFUNC plus STYPE bigint INITCOND 0", "and the aggregate")
        session.execute("CREATE TABLE IF NOT EXISTS amounts (k int, c int, v int, PRIMARY KEY (k, c))")
        add = session.prepare("INSERT INTO amounts (k, c, v) VALUES (?, ?, ?)")
        for c in range(6):
            session.execute(add, (c % 2, c, c * 7))
        totals = session.prepare("SELECT k, total(v) AS sum, plus(5, ?) FROM amounts WHERE k = ?")
        check([tuple(r) for r in session.execute(totals, (3, 1))], [(1, 63, 8)], "a prepared aggregate and function")
        try:
            session.execute("SELECT fails(v) FROM amounts WHERE k = 0 AND c = 2")
            check(True, False, "a FunctionFailure")
        except FunctionFailure as e:
            check((e.keyspace, e.function, e.arg_types), ("drv", "fails", ["int"]), "the driver's FunctionFailure")
        session.execute("DROP AGGREGATE total")
        for _ in range(100):
            if "total(int)" not in meta.aggregates:
                break
            time.sleep(0.05)
        check(sorted(cluster.metadata.keyspaces["drv"].aggregates), [], "a dropped aggregate leaves the metadata")
        # Errors arrive as the driver's exceptions.
        from cassandra import InvalidRequest
        try:
            session.execute("SELECT * FROM missing_table")
            check(True, False, "an error for a missing table")
        except InvalidRequest:
            check(True, True, "InvalidRequest for a missing table")
        session.execute("DROP KEYSPACE drv")
        check("drv" in cluster.metadata.keyspaces, False, "the dropped keyspace leaves the driver's metadata")
    finally:
        cluster.shutdown()


def cqlsh(port):
    """cqlsh, Cassandra's shell, when it is installed: a script of DDL,
    writes, reads, DESCRIBE and its own commands, read as its output."""
    import shutil as which
    program = which.which("cqlsh")
    if not program:
        print("cqlwire: no cqlsh, the shell's checks skipped")
        return
    script = tempfile.NamedTemporaryFile("w", suffix=".cql", delete=False)
    script.write("""CREATE KEYSPACE shell WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};
USE shell;
CREATE TABLE items (id int PRIMARY KEY, name text, tags set<text>, qty bigint);
INSERT INTO items (id, name, tags, qty) VALUES (1, 'bolt', {'metal'}, 40);
INSERT INTO items (id, name, tags, qty) VALUES (2, 'nut', {'metal', 'small'}, 7);
SELECT * FROM items;
CREATE INDEX ON items (tags);
CREATE MATERIALIZED VIEW items_by_name AS SELECT name, qty FROM items WHERE name IS NOT NULL AND id IS NOT NULL
    PRIMARY KEY (name, id);
SELECT id, qty FROM items_by_name WHERE name = 'nut';
SELECT id FROM items WHERE tags CONTAINS 'small';
DESCRIBE TABLE items;
DESCRIBE KEYSPACES;
EXPAND ON;
SELECT name FROM items WHERE id = 2;
EXPAND OFF;
PAGING 1;
SELECT id FROM items;
PAGING OFF;
CREATE TABLE vec (id int PRIMARY KEY, took duration, emb vector<float, 3>);
INSERT INTO vec (id, took, emb) VALUES (1, 1h30m, [0.5, 1, -2]);
INSERT INTO vec (id, took, emb) VALUES (2, -P2W, [1, 1, 1]);
SELECT * FROM vec;
CREATE CUSTOM INDEX ON vec (emb) USING 'StorageAttachedIndex';
SELECT id, similarity_cosine(emb, [1, 1, 1]) FROM vec ORDER BY emb ANN OF [1, 1, 1] LIMIT 1;
DESCRIBE TABLE vec;
DROP KEYSPACE shell;
""")
    script.close()
    try:
        done = subprocess.run([program, "127.0.0.1", str(port), "-f", script.name], capture_output=True,
                              text=True, timeout=60)
    finally:
        os.unlink(script.name)
    out = done.stdout
    check(done.returncode, 0, ("cqlsh exits cleanly", done.stderr[-2000:]))
    for piece in (" id | name | qty | tags", "  1 | bolt |  40 |          {'metal'}",
                  "  2 |  nut |   7 | {'metal', 'small'}", "(2 rows)", "CREATE TABLE shell.items (",
                  "    id int PRIMARY KEY,", "    tags set<text>", "shell", "@ Row 1", " name | nut",
                  "Page size: 1", "CREATE INDEX items_tags_idx ON shell.items (values(tags));",
                  "CREATE MATERIALIZED VIEW shell.items_by_name AS", "    PRIMARY KEY (name, id)", " id | qty",
                  "  2 |   7", " id | emb          | took", "  1 | [0.5, 1, -2] | 1h30m", "  2 |    [1, 1, 1] |  -14d",
                  " id | system.similarity_cosine(emb, [1, 1, 1])", "    emb vector<float, 3>,",
                  "CREATE CUSTOM INDEX vec_emb_idx ON shell.vec (emb) USING "
                  "'org.apache.cassandra.index.sai.StorageAttachedIndex';"):
        check(piece in out, True, ("cqlsh printed", piece, out[-3000:]))


def main():
    program = os.path.abspath(sys.argv[1])
    module = os.path.abspath(sys.argv[2])
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    steps = int(sys.argv[4]) if len(sys.argv) > 4 else 300
    rng = random.Random(seed)
    root = tempfile.mkdtemp(prefix="dsadb-cqlwire-")
    try:
        server = Server(program, os.path.join(root, "live"))
        try:
            handshake(server.cql)
            schema_changes(server.cql)
            system_tables(server.cql)
            describe(server.cql)
            types_round_trip(server.cql, rng)
            composites(server.cql, rng)
            statics(server.cql, rng)
            elements(server.cql, rng)
            durations_and_vectors(server.cql, rng)
            operators_and_functions(server.cql)
            functions(server.cql)
            paging(server.cql, rng)
            named_values_and_batches(server.cql)
            lock_wait(server.cql)
            compression(server.cql, rng)
            statements = differential(server.cql, module, rng, steps)
            driver(server.cql)
            driver_compressed(server.cql)
            cqlsh(server.cql)
        finally:
            server.stop()
        passwords(program, root)
        tls(program, root)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("CQL's native protocol: %d checks (%d statements beside the module)" % (CHECKS[0], statements))


if __name__ == "__main__":
    main()
