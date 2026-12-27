/* CQL's native protocol (version 4) on --cql-port, included by server.c:
 * Cassandra's drivers connect, and their statements run as CQL (cql.c) in
 * a session of the connection's own, in the same rounds as the PostgreSQL
 * connections: they wait for the same row locks, hold the same replies
 * for synchronous standbys, and show in pg_stat_activity. A statement
 * commits on its own, as in Cassandra; a BATCH runs in one transaction.
 *
 *   OPTIONS, STARTUP, AUTH_RESPONSE, REGISTER     SUPPORTED, READY, AUTHENTICATE, AUTH_SUCCESS
 *   QUERY, PREPARE, EXECUTE, BATCH                RESULT: Void, Rows, Set_keyspace, Prepared, Schema_change
 *
 * Values travel in Cassandra's binary forms, typed by the CQL types cql.c
 * gives each bind marker and result column (db_cql_info), and markers
 * have the names Cassandra gives them, for drivers that bind by name.
 * system.local, system.peers and system_schema are cql.c's too, so a
 * driver finds its one node, the ring and the schema as it would on
 * Cassandra. Rows come in pages of the size a driver asks for: the rest
 * of a result waits on the connection, and a paging state another
 * connection brings runs the statement again from where it stopped.
 *
 * Passwords: with --auth other than trust, PasswordAuthenticator checks
 * the user's password as PostgreSQL's connections would. TLS: a
 * connection whose first byte starts a TLS handshake gets one, with the
 * server's --tls-cert (Cassandra's optional client encryption);
 * --require-tls refuses the others. Compression: STARTUP may ask for
 * lz4 or snappy (compress.c); frames past READY or AUTH_SUCCESS go out
 * compressed, and frames in are read compressed or not, by their flag.
 * Not here: events, protocol versions other than 4. */

#define CQL_VERSION 4
#define CQL_MAX_FRAME (256UL * 1024UL * 1024UL)
#define CQL_MAX_PAGED 8             /* Results a connection pages through at once. */

enum {
    CQLOP_ERROR = 0x00, CQLOP_STARTUP = 0x01, CQLOP_READY = 0x02, CQLOP_AUTHENTICATE = 0x03,
    CQLOP_OPTIONS = 0x05, CQLOP_SUPPORTED = 0x06, CQLOP_QUERY = 0x07, CQLOP_RESULT = 0x08,
    CQLOP_PREPARE = 0x09, CQLOP_EXECUTE = 0x0A, CQLOP_REGISTER = 0x0B, CQLOP_BATCH = 0x0D,
    CQLOP_AUTH_RESPONSE = 0x0F, CQLOP_AUTH_SUCCESS = 0x10
};

/* Error codes. */
#define CQLE_SERVER 0x0000
#define CQLE_PROTOCOL 0x000A
#define CQLE_CREDENTIALS 0x0100
#define CQLE_OVERLOADED 0x1001
#define CQLE_SYNTAX 0x2000
#define CQLE_UNAUTHORIZED 0x2100
#define CQLE_INVALID 0x2200
#define CQLE_ALREADY 0x2400
#define CQLE_FUNCTION_FAILURE 0x1400
#define CQLE_UNPREPARED 0x2500

typedef struct cql_prepared {
    struct cql_prepared *next;
    unsigned char id[16];
    char *text;
    db_stmt_t *stmt;
} cql_prepared_t;

/* A result being paged through: its metadata after the flags and the
 * column count, its rows encoded (those past the first base of the
 * statement's), each one's start, the next to send. */
typedef struct cql_pages {
    struct cql_pages *next;
    unsigned long id, digest;
    long columns;
    buffer_t specs;
    buffer_t rows;
    size_t *offsets;
    size_t base, count, at;
} cql_pages_t;

/* A QUERY's or an EXECUTE's parameters past its values, and a digest of
 * the values, for its paging states. */
typedef struct cql_query {
    int skip_metadata;
    long page_size;
    const unsigned char *state;
    long state_size;
    unsigned long values;
    int timestamped;               /* The client's timestamp for its writes, in two halves. */
    unsigned long time_high, time_low;
} cql_query_t;

/* ---- writing ------------------------------------------------------------ */

static void cql_short(buffer_t *b, unsigned v)
{
    put_byte(b, (int)((v >> 8) & 0xFF));
    put_byte(b, (int)(v & 0xFF));
}

static void cql_int(buffer_t *b, long v)
{
    put_int32(b, v);
}

static void cql_string(buffer_t *b, const char *s)
{
    size_t n;
    n = strlen(s);
    if (n > 65535) n = 65535;
    cql_short(b, (unsigned)n);
    put_bytes(b, s, n);
}

static void cql_string_n(buffer_t *b, const char *s, size_t n)
{
    if (n > 65535) n = 65535;
    cql_short(b, (unsigned)n);
    put_bytes(b, s, n);
}

/* A frame on the connection's replies: the header, its body's length set
 * once that is written (cql_end). */
/* Two option values equal but for ASCII case. */
static int cql_same(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return !*a && !*b;
}

static size_t cql_begin(client_t *c, unsigned stream, int opcode)
{
    size_t at;
    at = c->held.used;
    put_byte(&c->held, 0x80 | CQL_VERSION);
    put_byte(&c->held, 0);
    cql_short(&c->held, stream);
    put_byte(&c->held, opcode);
    cql_int(&c->held, 0);
    return at;
}

static void cql_end(client_t *c, size_t at)
{
    if (c->held.failed) return;
    if (c->cql_compressing && c->held.used > at + 9) {
        /* The body, compressed: LZ4's with its size first, or Snappy's. */
        unsigned char *packed;
        size_t n, size;
        n = c->held.used - at - 9;
        size = c->cql_compression == 1 ? 4 + db_lz4_bound(n) : db_snappy_bound(n);
        packed = (unsigned char *)malloc(size);
        if (!packed) {
            c->held.failed = 1;
            return;
        }
        if (c->cql_compression == 1) {
            set_int32(packed, (unsigned long)n);
            size = 4 + db_lz4_compress(c->held.data + at + 9, n, packed + 4);
        } else size = db_snappy_compress(c->held.data + at + 9, n, packed);
        c->held.used = at + 9;
        put_bytes(&c->held, packed, size);
        free(packed);
        if (c->held.failed) return;
        c->held.data[at + 1] |= 0x01;
    }
    set_int32(c->held.data + at + 5, (unsigned long)(c->held.used - at - 9));
}

static void cql_error(client_t *c, unsigned stream, long code, const char *message)
{
    size_t at;
    at = cql_begin(c, stream, CQLOP_ERROR);
    cql_int(&c->held, code);
    cql_string(&c->held, message);
    if (code == CQLE_ALREADY) {
        cql_string(&c->held, "");
        cql_string(&c->held, "");
    }
    if (code == CQLE_FUNCTION_FAILURE) {
        /* "execution of 'ks.name[t1, t2]' failed: ...": the keyspace, the
         * function and its arguments' types. */
        char keyspace[64], function[64], types[16][96];
        const char *p, *dot, *open, *close;
        size_t n, k;
        keyspace[0] = function[0] = '\0';
        n = 0;
        p = message + 14;
        dot = strchr(p, '.');
        open = strchr(p, '[');
        close = open ? strchr(open, ']') : NULL;
        if (dot && open && close && dot < open && (size_t)(dot - p) < sizeof(keyspace) &&
            (size_t)(open - dot - 1) < sizeof(function)) {
            memcpy(keyspace, p, (size_t)(dot - p));
            keyspace[dot - p] = '\0';
            memcpy(function, dot + 1, (size_t)(open - dot - 1));
            function[open - dot - 1] = '\0';
            p = open + 1;
            while (p < close && n < 16) {
                const char *end;
                int depth;
                for (end = p, depth = 0; end < close && (depth || *end != ','); end++)
                    depth += *end == '<' ? 1 : *end == '>' ? -1 : 0;
                k = (size_t)(end - p) < sizeof(types[n]) - 1 ? (size_t)(end - p) : sizeof(types[n]) - 1;
                memcpy(types[n], p, k);
                types[n][k] = '\0';
                n++;
                p = end < close ? end + 1 : close;
                while (*p == ' ') p++;
            }
        }
        cql_string(&c->held, keyspace);
        cql_string(&c->held, function);
        cql_short(&c->held, (unsigned)n);
        for (k = 0; k < n; k++) cql_string(&c->held, types[k]);
    }
    cql_end(c, at);
}

/* An SQLSTATE's error as Cassandra's, on the frame being run's stream:
 * send_error_fields comes here for a CQL connection. */
static void cql_state_error(client_t *c, const char *sqlstate, const char *message)
{
    long code;
    if (!strcmp(sqlstate, "42601")) code = CQLE_SYNTAX;
    else if (!strcmp(sqlstate, "42P07") || !strcmp(sqlstate, "42P06") || !strcmp(sqlstate, "42710"))
        code = CQLE_ALREADY;
    else if (!strcmp(sqlstate, "42501")) code = CQLE_UNAUTHORIZED;
    else if (!strncmp(sqlstate, "28", 2)) code = CQLE_CREDENTIALS;
    else if (!strcmp(sqlstate, "08P01")) code = CQLE_PROTOCOL;
    else if (!strncmp(sqlstate, "53", 2)) code = CQLE_OVERLOADED;
    else if (!strncmp(sqlstate, "38", 2) && message && !strncmp(message, "execution of '", 14))
        code = CQLE_FUNCTION_FAILURE;
    else if (sqlstate[0] == '2' || !strncmp(sqlstate, "42", 2) || !strncmp(sqlstate, "44", 2) ||
             !strncmp(sqlstate, "0A", 2) || !strncmp(sqlstate, "3D", 2) || !strncmp(sqlstate, "3F", 2))
        code = CQLE_INVALID;
    else code = CQLE_SERVER;
    cql_error(c, c->cql_stream, code, message && message[0] ? message : "the statement failed");
}

static void cql_db_error(server_t *s, client_t *c)
{
    const db_error_t *e;
    e = db_last_error(s->db);
    cql_state_error(c, e->sqlstate[0] ? e->sqlstate : "XX000", e->message);
}

/* ---- reading ------------------------------------------------------------ */

typedef struct cql_reader {
    const unsigned char *p;
    size_t n, at;
    int bad;
} cql_reader_t;

static void cql_reader(cql_reader_t *r, const unsigned char *p, size_t n)
{
    r->p = p;
    r->n = n;
    r->at = 0;
    r->bad = 0;
}

static unsigned cql_read_short(cql_reader_t *r)
{
    unsigned v;
    if (r->bad || r->at + 2 > r->n) {
        r->bad = 1;
        return 0;
    }
    v = ((unsigned)r->p[r->at] << 8) | r->p[r->at + 1];
    r->at += 2;
    return v;
}

static long cql_read_int(cql_reader_t *r)
{
    long v;
    if (r->bad || r->at + 4 > r->n) {
        r->bad = 1;
        return 0;
    }
    v = get_int32_signed(r->p + r->at);
    r->at += 4;
    return v;
}

static int cql_read_byte(cql_reader_t *r)
{
    if (r->bad || r->at + 1 > r->n) {
        r->bad = 1;
        return 0;
    }
    return r->p[r->at++];
}

/* A [string] (is_long 0) or [long string], copied with a NUL (malloc). */
static char *cql_read_text(cql_reader_t *r, int is_long)
{
    long n;
    char *s;
    n = is_long ? cql_read_int(r) : (long)cql_read_short(r);
    if (r->bad || n < 0 || (size_t)n > r->n - r->at) {
        r->bad = 1;
        return NULL;
    }
    s = (char *)malloc((size_t)n + 1);
    if (!s) {
        r->bad = 1;
        return NULL;
    }
    memcpy(s, r->p + r->at, (size_t)n);
    s[n] = '\0';
    r->at += (size_t)n;
    return s;
}

/* A [bytes]: its length (-1 null, -2 not set), its bytes at *data. */
static long cql_read_bytes(cql_reader_t *r, const unsigned char **data)
{
    long n;
    n = cql_read_int(r);
    *data = NULL;
    if (r->bad || n < 0) return n;
    if ((size_t)n > r->n - r->at) {
        r->bad = 1;
        return -1;
    }
    *data = r->p + r->at;
    r->at += (size_t)n;
    return n;
}

/* ---- CQL types ---------------------------------------------------------- */

/* Room for a type's line: a user type's spells out its fields. */
#define CQL_TYPE_ROOM 4096

/* The i-th line of db_cql_info's text into out[size] ("" past its end). */
static void cql_line(const char *text, size_t i, char *out, size_t size)
{
    const char *at, *end;
    size_t k;
    out[0] = '\0';
    if (!text) return;
    at = text;
    for (k = 0; k < i; k++) {
        at = strchr(at, '\n');
        if (!at) return;
        at++;
    }
    end = strchr(at, '\n');
    if (!end) end = at + strlen(at);
    if ((size_t)(end - at) >= size) return;
    memcpy(out, at, (size_t)(end - at));
    out[end - at] = '\0';
}

/* A column of no CQL type of its own: its SQL type's. */
static const char *cql_type_of_sql(int type)
{
    if (type >= DB_ARRAY) return "text";
    switch (type) {
    case DB_INTEGER: return "int";
    case DB_BOOLEAN: return "boolean";
    case DB_BIGINT: return "bigint";
    case DB_DECIMAL: return "decimal";
    case DB_DOUBLE: return "double";
    case DB_BINARY: return "blob";
    case DB_DATE: return "date";
    case DB_TIME: case DB_TIME_TZ: return "time";
    case DB_TIMESTAMP: case DB_TIMESTAMP_TZ: return "timestamp";
    default: return "text";
    }
}

static const struct {
    const char *name;
    unsigned id;
} cql_type_ids[] = {
    {"ascii", 0x0001}, {"bigint", 0x0002}, {"blob", 0x0003}, {"boolean", 0x0004}, {"counter", 0x0005},
    {"decimal", 0x0006}, {"double", 0x0007}, {"float", 0x0008}, {"int", 0x0009}, {"timestamp", 0x000B},
    {"uuid", 0x000C}, {"text", 0x000D}, {"varchar", 0x000D}, {"varint", 0x000E}, {"timeuuid", 0x000F},
    {"inet", 0x0010}, {"date", 0x0011}, {"time", 0x0012}, {"smallint", 0x0013}, {"tinyint", 0x0014},
    {"duration", 0x0015}
};

/* A vector's type, vector<float, 3>: its element type (float or double)
 * into element and its dimension; 0 for another type. */
static int cql_vector_type(const char *type, size_t n, char *element, long *dims)
{
    const char *comma;
    size_t k;
    while (n > 8 && !strncmp(type, "frozen<", 7)) {
        type += 7;
        n -= 8;
    }
    if (n < 12 || strncmp(type, "vector<", 7) || type[n - 1] != '>') return 0;
    comma = (const char *)memchr(type, ',', n);
    if (!comma) return 0;
    k = (size_t)(comma - type) - 7;
    if (k == 0 || k > 15) return 0;
    memcpy(element, type + 7, k);
    element[k] = '\0';
    *dims = strtol(comma + 1, NULL, 10);
    return *dims > 0;
}

/* The byte count of a vector's element of the type when it is fixed (no
 * length before it), as Cassandra 5 and its drivers have it; 0 for the
 * types whose elements carry their lengths. */
static int cql_vector_width(const char *element)
{
    if (!strcmp(element, "boolean")) return 1;
    if (!strcmp(element, "int") || !strcmp(element, "float")) return 4;
    if (!strcmp(element, "bigint") || !strcmp(element, "double") || !strcmp(element, "timestamp")) return 8;
    if (!strcmp(element, "uuid") || !strcmp(element, "timeuuid")) return 16;
    return 0;
}

/* Cassandra's class of a scalar type, as a custom type names it. */
static const char *cql_marshal_class(const char *element)
{
    static const char *const classes[][2] = {
        {"ascii", "AsciiType"}, {"bigint", "LongType"}, {"blob", "BytesType"}, {"boolean", "BooleanType"},
        {"date", "SimpleDateType"}, {"decimal", "DecimalType"}, {"double", "DoubleType"},
        {"duration", "DurationType"}, {"float", "FloatType"}, {"inet", "InetAddressType"}, {"int", "Int32Type"},
        {"smallint", "ShortType"}, {"text", "UTF8Type"}, {"time", "TimeType"}, {"timestamp", "TimestampType"},
        {"timeuuid", "TimeUUIDType"}, {"tinyint", "ByteType"}, {"uuid", "UUIDType"}, {"varchar", "UTF8Type"},
        {"varint", "IntegerType"}
    };
    size_t i;
    for (i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
        if (!strcmp(classes[i][0], element)) return classes[i][1];
    return "UTF8Type";
}

/* A type without frozen<>, into bare, and its kind: 'l' list, 's' set,
 * 'm' map (the element, or the key and value, into first and second), 0
 * a scalar. */
static int cql_type_parts(const char *type, char *bare, char *first, char *second)
{
    size_t n;
    const char *open, *comma;
    char inner[96];
    int kind, depth;
    strncpy(bare, type, 95);
    bare[95] = '\0';
    while (!strncmp(bare, "frozen<", 7)) {
        n = strlen(bare);
        if (n < 9) break;
        memmove(bare, bare + 7, n - 8);
        bare[n - 8] = '\0';
    }
    first[0] = second[0] = '\0';
    open = strchr(bare, '<');
    if (!open) return 0;
    n = strlen(open + 1);
    if (!n || open[n] != '>') return 0;
    kind = !strncmp(bare, "list<", 5) ? 'l' : !strncmp(bare, "set<", 4) ? 's' : !strncmp(bare, "map<", 4) ? 'm' : 0;
    memcpy(inner, open + 1, n - 1);
    inner[n - 1] = '\0';
    if (kind != 'm') {
        strcpy(first, inner);
        return kind;
    }
    /* The comma between key and value, outside any <>. */
    for (comma = inner, depth = 0; *comma; comma++) {
        if (*comma == '<') depth++;
        else if (*comma == '>') depth--;
        else if (*comma == ',' && !depth) break;
    }
    if (!*comma) return 0;
    memcpy(first, inner, (size_t)(comma - inner));
    first[comma - inner] = '\0';
    strcpy(second, comma + (comma[1] == ' ' ? 2 : 1));
    return kind;
}

/* A type's [option]: a tuple's elements' and a user type's keyspace, name
 * and fields' (udt<keyspace.name, field type, ...>, as cql.c spells it). */
static void cql_type_option_n(buffer_t *b, const char *type, size_t n, int depth)
{
    db_cql_type_t p;
    size_t i, k;
    char element[16];
    long dims;
    if (cql_vector_type(type, n, element, &dims)) {
        /* A custom type: Cassandra 5's class of vectors. */
        char name[160];
        sprintf(name, "org.apache.cassandra.db.marshal.VectorType(org.apache.cassandra.db.marshal.%s, %ld)",
                cql_marshal_class(element), dims);
        cql_short(b, 0x0000);
        cql_string(b, name);
        return;
    }
    if (depth > 16 || !db_cql_type_parse(type, n, &p)) {
        cql_short(b, 0x000D);
        return;
    }
    switch (p.kind) {
    case 'l': case 's':
        cql_short(b, p.kind == 'l' ? 0x0020 : 0x0022);
        cql_type_option_n(b, p.part[0], p.size[0], depth + 1);
        return;
    case 'm':
        cql_short(b, 0x0021);
        cql_type_option_n(b, p.part[0], p.size[0], depth + 1);
        cql_type_option_n(b, p.part[1], p.size[1], depth + 1);
        return;
    case 't':
        cql_short(b, 0x0031);
        cql_short(b, (unsigned)p.count);
        for (i = 0; i < p.count; i++) cql_type_option_n(b, p.part[i], p.size[i], depth + 1);
        return;
    case 'u':
        cql_short(b, 0x0030);
        for (k = 0; k < p.size[0] && p.part[0][k] != '.'; k++) {}
        cql_string_n(b, p.part[0], k);
        cql_string_n(b, k < p.size[0] ? p.part[0] + k + 1 : "", k < p.size[0] ? p.size[0] - k - 1 : 0);
        cql_short(b, (unsigned)(p.count - 1));
        for (i = 1; i < p.count; i++) {
            for (k = 0; k < p.size[i] && p.part[i][k] != ' '; k++) {}
            cql_string_n(b, p.part[i], k);
            cql_type_option_n(b, k < p.size[i] ? p.part[i] + k + 1 : "text", k < p.size[i] ? p.size[i] - k - 1 : 4,
                              depth + 1);
        }
        return;
    default:
        for (i = 0; i < sizeof(cql_type_ids) / sizeof(cql_type_ids[0]); i++)
            if (strlen(cql_type_ids[i].name) == p.bare_size && !memcmp(cql_type_ids[i].name, p.bare, p.bare_size)) {
                cql_short(b, cql_type_ids[i].id);
                return;
            }
        cql_short(b, 0x000D);
    }
}

static void cql_type_option(buffer_t *b, const char *type)
{
    cql_type_option_n(b, type, strlen(type), 0);
}

/* ---- values: Cassandra's binary forms from dsadb's, and back ------------ */

static int cql_hex(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0;
}

static unsigned long cql_hex4(const char *s)
{
    return (unsigned long)cql_hex((unsigned char)s[0]) << 12 | (unsigned long)cql_hex((unsigned char)s[1]) << 8 |
           (unsigned long)cql_hex((unsigned char)s[2]) << 4 | (unsigned long)cql_hex((unsigned char)s[3]);
}

/* Decimal digits as the shortest two's complement (a varint's bytes). */
static void cql_varint(buffer_t *b, const char *s, size_t len)
{
    unsigned char mag[64];
    size_t i, k, used;
    int negative;
    memset(mag, 0, sizeof(mag));
    negative = len && s[0] == '-';
    for (i = negative || (len && s[0] == '+'); i < len && s[i] >= '0' && s[i] <= '9'; i++) {
        unsigned carry;
        carry = (unsigned)(s[i] - '0');
        for (k = sizeof(mag); k-- > 0;) {
            carry += mag[k] * 10u;
            mag[k] = (unsigned char)(carry & 0xFF);
            carry >>= 8;
        }
    }
    if (negative) {
        unsigned carry;
        carry = 1;
        for (k = sizeof(mag); k-- > 0;) {
            carry += (unsigned char)~mag[k];
            mag[k] = (unsigned char)(carry & 0xFF);
            carry >>= 8;
        }
    }
    for (used = 0; used + 1 < sizeof(mag); used++) {
        if (mag[used] == 0x00 && !(mag[used + 1] & 0x80)) continue;
        if (mag[used] == 0xFF && (mag[used + 1] & 0x80)) continue;
        break;
    }
    put_bytes(b, mag + used, sizeof(mag) - used);
}

/* ISO date and time text: days since 1970, seconds, micros, the zone's
 * seconds east of UTC. */
static int cql_temporal(const char *s, size_t n, long *days, long *seconds, long *micros, long *east)
{
    size_t i;
    i = 0;
    *days = *seconds = *micros = *east = 0;
    if (n >= 3 && s[2] == ':') return parse_clock(s, n, &i, seconds, micros);
    if (!parse_date(s, n, &i, days)) return 0;
    *days += PG_EPOCH_DAYS;
    if (i < n && (s[i] == ' ' || s[i] == 'T')) {
        i++;
        if (!parse_clock(s, n, &i, seconds, micros)) return 0;
    }
    if (i < n) (void)parse_zone(s, n, &i, east);
    return 1;
}

static void cql_json_string(buffer_t *b, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    put_byte(b, '"');
    for (i = 0; i < n; i++) {
        unsigned char ch;
        ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\') {
            put_byte(b, '\\');
            put_byte(b, ch);
        } else if (ch < 0x20) {
            put_bytes(b, "\\u00", 4);
            put_byte(b, hex[ch >> 4]);
            put_byte(b, hex[ch & 15]);
        } else put_byte(b, ch);
    }
    put_byte(b, '"');
}

/* A JSON string's or other value's text from t[*i], unescaped into a
 * malloc'd copy of *size bytes; *i past it. */
static char *cql_json_token(const char *t, size_t n, size_t *i, size_t *size)
{
    char *out;
    size_t k, start;
    out = (char *)malloc(n + 1);
    if (!out) return NULL;
    k = 0;
    if (*i < n && t[*i] == '"') {
        for ((*i)++; *i < n && t[*i] != '"'; (*i)++) {
            if (t[*i] == '\\' && *i + 1 < n) {
                (*i)++;
                if (t[*i] == 'u' && *i + 4 < n) {
                    unsigned long code;
                    code = cql_hex4(t + *i + 1);
                    *i += 4;
                    if (code >= 0xD800 && code < 0xDC00 && *i + 6 < n && t[*i + 1] == '\\' && t[*i + 2] == 'u') {
                        /* A surrogate pair: one code point past U+FFFF. */
                        unsigned long low;
                        low = cql_hex4(t + *i + 3);
                        if (low >= 0xDC00 && low < 0xE000) {
                            code = 0x10000UL + ((code - 0xD800) << 10) + (low - 0xDC00);
                            *i += 6;
                        }
                    }
                    if (code < 0x80) out[k++] = (char)code;
                    else if (code < 0x800) {
                        out[k++] = (char)(0xC0 | (code >> 6));
                        out[k++] = (char)(0x80 | (code & 0x3F));
                    } else if (code < 0x10000UL) {
                        out[k++] = (char)(0xE0 | (code >> 12));
                        out[k++] = (char)(0x80 | ((code >> 6) & 0x3F));
                        out[k++] = (char)(0x80 | (code & 0x3F));
                    } else {
                        out[k++] = (char)(0xF0 | (code >> 18));
                        out[k++] = (char)(0x80 | ((code >> 12) & 0x3F));
                        out[k++] = (char)(0x80 | ((code >> 6) & 0x3F));
                        out[k++] = (char)(0x80 | (code & 0x3F));
                    }
                    continue;
                }
                out[k++] = t[*i] == 'n' ? '\n' : t[*i] == 't' ? '\t' : t[*i] == 'r' ? '\r' : t[*i] == 'b' ? '\b' :
                           t[*i] == 'f' ? '\f' : t[*i];
            } else out[k++] = t[*i];
        }
        if (*i < n) (*i)++;
    } else {
        start = *i;
        while (*i < n && t[*i] != ',' && t[*i] != '}' && t[*i] != ' ') (*i)++;
        memcpy(out, t + start, *i - start);
        k = *i - start;
    }
    out[k] = '\0';
    *size = k;
    return out;
}

/* A CQL type, read once for the values of a column: a scalar's code, or
 * a collection's kind and its element's (a map's key's and value's). */
enum {
    CQLT_TEXT, CQLT_INT, CQLT_BIGINT, CQLT_SMALLINT, CQLT_TINYINT, CQLT_BOOLEAN, CQLT_DOUBLE, CQLT_FLOAT,
    CQLT_UUID, CQLT_TIMESTAMP, CQLT_DATE, CQLT_TIME, CQLT_DECIMAL, CQLT_VARINT, CQLT_INET, CQLT_DURATION
};

/* A vector's element's byte count by its code (cql_code), as
 * cql_vector_width gives it. */
static int cql_code_width(int code)
{
    switch (code) {
    case CQLT_BOOLEAN: return 1;
    case CQLT_INT: case CQLT_FLOAT: return 4;
    case CQLT_BIGINT: case CQLT_DOUBLE: case CQLT_TIMESTAMP: return 8;
    case CQLT_UUID: return 16;
    default: return 0;
    }
}


/* Cassandra's signed vint of a 64-bit two's complement value, given as
 * big-endian bytes: zigzag, then the bytes it needs, the first's top bits
 * counting the ones that follow. */
static void cql_unsigned_vint(buffer_t *b, const unsigned char z[8]);

static void cql_vint(buffer_t *b, const unsigned char v[8])
{
    unsigned char z[8];
    int i, negative;
    negative = (v[0] & 0x80) != 0;
    for (i = 0; i < 8; i++) {
        unsigned char shifted;
        shifted = (unsigned char)(((v[i] << 1) | (i < 7 ? v[i + 1] >> 7 : 0)) & 0xFF);
        z[i] = (unsigned char)(negative ? ~shifted & 0xFF : shifted);
    }
    cql_unsigned_vint(b, z);
}

/* An unsigned vint of a length: a vector's element's that carries one. */
static void cql_length_vint(buffer_t *b, unsigned long n)
{
    unsigned char z[8];
    int i;
    for (i = 0; i < 8; i++) z[i] = (unsigned char)(i < 4 ? 0 : (n >> (8 * (7 - i))) & 0xFFUL);
    cql_unsigned_vint(b, z);
}

/* The unsigned vint of z, 8 big-endian bytes: the bytes it needs, the
 * first's top bits counting the ones that follow. */
static void cql_unsigned_vint(buffer_t *b, const unsigned char z[8])
{
    unsigned char out[9];
    int zeros, size;
    /* Leading zeros of z | 1. */
    for (zeros = 0; zeros < 63; zeros++)
        if (z[zeros / 8] & (0x80 >> (zeros % 8))) break;
    size = (639 - zeros * 9) >> 6;
    if (size == 9) {
        out[0] = 0xFF;
        memcpy(out + 1, z, 8);
    } else {
        memcpy(out, z + 8 - size, (size_t)size);
        out[0] = (unsigned char)(out[0] | (~(0xFF >> (size - 1)) & 0xFF));
    }
    put_bytes(b, out, (size_t)size);
}

/* An unsigned vint at data[*at] of a length below 2^31; 0 when it is cut
 * short or more. */
static int cql_read_length_vint(const unsigned char *data, long n, long *at, long *length)
{
    int extra, i;
    unsigned long v;
    if (*at >= n) return 0;
    for (extra = 0; extra < 8 && (data[*at] & (0x80 >> extra)); extra++) {}
    if (extra > 4 || *at + 1 + extra > n) return 0;
    v = (unsigned long)(data[*at] & (0xFF >> extra));
    for (i = 0; i < extra; i++) {
        if (v > 0x7FFFFFUL) return 0;
        v = (v << 8) | data[*at + 1 + i];
    }
    if (v > 0x7FFFFFFFUL) return 0;
    *at += 1 + extra;
    *length = (long)v;
    return 1;
}

/* A signed vint at data[*at], into v as 8 big-endian bytes; 0 when it is
 * cut short. */
static int cql_read_vint(const unsigned char *data, long n, long *at, unsigned char v[8])
{
    unsigned char z[8];
    int extra, i, negative;
    if (*at >= n) return 0;
    for (extra = 0; extra < 8 && (data[*at] & (0x80 >> extra)); extra++) {}
    if (*at + 1 + extra > n) return 0;
    memset(z, 0, 8);
    if (extra == 8) memcpy(z, data + *at + 1, 8);
    else {
        z[7 - extra] = (unsigned char)(data[*at] & (0xFF >> extra));
        for (i = 0; i < extra; i++) z[8 - extra + i] = data[*at + 1 + i];
    }
    *at += 1 + extra;
    /* (z >>> 1) ^ -(z & 1) */
    negative = z[7] & 1;
    for (i = 7; i >= 0; i--) {
        unsigned char shifted;
        shifted = (unsigned char)((z[i] >> 1) | (i > 0 ? (z[i - 1] << 7) & 0x80 : 0));
        v[i] = (unsigned char)(negative ? ~shifted & 0xFF : shifted);
    }
    return 1;
}

typedef struct cql_codec {
    int kind;                       /* 0 a scalar, 'l' a list, 's' a set, 'm' a map, 'v' a vector (value: its
                                     * dimension). */
    int code, value;                /* The scalar's or element's (a map's key's) code; a map's value's. */
    char *full;                     /* A tuple, a user type or a collection of them: its type, malloc'd. */
} cql_codec_t;

static int cql_code(const char *type)
{
    static const struct {
        const char *name;
        int code;
    } codes[] = {
        {"int", CQLT_INT}, {"bigint", CQLT_BIGINT}, {"counter", CQLT_BIGINT}, {"smallint", CQLT_SMALLINT},
        {"tinyint", CQLT_TINYINT}, {"boolean", CQLT_BOOLEAN}, {"double", CQLT_DOUBLE}, {"float", CQLT_FLOAT},
        {"uuid", CQLT_UUID}, {"timeuuid", CQLT_UUID}, {"timestamp", CQLT_TIMESTAMP}, {"date", CQLT_DATE},
        {"time", CQLT_TIME}, {"decimal", CQLT_DECIMAL}, {"varint", CQLT_VARINT}, {"inet", CQLT_INET},
        {"duration", CQLT_DURATION}
    };
    size_t i;
    for (i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
        if (!strcmp(codes[i].name, type)) return codes[i].code;
    return CQLT_TEXT;
}

static void cql_codec(const char *type, cql_codec_t *out)
{
    char bare[96], first[96], second[96], element[16];
    long dims;
    out->full = NULL;
    if (cql_vector_type(type, strlen(type), element, &dims)) {
        out->kind = 'v';
        out->code = cql_code(element);
        out->value = (int)dims;
        return;
    }
    if (db_cql_type_composite(type, strlen(type))) {
        out->kind = 'c';
        out->code = out->value = CQLT_TEXT;
        out->full = (char *)malloc(strlen(type) + 1);
        if (out->full) strcpy(out->full, type);
        return;
    }
    out->kind = cql_type_parts(type, bare, first, second);
    out->code = cql_code(out->kind ? first : bare);
    out->value = out->kind == 'm' ? cql_code(second) : CQLT_TEXT;
}

/* A double or a float as [bytes]: its IEEE 754 bits, big-endian. */
static void cql_real(buffer_t *b, int code, double d)
{
    unsigned char raw[8];
    float f;
    int k, little;
    little = little_endian();
    if (code == CQLT_DOUBLE) {
        cql_int(b, 8);
        memcpy(raw, &d, 8);
        for (k = 0; k < 8; k++) put_byte(b, raw[little ? 7 - k : k]);
    } else {
        cql_int(b, 4);
        f = (float)d;
        memcpy(raw, &f, 4);
        for (k = 0; k < 4; k++) put_byte(b, raw[little ? 3 - k : k]);
    }
}

/* One scalar value by its code, as [bytes]. */
static void cql_scalar(buffer_t *b, int code, int sql_type, long integer, const db_text_t *view)
{
    unsigned char bytes[16];
    size_t at;
    at = b->used;
    cql_int(b, 0);
    switch (code) {
    case CQLT_INT: case CQLT_BIGINT: case CQLT_SMALLINT: case CQLT_TINYINT: {
        unsigned char full[8];
        int width;
        width = code == CQLT_INT ? 4 : code == CQLT_SMALLINT ? 2 : code == CQLT_TINYINT ? 1 : 8;
        if (sql_type == DB_INTEGER || sql_type == DB_BOOLEAN) be64_set(full, integer);
        else {
            const char *dot;
            size_t len;
            dot = (const char *)memchr(view->data, '.', view->size);
            len = dot ? (size_t)(dot - view->data) : view->size;
            if (!be64_parse(full, view->data, len)) {
                b->used = at;
                cql_int(b, -1);
                return;
            }
        }
        put_bytes(b, full + 8 - width, (size_t)width);
        break;
    }
    case CQLT_BOOLEAN:
        put_byte(b, sql_type == DB_INTEGER || sql_type == DB_BOOLEAN ? integer != 0 :
                 view->size && (view->data[0] == 't' || view->data[0] == 'T' || view->data[0] == '1'));
        break;
    case CQLT_DOUBLE: case CQLT_FLOAT: {
        double d;
        char text[64];
        size_t len;
        if (sql_type == DB_INTEGER) d = (double)integer;
        else {
            len = view->size < sizeof(text) - 1 ? view->size : sizeof(text) - 1;
            memcpy(text, view->data, len);
            text[len] = '\0';
            d = strtod(text, NULL);
        }
        b->used = at;
        cql_real(b, code, d);
        return;
    }
    case CQLT_UUID: {
        size_t i, k;
        memset(bytes, 0, sizeof(bytes));
        for (i = 0, k = 0; i + 1 < view->size && k < 16; i++) {
            if (view->data[i] == '-') continue;
            bytes[k++] = (unsigned char)(cql_hex((unsigned char)view->data[i]) * 16 +
                                         cql_hex((unsigned char)view->data[i + 1]));
            i++;
        }
        put_bytes(b, bytes, 16);
        break;
    }
    case CQLT_TIMESTAMP: case CQLT_DATE: case CQLT_TIME: {
        long days, seconds, micros, east;
        unsigned char v[8], add[8];
        if (!cql_temporal(view->data, view->size, &days, &seconds, &micros, &east)) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
        if (code == CQLT_TIMESTAMP) {
            /* Milliseconds since 1970, UTC. */
            be64_set(v, days);
            be64_mul_add(v, 86400, 0);
            be64_set(add, seconds - east);
            be64_add(v, add);
            be64_mul_add(v, 1000, 0);
            be64_set(add, micros / 1000);
            be64_add(v, add);
            put_bytes(b, v, 8);
        } else if (code == CQLT_DATE) {
            /* Days, 2^31 at 1970. */
            unsigned long u;
            u = (unsigned long)(days + 2147483647L) + 1UL;
            put_int32(b, (long)(u & 0xFFFFFFFFUL));
        } else {
            /* Nanoseconds since midnight. */
            be64_set(v, seconds);
            be64_mul_add(v, 1000000, 0);
            be64_set(add, micros);
            be64_add(v, add);
            be64_mul_add(v, 1000, 0);
            put_bytes(b, v, 8);
        }
        break;
    }
    case CQLT_DECIMAL: case CQLT_VARINT: {
        /* A decimal: its scale, then the unscaled value; a varint: the value. */
        char digits[80];
        char *dot;
        size_t len;
        if (sql_type == DB_INTEGER) sprintf(digits, "%ld", integer);
        else {
            len = view->size < sizeof(digits) - 1 ? view->size : sizeof(digits) - 1;
            memcpy(digits, view->data, len);
            digits[len] = '\0';
        }
        dot = strchr(digits, '.');
        if (dot) {
            /* Its fraction's trailing zeros go: the least scale that holds it. */
            size_t end;
            end = strlen(digits);
            while (end > (size_t)(dot - digits) + 1 && digits[end - 1] == '0') digits[--end] = '\0';
            if (digits[end - 1] == '.') {
                digits[end - 1] = '\0';
                dot = NULL;
            }
        }
        if (code == CQLT_VARINT) {
            if (dot) *dot = '\0';
        } else {
            long scale;
            scale = dot ? (long)strlen(dot + 1) : 0;
            if (dot) memmove(dot, dot + 1, strlen(dot + 1) + 1);
            put_int32(b, scale);
        }
        cql_varint(b, digits, strlen(digits));
        break;
    }
    case CQLT_DURATION: {
        /* Months, days and nanoseconds, each a signed vint. */
        unsigned char months[8], days[8], nanos[8];
        if (!db_cql_duration_fields(view->data, view->size, months, days, nanos)) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
        cql_vint(b, months);
        cql_vint(b, days);
        cql_vint(b, nanos);
        break;
    }
    case CQLT_INET: {
        char text[64];
        size_t len;
        len = view->size < sizeof(text) - 1 ? view->size : sizeof(text) - 1;
        memcpy(text, view->data, len);
        text[len] = '\0';
        if (inet_pton(AF_INET, text, bytes) == 1) put_bytes(b, bytes, 4);
        else if (inet_pton(AF_INET6, text, bytes) == 1) put_bytes(b, bytes, 16);
        else {
            b->used = at;
            cql_int(b, -1);
            return;
        }
        break;
    }
    default:
        if (sql_type == DB_INTEGER || sql_type == DB_BOOLEAN) {
            char text[24];
            sprintf(text, "%ld", integer);
            put_bytes(b, text, strlen(text));
        } else put_bytes(b, view->data, view->size);
    }
    if (!b->failed) set_int32(b->data + at, (unsigned long)(b->used - at - 4));
}

/* ---- tuples and user types: Cassandra's forms from the JSON kept ------- */

static size_t cql_json_space(const char *t, size_t at, size_t end)
{
    while (at < end && (t[at] == ' ' || t[at] == '\t' || t[at] == '\n' || t[at] == '\r')) at++;
    return at;
}

/* Past one JSON value at t[at]; 0 when there is none. */
static size_t cql_json_skip(const char *t, size_t at, size_t end, int depth)
{
    if (at >= end || depth > 64) return 0;
    if (t[at] == '"') {
        for (at++; at < end && t[at] != '"'; at++)
            if (t[at] == '\\') at++;
        return at < end ? at + 1 : 0;
    }
    if (t[at] == '[' || t[at] == '{') {
        char close;
        close = t[at] == '[' ? ']' : '}';
        at = cql_json_space(t, at + 1, end);
        if (at < end && t[at] == close) return at + 1;
        for (;;) {
            at = cql_json_skip(t, at, end, depth + 1);
            if (!at) return 0;
            at = cql_json_space(t, at, end);
            if (close == '}' && at < end && t[at] == ':') {
                at = cql_json_skip(t, cql_json_space(t, at + 1, end), end, depth + 1);
                if (!at) return 0;
                at = cql_json_space(t, at, end);
            }
            if (at < end && t[at] == ',') {
                at = cql_json_space(t, at + 1, end);
                continue;
            }
            return at < end && t[at] == close ? at + 1 : 0;
        }
    }
    while (at < end && t[at] != ',' && t[at] != ']' && t[at] != '}' && t[at] != ':' && t[at] != ' ') at++;
    return at;
}

/* A scalar from its JSON text (a string's unescaped), as [bytes]. */
static void cql_json_scalar(buffer_t *b, const char *name, const char *t, size_t at, size_t end)
{
    db_text_t view;
    char *text;
    size_t i, size;
    text = NULL;
    if (t[at] == '"') {
        i = at;
        text = cql_json_token(t, end, &i, &size);
        if (!text) {
            b->failed = 1;
            return;
        }
        view.data = text;
        view.size = size;
    } else {
        view.data = t + at;
        view.size = end - at;
    }
    if (!strcmp(name, "blob")) {
        /* "0x..." */
        size_t k, at4;
        at4 = b->used;
        cql_int(b, 0);
        for (k = 2; k + 1 < view.size; k += 2)
            put_byte(b, cql_hex((unsigned char)view.data[k]) * 16 + cql_hex((unsigned char)view.data[k + 1]));
        if (!b->failed) set_int32(b->data + at4, (unsigned long)(b->used - at4 - 4));
    } else cql_scalar(b, cql_code(name), DB_TEXT, 0, &view);
    free(text);
}

/* One value of the type (db_cql_type_parse's text) from the JSON a tuple or
 * user type keeps, t[at..end), as [bytes]. */
static void cql_json_value(buffer_t *b, const char *type, size_t tn, const char *t, size_t at, size_t end, int depth)
{
    db_cql_type_t p;
    size_t length_at, count_at, i, k, from, to;
    long count;
    if (end - at == 4 && !memcmp(t + at, "null", 4)) {
        cql_int(b, -1);
        return;
    }
    if (depth > 16 || !db_cql_type_parse(type, tn, &p) || at >= end) {
        cql_int(b, -1);
        return;
    }
    if (!p.kind) {
        char name[32];
        if (p.bare_size >= sizeof(name)) {
            cql_int(b, -1);
            return;
        }
        memcpy(name, p.bare, p.bare_size);
        name[p.bare_size] = '\0';
        cql_json_scalar(b, name, t, at, end);
        return;
    }
    length_at = b->used;
    cql_int(b, 0);
    count_at = b->used;
    if (p.kind == 'l' || p.kind == 's' || p.kind == 'm') cql_int(b, 0);
    count = 0;
    i = cql_json_space(t, at + 1, end);
    for (k = 0; !b->failed; k++) {
        if (i >= end || t[i] == ']' || t[i] == '}') {
            if (p.kind != 't' || k >= p.count) break;
            /* A tuple's missing elements: null. */
            cql_int(b, -1);
            continue;
        }
        from = i;
        to = cql_json_skip(t, i, end, 0);
        if (!to) break;
        if (p.kind == 'm') {
            /* "key": value. */
            char *key;
            size_t key_size, j;
            db_text_t view;
            j = from;
            key = cql_json_token(t, to, &j, &key_size);
            if (!key) {
                b->failed = 1;
                break;
            }
            view.data = key;
            view.size = key_size;
            {
                db_cql_type_t kt;
                char name[32];
                if (db_cql_type_parse(p.part[0], p.size[0], &kt) && !kt.kind && kt.bare_size < sizeof(name)) {
                    memcpy(name, kt.bare, kt.bare_size);
                    name[kt.bare_size] = '\0';
                    if (!strcmp(name, "blob")) {
                        buffer_t quoted;
                        memset(&quoted, 0, sizeof(quoted));
                        cql_json_string(&quoted, key, key_size);
                        cql_json_scalar(b, name, (const char *)quoted.data, 0, quoted.used);
                        pgtext_free(&quoted);
                    } else cql_scalar(b, cql_code(name), DB_TEXT, 0, &view);
                } else cql_int(b, -1);
            }
            free(key);
            i = cql_json_space(t, to, end);
            if (i >= end || t[i] != ':') break;
            from = cql_json_space(t, i + 1, end);
            to = cql_json_skip(t, from, end, 0);
            if (!to) break;
            cql_json_value(b, p.part[1], p.size[1], t, from, to, depth + 1);
        } else if (p.kind == 'l' || p.kind == 's') cql_json_value(b, p.part[0], p.size[0], t, from, to, depth + 1);
        else if (k < (p.kind == 'u' ? p.count - 1 : p.count)) {
            const char *et;
            size_t etn;
            if (p.kind == 'u') {
                /* A field's part: its name, a space, its type. */
                for (etn = 0; etn < p.size[k + 1] && p.part[k + 1][etn] != ' '; etn++) {}
                et = p.part[k + 1] + etn + 1;
                etn = p.size[k + 1] - etn - 1;
            } else {
                et = p.part[k];
                etn = p.size[k];
            }
            cql_json_value(b, et, etn, t, from, to, depth + 1);
        }
        count++;
        i = cql_json_space(t, to, end);
        if (i < end && t[i] == ',') i = cql_json_space(t, i + 1, end);
    }
    if (b->failed) return;
    if (p.kind == 'l' || p.kind == 's' || p.kind == 'm') set_int32(b->data + count_at, (unsigned long)count);
    set_int32(b->data + length_at, (unsigned long)(b->used - length_at - 4));
}

/* One value of a column by its codec, as [bytes]: a collection's elements
 * from its encoding, a map's from its JSON object. */
static void cql_value(buffer_t *b, const cql_codec_t *codec, int sql_type, int valid, long integer,
                      const db_text_t *view)
{
    size_t at;
    if (!valid) {
        cql_int(b, -1);
        return;
    }
    if (!codec->kind) {
        cql_scalar(b, codec->code, sql_type, integer, view);
        return;
    }
    if (codec->kind == 'c') {
        /* A tuple, a user type or a map of them: its JSON; a list of them:
         * its elements' JSON. */
        size_t tn;
        if (!codec->full) {
            b->failed = 1;
            return;
        }
        tn = strlen(codec->full);
        if (sql_type >= DB_ARRAY) {
            db_cql_type_t p;
            size_t offset, count_at;
            int element_valid;
            long element_integer, count;
            db_text_t element;
            char buffer[DB_ELEMENT_BUFFER];
            if (!db_cql_type_parse(codec->full, tn, &p) || (p.kind != 'l' && p.kind != 's')) {
                cql_int(b, -1);
                return;
            }
            at = b->used;
            cql_int(b, 0);
            count_at = b->used;
            cql_int(b, 0);
            offset = 0;
            count = 0;
            while (db_collection_next(view, DB_TEXT, &offset, &element_valid, &element_integer, &element, buffer)) {
                if (element_valid)
                    cql_json_value(b, p.part[0], p.size[0], element.data, cql_json_space(element.data, 0, element.size),
                                   element.size, 0);
                else cql_int(b, -1);
                count++;
            }
            if (!b->failed) {
                set_int32(b->data + count_at, (unsigned long)count);
                set_int32(b->data + at, (unsigned long)(b->used - at - 4));
            }
            return;
        }
        cql_json_value(b, codec->full, tn, view->data, cql_json_space(view->data, 0, view->size), view->size, 0);
        return;
    }
    at = b->used;
    cql_int(b, 0);
    if (codec->kind == 'v' && codec->code != CQLT_FLOAT && codec->code != CQLT_DOUBLE) {
        /* A vector of another scalar: each element's bytes, after its
         * length as an unsigned vint when its type's size is not fixed. */
        size_t offset;
        int element_valid, element_type, width;
        long element_integer, count;
        db_text_t element;
        char buffer[DB_ELEMENT_BUFFER];
        if (sql_type < DB_ARRAY) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
        element_type = sql_type - DB_ARRAY;
        width = cql_code_width(codec->code);
        offset = 0;
        count = 0;
        while (db_collection_next(view, (db_type_t)element_type, &offset, &element_valid, &element_integer,
                                  &element, buffer)) {
            buffer_t one;
            if (!element_valid) break;
            memset(&one, 0, sizeof(one));
            cql_scalar(&one, codec->code, element_type, element_integer, &element);
            if (one.failed || one.used < 4 || (width && one.used - 4 != (size_t)width)) {
                pgtext_free(&one);
                break;
            }
            if (!width) cql_length_vint(b, (unsigned long)(one.used - 4));
            put_bytes(b, one.data + 4, one.used - 4);
            pgtext_free(&one);
            count++;
        }
        if (count != codec->value) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
    } else if (codec->kind == 'v') {
        /* A vector: its elements' bytes alone, of their fixed size. */
        size_t offset;
        int element_valid;
        long element_integer, count;
        db_text_t element;
        char buffer[DB_ELEMENT_BUFFER];
        if (sql_type < DB_ARRAY) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
        offset = 0;
        count = 0;
        while (db_collection_next(view, (db_type_t)(sql_type - DB_ARRAY), &offset, &element_valid, &element_integer,
                                  &element, buffer)) {
            char number[64];
            size_t len, mark;
            double d;
            len = element.size < sizeof(number) - 1 ? element.size : sizeof(number) - 1;
            memcpy(number, element.data, len);
            number[len] = '\0';
            d = element_valid ? strtod(number, NULL) : 0.0;
            /* cql_real writes [bytes]: its length goes. */
            mark = b->used;
            cql_real(b, codec->code, d);
            if (!b->failed) {
                memmove(b->data + mark, b->data + mark + 4, b->used - mark - 4);
                b->used -= 4;
            }
            count++;
        }
        if (count != codec->value) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
    } else if (codec->kind == 'l' || codec->kind == 's') {
        size_t offset;
        int element_type, element_valid;
        long element_integer;
        db_text_t element;
        char buffer[DB_ELEMENT_BUFFER];
        if (sql_type < DB_ARRAY) {
            b->used = at;
            cql_int(b, -1);
            return;
        }
        element_type = sql_type >= DB_MULTISET ? sql_type - DB_MULTISET : sql_type - DB_ARRAY;
        cql_int(b, (long)db_collection_size(view));
        offset = 0;
        while (db_collection_next(view, (db_type_t)element_type, &offset, &element_valid, &element_integer, &element,
                                  buffer)) {
            if (element_valid) cql_scalar(b, codec->code, element_type, element_integer, &element);
            else cql_int(b, -1);
        }
    } else {
        /* The JSON object's members, each key and value in their types. */
        const char *t;
        size_t n, i, count_at, count;
        t = view->data;
        n = view->size;
        count_at = b->used;
        cql_int(b, 0);
        count = 0;
        i = 0;
        while (i < n && t[i] != '"') i++;
        while (i < n && t[i] == '"' && !b->failed) {
            char *key, *value;
            size_t key_size, value_size;
            int quoted;
            db_text_t part;
            key = cql_json_token(t, n, &i, &key_size);
            while (i < n && (t[i] == ':' || t[i] == ' ')) i++;
            quoted = i < n && t[i] == '"';
            value = cql_json_token(t, n, &i, &value_size);
            if (!key || !value) {
                free(key);
                free(value);
                b->failed = 1;
                return;
            }
            part.data = key;
            part.size = key_size;
            cql_scalar(b, codec->code, DB_TEXT, 0, &part);
            part.data = value;
            part.size = value_size;
            if (quoted || strcmp(value, "null")) cql_scalar(b, codec->value, DB_TEXT, 0, &part);
            else cql_int(b, -1);
            free(key);
            free(value);
            count++;
            while (i < n && t[i] != '"' && t[i] != '}') i++;
        }
        if (!b->failed) set_int32(b->data + count_at, (unsigned long)count);
    }
    if (!b->failed) set_int32(b->data + at, (unsigned long)(b->used - at - 4));
}

/* A bound value's text, as a literal of its CQL type reads (JSON's form
 * for a map's parts when json is nonzero), onto b; 0 when the bytes are no
 * such value. */
static int cql_text_of(buffer_t *b, const char *type, const unsigned char *data, long n, int json)
{
    char text[128];
    if (!strcmp(type, "duration")) {
        /* Three signed vints: months, days, nanoseconds. */
        unsigned char months[8], days[8], nanos[8];
        long at;
        at = 0;
        if (!cql_read_vint(data, n, &at, months) || !cql_read_vint(data, n, &at, days) ||
            !cql_read_vint(data, n, &at, nanos) || at != n || !db_cql_duration_from_fields(months, days, nanos, text))
            return 0;
        if (json) put_byte(b, '"');
        put_bytes(b, text, strlen(text));
        if (json) put_byte(b, '"');
        return 1;
    }
    if (!strcmp(type, "int") || !strcmp(type, "bigint") || !strcmp(type, "counter") || !strcmp(type, "smallint") ||
        !strcmp(type, "tinyint")) {
        unsigned char full[8];
        int k;
        if (n < 1 || n > 8) return 0;
        memset(full, data[0] & 0x80 ? 0xFF : 0, 8);
        for (k = 0; k < n; k++) full[8 - n + k] = data[k];
        be64_text(full, text);
        put_bytes(b, text, strlen(text));
    } else if (!strcmp(type, "boolean")) {
        if (n != 1) return 0;
        put_bytes(b, data[0] ? "true" : "false", data[0] ? 4 : 5);
    } else if (!strcmp(type, "double") || !strcmp(type, "float")) {
        unsigned char raw[8];
        double d;
        float f;
        int k, little;
        if ((type[0] == 'd' && n != 8) || (type[0] == 'f' && n != 4)) return 0;
        little = little_endian();
        for (k = 0; k < n; k++) raw[little ? n - 1 - k : k] = data[k];
        if (type[0] == 'd') memcpy(&d, raw, 8);
        else {
            memcpy(&f, raw, 4);
            d = f;
        }
        if (d != d || d - d != 0) {
            /* NaN and the infinities, as SQL spells them. */
            sprintf(text, "%s%s%s", json ? "\"" : "", d != d ? "NaN" : d > 0 ? "Infinity" : "-Infinity",
                    json ? "\"" : "");
        } else sprintf(text, type[0] == 'd' ? "%.17g" : "%.9g", d);
        put_bytes(b, text, strlen(text));
    } else if (!strcmp(type, "uuid") || !strcmp(type, "timeuuid")) {
        static const char hex[] = "0123456789abcdef";
        int k;
        if (n != 16) return 0;
        if (json) put_byte(b, '"');
        for (k = 0; k < 16; k++) {
            if (k == 4 || k == 6 || k == 8 || k == 10) put_byte(b, '-');
            put_byte(b, hex[data[k] >> 4]);
            put_byte(b, hex[data[k] & 15]);
        }
        if (json) put_byte(b, '"');
    } else if (!strcmp(type, "timestamp")) {
        unsigned char raw[8];
        char digits[32];
        long whole, days, ms, y, m, d;
        if (n != 8) return 0;
        memcpy(raw, data, 8);
        be64_text(raw, digits);
        whole = strtol(digits, NULL, 10);
        days = whole >= 0 ? whole / 86400000L : -((-whole + 86399999L) / 86400000L);
        ms = whole - days * 86400000L;
        civil_from_days(days, &y, &m, &d);
        sprintf(text, "%s%04ld-%02ld-%02ld %02ld:%02ld:%02ld.%03ld+00:00%s", json ? "\"" : "", y, m, d,
                ms / 3600000L, ms / 60000L % 60, ms / 1000L % 60, ms % 1000, json ? "\"" : "");
        put_bytes(b, text, strlen(text));
    } else if (!strcmp(type, "date")) {
        unsigned long u;
        long y, m, d;
        if (n != 4) return 0;
        u = ((unsigned long)data[0] << 24) | ((unsigned long)data[1] << 16) | ((unsigned long)data[2] << 8) | data[3];
        civil_from_days((long)u - 2147483647L - 1L, &y, &m, &d);
        sprintf(text, "%s%04ld-%02ld-%02ld%s", json ? "\"" : "", y, m, d, json ? "\"" : "");
        put_bytes(b, text, strlen(text));
    } else if (!strcmp(type, "time")) {
        unsigned char raw[8];
        char digits[32];
        long micros, seconds;
        if (n != 8) return 0;
        memcpy(raw, data, 8);
        be64_text(raw, digits);
        micros = strtol(digits, NULL, 10) / 1000L;
        seconds = micros / 1000000L;
        sprintf(text, "%s%02ld:%02ld:%02ld.%06ld%s", json ? "\"" : "", seconds / 3600, seconds / 60 % 60, seconds % 60,
                micros % 1000000L, json ? "\"" : "");
        put_bytes(b, text, strlen(text));
    } else if (!strcmp(type, "inet")) {
        if (n == 4) {
            if (!inet_ntop(AF_INET, data, text, sizeof(text))) return 0;
        } else if (n == 16) {
            if (!inet_ntop(AF_INET6, data, text, sizeof(text))) return 0;
        } else return 0;
        if (json) cql_json_string(b, text, strlen(text));
        else put_bytes(b, text, strlen(text));
    } else if (!strcmp(type, "varint") || !strcmp(type, "decimal")) {
        /* The unscaled value's two's complement, as decimal digits. */
        unsigned char mag[64];
        char digits[160];
        long scale, k;
        int negative;
        size_t dn;
        scale = 0;
        if (type[0] == 'd') {
            if (n < 4) return 0;
            scale = get_int32_signed(data);
            data += 4;
            n -= 4;
        }
        if (n < 1 || n > 64 || scale < 0 || scale > 100) return 0;
        negative = (data[0] & 0x80) != 0;
        memset(mag, 0, sizeof(mag));
        for (k = 0; k < n; k++) mag[64 - n + k] = (unsigned char)(negative ? ~data[k] : data[k]);
        if (negative) {
            unsigned carry;
            carry = 1;
            for (k = 63; k >= 0 && carry; k--) {
                carry += mag[k];
                mag[k] = (unsigned char)(carry & 0xFF);
                carry >>= 8;
            }
        }
        /* Repeated division by ten, least significant digit first. */
        dn = 0;
        for (;;) {
            unsigned rest;
            int zero;
            rest = 0;
            zero = 1;
            for (k = 0; k < 64; k++) {
                unsigned v;
                v = (rest << 8) | mag[k];
                mag[k] = (unsigned char)(v / 10);
                rest = v % 10;
                if (mag[k]) zero = 0;
            }
            digits[dn++] = (char)('0' + rest);
            if (zero || dn >= sizeof(digits) - 4) break;
        }
        while ((long)dn <= scale) digits[dn++] = '0';
        if (negative) put_byte(b, '-');
        for (k = (long)dn - 1; k >= 0; k--) {
            put_byte(b, digits[k]);
            if (scale > 0 && k == scale) put_byte(b, '.');
        }
    } else if (json) cql_json_string(b, (const char *)data, (size_t)n);
    else put_bytes(b, data, (size_t)n);
    return !b->failed;
}

/* A value of the type in Cassandra's binary form as the JSON a tuple or
 * user type keeps (cql_canonical puts it in its one form), onto b; 0 when
 * the bytes are no such value. */
static int cql_json_of(buffer_t *b, const char *type, size_t tn, const unsigned char *data, long n, int depth)
{
    db_cql_type_t p;
    cql_reader_t r;
    long count, k, fields;
    if (n < 0) {
        put_bytes(b, "null", 4);
        return 1;
    }
    if (depth > 16 || !db_cql_type_parse(type, tn, &p)) return 0;
    if (!p.kind) {
        char name[32];
        if (p.bare_size >= sizeof(name)) return 0;
        memcpy(name, p.bare, p.bare_size);
        name[p.bare_size] = '\0';
        if (!strcmp(name, "blob")) {
            static const char hex[] = "0123456789abcdef";
            put_bytes(b, "\"0x", 3);
            for (k = 0; k < n; k++) {
                put_byte(b, hex[data[k] >> 4]);
                put_byte(b, hex[data[k] & 15]);
            }
            put_byte(b, '"');
            return !b->failed;
        }
        return cql_text_of(b, name, data, n, 1);
    }
    cql_reader(&r, data, (size_t)n);
    if (p.kind == 'l' || p.kind == 's' || p.kind == 'm') {
        count = cql_read_int(&r);
        if (r.bad || count < 0 || (size_t)count > (size_t)n) return 0;
        put_byte(b, p.kind == 'm' ? '{' : '[');
        for (k = 0; k < count && !r.bad; k++) {
            const unsigned char *e;
            long len;
            if (k) put_byte(b, ',');
            len = cql_read_bytes(&r, &e);
            if (r.bad) return 0;
            if (p.kind == 'm') {
                /* The key as a JSON string. */
                buffer_t key;
                db_cql_type_t kt;
                char name[32];
                int ok;
                if (len < 0 || !db_cql_type_parse(p.part[0], p.size[0], &kt) || kt.kind ||
                    kt.bare_size >= sizeof(name)) return 0;
                memcpy(name, kt.bare, kt.bare_size);
                name[kt.bare_size] = '\0';
                memset(&key, 0, sizeof(key));
                ok = !strcmp(name, "blob") ? cql_json_of(&key, p.part[0], p.size[0], e, len, depth + 1) :
                     cql_text_of(&key, name, e, len, 0);
                if (ok && !strcmp(name, "blob")) put_bytes(b, key.data, key.used);
                else if (ok) cql_json_string(b, key.data ? (const char *)key.data : "", key.used);
                pgtext_free(&key);
                if (!ok) return 0;
                put_byte(b, ':');
                len = cql_read_bytes(&r, &e);
                if (r.bad || !cql_json_of(b, p.part[1], p.size[1], e, len, depth + 1)) return 0;
            } else if (!cql_json_of(b, p.part[0], p.size[0], e, len, depth + 1)) return 0;
        }
        put_byte(b, p.kind == 'm' ? '}' : ']');
        return !b->failed && !r.bad;
    }
    /* A tuple's elements, or a user type's fields: as many as there are. */
    fields = (long)(p.kind == 'u' ? p.count - 1 : p.count);
    put_byte(b, '[');
    for (k = 0; k < fields && r.at < r.n; k++) {
        const unsigned char *e;
        const char *et;
        size_t etn;
        long len;
        if (k) put_byte(b, ',');
        len = cql_read_bytes(&r, &e);
        if (r.bad) return 0;
        if (p.kind == 'u') {
            for (etn = 0; etn < p.size[k + 1] && p.part[k + 1][etn] != ' '; etn++) {}
            et = p.part[k + 1] + etn + 1;
            etn = p.size[k + 1] - etn - 1;
        } else {
            et = p.part[k];
            etn = p.size[k];
        }
        if (!cql_json_of(b, et, etn, e, len, depth + 1)) return 0;
    }
    put_byte(b, ']');
    return !b->failed && r.at == r.n;
}

/* The SQL element type a list's or set's elements bind as. */
static db_type_t cql_element_type(const char *type)
{
    if (!strcmp(type, "int") || !strcmp(type, "smallint") || !strcmp(type, "tinyint")) return DB_INTEGER;
    if (!strcmp(type, "boolean")) return DB_BOOLEAN;
    if (!strcmp(type, "bigint") || !strcmp(type, "counter")) return DB_BIGINT;
    if (!strcmp(type, "double") || !strcmp(type, "float")) return DB_DOUBLE;
    if (!strcmp(type, "decimal") || !strcmp(type, "varint")) return DB_DECIMAL;
    if (!strcmp(type, "timestamp")) return DB_TIMESTAMP_TZ;
    if (!strcmp(type, "date")) return DB_DATE;
    if (!strcmp(type, "time")) return DB_TIME;
    if (!strcmp(type, "blob")) return DB_BINARY;
    return DB_TEXT;
}

/* Binds marker i (from 1) from its value in Cassandra's form for type. */
static db_status_t cql_bind(db_stmt_t *stmt, size_t i, const char *type, const unsigned char *data, long n)
{
    char bare[96], first[96], second[96];
    buffer_t text;
    db_status_t status;
    int kind;
    if (n < 0) return db_bind_null(stmt, i);
    memset(&text, 0, sizeof(text));
    if (db_cql_type_composite(type, strlen(type))) {
        /* A tuple, a user type or a map of them: the JSON it keeps; a list of
         * them: a list of that JSON. The statement puts it in its one form. */
        db_cql_type_t p;
        if (!db_cql_type_parse(type, strlen(type), &p)) return DB_ERROR;
        if (p.kind == 'l' || p.kind == 's') {
            cql_reader_t r;
            long count, k;
            db_vector_t v;
            unsigned char *valid;
            db_text_t *texts;
            buffer_t *parts;
            cql_reader(&r, data, (size_t)n);
            count = cql_read_int(&r);
            if (r.bad || count < 0 || (size_t)count > (size_t)n) return DB_ERROR;
            valid = (unsigned char *)calloc((size_t)count + 1, 1);
            texts = (db_text_t *)calloc((size_t)count + 1, sizeof(db_text_t));
            parts = (buffer_t *)calloc((size_t)count + 1, sizeof(buffer_t));
            status = valid && texts && parts ? DB_OK : DB_NOMEM;
            for (k = 0; status == DB_OK && k < count; k++) {
                const unsigned char *e;
                long len;
                len = cql_read_bytes(&r, &e);
                if (r.bad) status = DB_ERROR;
                else if (len >= 0) {
                    valid[k] = 1;
                    if (!cql_json_of(&parts[k], p.part[0], p.size[0], e, len, 0)) status = DB_ERROR;
                    else if (parts[k].failed) status = DB_NOMEM;
                    texts[k].data = parts[k].data ? (const char *)parts[k].data : "";
                    texts[k].size = parts[k].used;
                }
            }
            if (status == DB_OK) {
                v.type = DB_TEXT;
                v.valid = valid;
                v.integers = NULL;
                v.texts = texts;
                v.reals = NULL;
                status = db_bind_collection(stmt, i, (db_type_t)((p.kind == 'l' ? DB_ARRAY : DB_MULTISET) + DB_TEXT),
                                            &v, (size_t)count);
            }
            for (k = 0; parts && k < count; k++) pgtext_free(&parts[k]);
            free(valid);
            free(texts);
            free(parts);
            return status;
        }
        if (!cql_json_of(&text, type, strlen(type), data, n, 0)) {
            pgtext_free(&text);
            return DB_ERROR;
        }
        status = text.failed ? DB_NOMEM : db_bind_text(stmt, i, text.data ? (const char *)text.data : "", text.used);
        pgtext_free(&text);
        return status;
    }
    {
        char element[16];
        long dims;
        if (cql_vector_type(type, strlen(type), element, &dims) && strcmp(element, "float") &&
            strcmp(element, "double")) {
            /* dims elements, each of its type's size or after its length
             * as an unsigned vint: an array of the element type. */
            db_vector_t v;
            unsigned char *valid;
            long *integers, k, at, width;
            db_text_t *texts;
            buffer_t *parts;
            db_type_t element_type;
            width = cql_vector_width(element);
            element_type = cql_element_type(element);
            valid = (unsigned char *)calloc((size_t)dims + 1, 1);
            integers = (long *)calloc((size_t)dims + 1, sizeof(long));
            texts = (db_text_t *)calloc((size_t)dims + 1, sizeof(db_text_t));
            parts = (buffer_t *)calloc((size_t)dims + 1, sizeof(buffer_t));
            status = valid && integers && texts && parts ? DB_OK : DB_NOMEM;
            at = 0;
            for (k = 0; status == DB_OK && k < dims; k++) {
                long len;
                const unsigned char *e;
                len = width;
                if (!width && !cql_read_length_vint(data, n, &at, &len)) {
                    status = DB_ERROR;
                    break;
                }
                if (at + len > n) {
                    status = DB_ERROR;
                    break;
                }
                e = data + at;
                at += len;
                valid[k] = 1;
                if (element_type == DB_BINARY) {
                    texts[k].data = (const char *)e;
                    texts[k].size = (size_t)len;
                    continue;
                }
                if (!cql_text_of(&parts[k], element, e, len, 0)) {
                    status = DB_ERROR;
                    break;
                }
                put_byte(&parts[k], 0);
                if (parts[k].failed) {
                    status = DB_NOMEM;
                    break;
                }
                parts[k].used--;
                if (element_type == DB_INTEGER) integers[k] = strtol((const char *)parts[k].data, NULL, 10);
                else if (element_type == DB_BOOLEAN) integers[k] = parts[k].data[0] == 't';
                texts[k].data = (const char *)parts[k].data;
                texts[k].size = parts[k].used;
            }
            if (status == DB_OK && at != n) status = DB_ERROR;
            if (status == DB_OK) {
                v.type = element_type;
                v.valid = valid;
                v.integers = integers;
                v.texts = texts;
                v.reals = NULL;
                status = db_bind_collection(stmt, i, (db_type_t)(DB_ARRAY + element_type), &v, (size_t)dims);
            }
            for (k = 0; parts && k < dims; k++) pgtext_free(&parts[k]);
            free(valid);
            free(integers);
            free(texts);
            free(parts);
            return status;
        }
        if (cql_vector_type(type, strlen(type), element, &dims)) {
            /* dims floats (or doubles), big-endian, no lengths: a list of
             * doubles. */
            db_vector_t v;
            unsigned char *valid;
            double *reals;
            long k, width;
            int little, j;
            width = !strcmp(element, "float") ? 4 : 8;
            if (n != dims * width) return DB_ERROR;
            valid = (unsigned char *)calloc((size_t)dims + 1, 1);
            reals = (double *)calloc((size_t)dims + 1, sizeof(double));
            if (!valid || !reals) {
                free(valid);
                free(reals);
                return DB_NOMEM;
            }
            little = little_endian();
            for (k = 0; k < dims; k++) {
                unsigned char raw[8];
                for (j = 0; j < width; j++) raw[little ? width - 1 - j : j] = data[k * width + j];
                if (width == 4) {
                    float f;
                    memcpy(&f, raw, 4);
                    reals[k] = f;
                } else memcpy(&reals[k], raw, 8);
                valid[k] = 1;
            }
            v.type = DB_DOUBLE;
            v.valid = valid;
            v.integers = NULL;
            v.texts = NULL;
            v.reals = reals;
            status = db_bind_collection(stmt, i, (db_type_t)(DB_ARRAY + DB_DOUBLE), &v, (size_t)dims);
            free(valid);
            free(reals);
            return status;
        }
    }
    kind = cql_type_parts(type, bare, first, second);
    if (kind == 'l' || kind == 's') {
        /* [int n] then n [bytes]: a collection of the element type. */
        cql_reader_t r;
        long count, k;
        db_vector_t v;
        unsigned char *valid;
        long *integers;
        db_text_t *texts;
        buffer_t *parts;
        db_type_t element;
        cql_reader(&r, data, (size_t)n);
        count = cql_read_int(&r);
        if (r.bad || count < 0 || (size_t)count > (size_t)n) return DB_ERROR;
        element = cql_element_type(first);
        valid = (unsigned char *)calloc((size_t)count + 1, 1);
        integers = (long *)calloc((size_t)count + 1, sizeof(long));
        texts = (db_text_t *)calloc((size_t)count + 1, sizeof(db_text_t));
        parts = (buffer_t *)calloc((size_t)count + 1, sizeof(buffer_t));
        status = valid && integers && texts && parts ? DB_OK : DB_NOMEM;
        for (k = 0; status == DB_OK && k < count; k++) {
            const unsigned char *e;
            long len;
            len = cql_read_bytes(&r, &e);
            if (r.bad) {
                status = DB_ERROR;
                break;
            }
            valid[k] = len >= 0;
            if (len < 0) continue;
            if (element == DB_BINARY) {
                texts[k].data = (const char *)e;
                texts[k].size = (size_t)len;
                continue;
            }
            if (!cql_text_of(&parts[k], first, e, len, 0)) {
                status = DB_ERROR;
                break;
            }
            put_byte(&parts[k], 0);
            if (parts[k].failed) {
                status = DB_NOMEM;
                break;
            }
            parts[k].used--;
            if (element == DB_INTEGER) integers[k] = strtol((const char *)parts[k].data, NULL, 10);
            else if (element == DB_BOOLEAN) integers[k] = parts[k].data[0] == 't';
            texts[k].data = (const char *)parts[k].data;
            texts[k].size = parts[k].used;
        }
        if (status == DB_OK) {
            v.type = element;
            v.valid = valid;
            v.integers = integers;
            v.texts = texts;
            v.reals = NULL;
            status = db_bind_collection(stmt, i, (db_type_t)((kind == 'l' ? DB_ARRAY : DB_MULTISET) + element), &v,
                                        (size_t)count);
        }
        for (k = 0; parts && k < count; k++) pgtext_free(&parts[k]);
        free(valid);
        free(integers);
        free(texts);
        free(parts);
        return status;
    }
    if (kind == 'm') {
        /* A JSON object, its keys strings. */
        cql_reader_t r;
        long count, k;
        cql_reader(&r, data, (size_t)n);
        count = cql_read_int(&r);
        if (r.bad || count < 0) return DB_ERROR;
        put_byte(&text, '{');
        for (k = 0; k < count && !r.bad; k++) {
            const unsigned char *kd, *vd;
            long kn, vn;
            buffer_t key;
            kn = cql_read_bytes(&r, &kd);
            vn = cql_read_bytes(&r, &vd);
            if (r.bad || kn < 0) {
                r.bad = 1;
                break;
            }
            if (k) put_byte(&text, ',');
            memset(&key, 0, sizeof(key));
            if (!cql_text_of(&key, first, kd, kn, 0)) r.bad = 1;
            cql_json_string(&text, key.data ? (const char *)key.data : "", key.used);
            pgtext_free(&key);
            put_byte(&text, ':');
            if (vn < 0) put_bytes(&text, "null", 4);
            else if (!cql_text_of(&text, second, vd, vn, 1)) r.bad = 1;
        }
        put_byte(&text, '}');
        status = r.bad || text.failed ? DB_ERROR : db_bind_text(stmt, i, (const char *)text.data, text.used);
        pgtext_free(&text);
        return status;
    }
    if (!strcmp(bare, "blob")) return db_bind_blob(stmt, i, data, (size_t)n);
    if (!cql_text_of(&text, bare[0] ? bare : "text", data, n, 0)) {
        pgtext_free(&text);
        return DB_ERROR;
    }
    put_byte(&text, 0);
    if (text.failed) {
        pgtext_free(&text);
        return DB_NOMEM;
    }
    text.used--;
    if (!strcmp(bare, "int") || !strcmp(bare, "smallint") || !strcmp(bare, "tinyint"))
        status = db_bind_integer(stmt, i, strtol((const char *)text.data, NULL, 10));
    else if (!strcmp(bare, "bigint") || !strcmp(bare, "counter"))
        status = db_bind_bigint(stmt, i, (const char *)text.data);
    else if (!strcmp(bare, "boolean")) status = db_bind_boolean(stmt, i, text.data[0] == 't');
    else if (!strcmp(bare, "double") || !strcmp(bare, "float"))
        status = db_bind_double(stmt, i, strtod((const char *)text.data, NULL));
    else if (!strcmp(bare, "decimal") || !strcmp(bare, "varint"))
        status = db_bind_decimal(stmt, i, (const char *)text.data);
    else if (!strcmp(bare, "date") || !strcmp(bare, "time") || !strcmp(bare, "timestamp"))
        status = db_bind_untyped(stmt, i, (const char *)text.data, text.used);
    else status = db_bind_text(stmt, i, (const char *)text.data, text.used);
    pgtext_free(&text);
    return status;
}

/* ---- statements --------------------------------------------------------- */

static unsigned long cql_digest(const char *text)
{
    unsigned long h;
    h = 2166136261UL;
    for (; *text; text++) h = ((h ^ (unsigned char)*text) * 16777619UL) & 0xFFFFFFFFUL;
    return h;
}

/* The next word of q, lower case, into w[32]; what follows it. */
static const char *cql_word(const char *q, char *w)
{
    size_t i, k;
    for (i = 0; q[i] == ' ' || q[i] == '\t' || q[i] == '\n' || q[i] == '\r'; i++) {}
    for (k = 0; k < 31 && ((q[i] >= 'a' && q[i] <= 'z') || (q[i] >= 'A' && q[i] <= 'Z') || q[i] == '_' ||
                           (k && q[i] >= '0' && q[i] <= '9')); i++, k++)
        w[k] = (char)(q[i] >= 'A' && q[i] <= 'Z' ? q[i] + 32 : q[i]);
    w[k] = '\0';
    return q + i;
}

/* A name as CQL reads it ("Quoted" as written, others lower case) into
 * out[64]; what follows it. */
static const char *cql_name(const char *q, char *out)
{
    size_t k;
    while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
    k = 0;
    if (*q == '"') {
        for (q++; *q && k < 63; q++) {
            if (*q == '"') {
                if (q[1] != '"') {
                    q++;
                    break;
                }
                q++;
            }
            out[k++] = *q;
        }
    } else
        for (; ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_') &&
               k < 63; q++)
            out[k++] = (char)(*q >= 'A' && *q <= 'Z' ? *q + 32 : *q);
    out[k] = '\0';
    return q;
}

/* The keyspace and table a statement's columns and markers belong to. */
static void cql_table_of(client_t *c, db_stmt_t *stmt, char *keyspace, char *table)
{
    const char *info;
    info = db_cql_info(stmt, DB_CQL_TABLE);
    cql_line(info, 0, keyspace, 64);
    cql_line(info, 1, table, 64);
    if (!keyspace[0]) strcpy(keyspace, c->cql_keyspace);
}

/* Columns' or markers' metadata after the flags and count: the global
 * table spec, then each one's name and type. */
static void cql_specs(client_t *c, buffer_t *b, db_stmt_t *stmt, int markers)
{
    const char *types, *names;
    char keyspace[64], table[64];
    size_t count, i;
    types = db_cql_info(stmt, markers ? DB_CQL_MARKER_TYPES : DB_CQL_COLUMN_TYPES);
    names = markers ? db_cql_info(stmt, DB_CQL_MARKER_NAMES) : NULL;
    count = markers ? db_parameter_count(stmt) : db_column_count(stmt);
    cql_table_of(c, stmt, keyspace, table);
    cql_string(b, keyspace);
    cql_string(b, table);
    for (i = 0; i < count; i++) {
        char type[CQL_TYPE_ROOM], name[128];
        cql_line(types, i, type, sizeof(type));
        if (!type[0]) strcpy(type, markers ? "blob" : cql_type_of_sql(db_column_type(stmt, i)));
        if (markers) {
            cql_line(names, i, name, sizeof(name));
            if (!name[0]) sprintf(name, "p%lu", (unsigned long)i);
            cql_string(b, name);
        } else cql_string(b, db_column_name(stmt, i));
        cql_type_option(b, type);
    }
}

static void cql_pages_free(cql_pages_t *p)
{
    pgtext_free(&p->specs);
    pgtext_free(&p->rows);
    free(p->offsets);
    free(p);
}

/* A page of a result: up to page_size rows from where it is (all of
 * them for page_size <= 0); the result waits for the next while more
 * remain, and goes once it is all sent. */
static void cql_send_page(client_t *c, unsigned stream, cql_pages_t *e, long page_size, int no_metadata)
{
    size_t end, at;
    int more;
    cql_pages_t **link;
    end = page_size > 0 && e->count - e->at > (size_t)page_size ? e->at + (size_t)page_size : e->count;
    more = end < e->count;
    at = cql_begin(c, stream, CQLOP_RESULT);
    cql_int(&c->held, 0x0002);
    cql_int(&c->held, (no_metadata ? 0x0004 : 0x0001) | (more ? 0x0002 : 0));
    cql_int(&c->held, e->columns);
    if (more) {
        /* The paging state: the result, the statement's next row, the statement. */
        cql_int(&c->held, 16);
        put_int32(&c->held, (long)((e->id >> 16) >> 16));
        put_int32(&c->held, (long)(e->id & 0xFFFFFFFFUL));
        put_int32(&c->held, (long)(e->base + end));
        put_int32(&c->held, (long)e->digest);
    }
    if (!no_metadata) put_bytes(&c->held, e->specs.data, e->specs.used);
    cql_int(&c->held, (long)(end - e->at));
    put_bytes(&c->held, e->rows.data + e->offsets[e->at], e->offsets[end] - e->offsets[e->at]);
    cql_end(c, at);
    e->at = end;
    for (link = &c->cql_pages; *link && *link != e; link = &(*link)->next) {}
    if (!more) {
        if (*link) *link = e->next;
        cql_pages_free(e);
        return;
    }
    if (!*link) {
        /* Kept, newest first; past CQL_MAX_PAGED the oldest goes. */
        size_t n;
        cql_pages_t **last;
        e->next = c->cql_pages;
        c->cql_pages = e;
        for (n = 0, last = &c->cql_pages; *last; last = &(*last)->next)
            if (++n == CQL_MAX_PAGED && (*last)->next) {
                cql_pages_t *old;
                old = (*last)->next;
                (*last)->next = NULL;
                while (old) {
                    cql_pages_t *next;
                    next = old->next;
                    cql_pages_free(old);
                    old = next;
                }
                break;
            }
    }
}

/* What a statement of no rows answers: Set_keyspace for USE, Schema_change
 * for a change of the schema, Void for the rest. */
static void cql_no_rows(client_t *c, unsigned stream, db_stmt_t *stmt, const char *text)
{
    char word[32], what[32], name[64], keyspace[64], table[64];
    const char *rest;
    size_t at;
    rest = cql_word(text, word);
    at = cql_begin(c, stream, CQLOP_RESULT);
    if (!strcmp(word, "use")) {
        (void)cql_name(rest, name);
        strcpy(c->cql_keyspace, name[0] ? name : "public");
        cql_int(&c->held, 0x0003);
        cql_string(&c->held, c->cql_keyspace);
        cql_end(c, at);
        return;
    }
    if (strcmp(word, "create") && strcmp(word, "alter") && strcmp(word, "drop")) {
        cql_int(&c->held, 0x0001);
        cql_end(c, at);
        return;
    }
    rest = cql_word(rest, what);
    if (!strcmp(what, "custom")) rest = cql_word(rest, what);
    if (!strcmp(what, "or")) {
        rest = cql_word(rest, what);
        rest = cql_word(rest, what);
    }
    if (!strcmp(what, "function") || !strcmp(what, "aggregate")) {
        /* A function's or aggregate's change: its keyspace, its name and
         * its arguments' types (cql.c's routine_changed). Nothing made
         * (IF NOT EXISTS of one that is) or dropped: Void. */
        const char *info;
        char change[16], type[CQL_TYPE_ROOM];
        size_t count, i;
        info = db_cql_info(stmt, DB_CQL_TABLE);
        if (!info) {
            cql_int(&c->held, 0x0001);
            cql_end(c, at);
            return;
        }
        cql_line(info, 0, keyspace, 64);
        cql_line(info, 1, name, 64);
        cql_line(info, 2, change, sizeof(change));
        for (count = 0; ; count++) {
            const char *p;
            size_t line;
            for (p = info, line = 0; *p && line < count + 3; p++) if (*p == '\n') line++;
            if (line < count + 3) break;
        }
        cql_int(&c->held, 0x0005);
        cql_string(&c->held, !strcmp(word, "drop") ? "DROPPED" : change[0] ? "UPDATED" : "CREATED");
        cql_string(&c->held, !strcmp(what, "function") ? "FUNCTION" : "AGGREGATE");
        cql_string(&c->held, keyspace);
        cql_string(&c->held, name);
        cql_short(&c->held, (unsigned)count);
        for (i = 0; i < count; i++) {
            cql_line(info, i + 3, type, sizeof(type));
            cql_string(&c->held, type);
        }
        cql_end(c, at);
        return;
    }
    cql_int(&c->held, 0x0005);
    if (!strcmp(what, "keyspace") || !strcmp(what, "schema")) {
        const char *after;
        char peek[32];
        after = cql_word(rest, peek);
        if (!strcmp(peek, "if")) {
            after = cql_word(after, peek);
            if (!strcmp(peek, "not")) after = cql_word(after, peek);
            rest = after;
        }
        (void)cql_name(rest, name);
        cql_string(&c->held, !strcmp(word, "create") ? "CREATED" : !strcmp(word, "alter") ? "UPDATED" : "DROPPED");
        cql_string(&c->held, "KEYSPACE");
        cql_string(&c->held, name);
        cql_end(c, at);
        return;
    }
    cql_table_of(c, stmt, keyspace, table);
    if (!strcmp(what, "type")) {
        cql_string(&c->held, !strcmp(word, "create") ? "CREATED" : !strcmp(word, "alter") ? "UPDATED" : "DROPPED");
        cql_string(&c->held, "TYPE");
        cql_string(&c->held, keyspace);
        cql_string(&c->held, table);
    } else if (!strcmp(what, "table") || !strcmp(what, "columnfamily") || !strcmp(what, "materialized")) {
        /* A materialized view is a table to the protocol's version 4. */
        cql_string(&c->held, !strcmp(word, "create") ? "CREATED" : !strcmp(word, "alter") ? "UPDATED" : "DROPPED");
        cql_string(&c->held, "TABLE");
        cql_string(&c->held, keyspace);
        cql_string(&c->held, table);
    } else if (table[0]) {
        /* An index: its table changed. */
        cql_string(&c->held, "UPDATED");
        cql_string(&c->held, "TABLE");
        cql_string(&c->held, keyspace);
        cql_string(&c->held, table);
    } else {
        cql_string(&c->held, "UPDATED");
        cql_string(&c->held, "KEYSPACE");
        cql_string(&c->held, keyspace);
    }
    cql_end(c, at);
}

/* A statement that failed: one that met DB_BUSY waits for the transaction
 * holding what it needs (must_wait), and its frame runs again once that
 * ends, nothing sent; otherwise the error goes out. */
static void cql_failed(server_t *s, client_t *c, db_status_t status)
{
    int wait;
    wait = status == DB_BUSY ? must_wait(s, c) : 0;
    if (!wait) cql_db_error(s, c);
}

static void cql_unprepared(client_t *c, unsigned stream, const unsigned char *id, size_t n)
{
    size_t at;
    at = cql_begin(c, stream, CQLOP_ERROR);
    cql_int(&c->held, CQLE_UNPREPARED);
    cql_string(&c->held, "prepared statement not found; prepare it again");
    cql_short(&c->held, (unsigned)n);
    put_bytes(&c->held, id, n);
    cql_end(c, at);
}

/* A prepared statement the catalog changed under goes: its EXECUTE
 * answers UNPREPARED, and a driver prepares it again. */
static void cql_forget(client_t *c, cql_prepared_t *gone)
{
    cql_prepared_t **link;
    for (link = &c->cql_prepared; *link && *link != gone; link = &(*link)->next) {}
    if (!*link) return;
    *link = gone->next;
    db_finalize(gone->stmt);
    free(gone->text);
    free(gone);
}

static int cql_same_text(const char *a, const char *b)
{
    return (!a && !b) || (a && b && !strcmp(a, b));
}

/* Whether two preparations of a text describe their markers and columns
 * alike, so that a driver's metadata of one serves the other. */
static int cql_same_shape(db_stmt_t *a, db_stmt_t *b)
{
    size_t i;
    int what;
    for (what = 0; what < 4; what++)
        if (!cql_same_text(db_cql_info(a, what), db_cql_info(b, what))) return 0;
    if (db_parameter_count(a) != db_parameter_count(b) || db_column_count(a) != db_column_count(b)) return 0;
    for (i = 0; i < db_column_count(a); i++)
        if (strcmp(db_column_name(a, i), db_column_name(b, i)) || db_column_type(a, i) != db_column_type(b, i))
            return 0;
    return 1;
}

/* Runs a bound statement (p's, or one prepared for a QUERY) and answers
 * with its result, or the page of it the query asks for: 1; 0, nothing
 * sent, when p's statement must be prepared again (the catalog, or the
 * default schema, changed under it). */
static int cql_run(server_t *s, client_t *c, unsigned stream, db_stmt_t *stmt, const char *text,
                   const cql_query_t *q, cql_prepared_t *p)
{
    const db_batch_t *batch;
    db_status_t status;
    cql_pages_t *e;
    cql_codec_t *codecs;
    size_t i, r, skip, room;
    unsigned long digest;
    const char *types;
    digest = (cql_digest(text) ^ q->values) & 0xFFFFFFFFUL;
    skip = 0;
    if (q->state) {
        /* A page past the first: from the result kept, or the statement's
         * rows from where the state says. */
        unsigned long id;
        cql_pages_t *kept;
        if (q->state_size != 16 || get_int32(q->state + 12) != digest) {
            cql_error(c, stream, CQLE_PROTOCOL, "invalid value for the paging state");
            return 1;
        }
        id = ((get_int32(q->state) << 16) << 16) | get_int32(q->state + 4);
        skip = get_int32(q->state + 8);
        for (kept = c->cql_pages; kept; kept = kept->next)
            if (kept->id == id && kept->digest == digest && kept->base + kept->at == skip) {
                cql_send_page(c, stream, kept, q->page_size, q->skip_metadata);
                return 1;
            }
    }
    db_raw_doubles(stmt, 1);              /* Doubles as they are: no text to format and parse back. */
    db_cql_write_time(s->db, q->timestamped, q->time_high, q->time_low);
    status = db_execute(stmt);
    db_cql_write_time(s->db, 0, 0, 0);
    if (status != DB_OK) {
        db_reset(stmt);
        if (p && stale(s->db)) return 0;
        cql_failed(s, c, status);
        return 1;
    }
    if (!db_column_count(stmt)) {
        db_reset(stmt);
        cql_no_rows(c, stream, stmt, text);
        return 1;
    }
    e = (cql_pages_t *)calloc(1, sizeof(*e));
    room = 64;
    if (e) e->offsets = (size_t *)malloc(room * sizeof(size_t));
    if (!e || !e->offsets) {
        free(e);
        db_reset(stmt);
        cql_state_error(c, "53200", "out of memory");
        return 1;
    }
    e->digest = digest;
    e->base = skip;
    e->columns = (long)db_column_count(stmt);
    cql_specs(c, &e->specs, stmt, 0);
    types = db_cql_info(stmt, DB_CQL_COLUMN_TYPES);
    /* Each column's type, read once. */
    codecs = (cql_codec_t *)malloc(((size_t)e->columns + 1) * sizeof(*codecs));
    if (!codecs) e->rows.failed = 1;
    for (i = 0; codecs && i < (size_t)e->columns; i++) {
        char type[CQL_TYPE_ROOM];
        cql_line(types, i, type, sizeof(type));
        cql_codec(type[0] ? type : cql_type_of_sql(db_column_type(stmt, i)), &codecs[i]);
    }
    e->offsets[0] = 0;
    while (codecs && (status = db_next(stmt, &batch)) == DB_ROW) {
        for (r = 0; r < batch->row_count; r++) {
            if (skip) {
                skip--;
                continue;
            }
            for (i = 0; i < batch->column_count && i < (size_t)e->columns; i++) {
                const db_vector_t *v;
                char real[40];
                db_text_t view;
                v = &batch->columns[i];
                if (v->reals && !codecs[i].kind && (codecs[i].code == CQLT_DOUBLE || codecs[i].code == CQLT_FLOAT)) {
                    /* A double as it is, no text between. */
                    if (v->valid[r]) cql_real(&e->rows, codecs[i].code, v->reals[r]);
                    else cql_int(&e->rows, -1);
                    continue;
                }
                view.data = "";
                view.size = 0;
                if (v->texts) view = v->texts[r];
                else if (v->reals) {
                    sprintf(real, "%.17g", v->reals[r]);
                    view.data = real;
                    view.size = strlen(real);
                }
                cql_value(&e->rows, &codecs[i], v->type, v->valid[r] != 0, v->integers ? v->integers[r] : 0, &view);
            }
            if (e->count + 2 > room) {
                size_t *grown;
                grown = (size_t *)realloc(e->offsets, room * 2 * sizeof(size_t));
                if (!grown) {
                    e->rows.failed = 1;
                    break;
                }
                e->offsets = grown;
                room *= 2;
            }
            e->offsets[++e->count] = e->rows.used;
        }
        if (e->rows.failed) break;
    }
    db_reset(stmt);
    for (i = 0; codecs && i < (size_t)e->columns; i++) free(codecs[i].full);
    free(codecs);
    if (e->rows.failed || e->specs.failed) {
        cql_pages_free(e);
        cql_state_error(c, "53200", "out of memory");
        return 1;
    }
    if (status != DB_DONE) {
        cql_pages_free(e);
        cql_failed(s, c, status);
        return 1;
    }
    e->id = ++s->cql_page_ids;
    e->at = 0;
    cql_send_page(c, stream, e, q->page_size, q->skip_metadata);
    return 1;
}

/* The values and parameters after a QUERY's or EXECUTE's statement, bound
 * by the markers' types (by their names, with the names flag): 1, 0 for a
 * malformed frame, -1 with the error sent. */
static int cql_parameters(client_t *c, cql_reader_t *r, db_stmt_t *stmt, cql_query_t *q)
{
    const char *types, *names;
    size_t markers, i, k;
    int flags;
    memset(q, 0, sizeof(*q));
    (void)cql_read_short(r);                 /* The consistency: one node has it all. */
    flags = cql_read_byte(r);
    if (r->bad) return 0;
    q->skip_metadata = (flags & 0x02) != 0;
    types = db_cql_info(stmt, DB_CQL_MARKER_TYPES);
    names = db_cql_info(stmt, DB_CQL_MARKER_NAMES);
    markers = db_parameter_count(stmt);
    if (flags & 0x01) {
        unsigned count;
        count = cql_read_short(r);
        if (!(flags & 0x40) && count != markers) {
            char message[120];
            sprintf(message, "there were %lu markers(?) in CQL but %u bound variables", (unsigned long)markers, count);
            cql_error(c, c->cql_stream, CQLE_INVALID, message);
            return -1;
        }
        for (i = 0; i < count && !r->bad; i++) {
            const unsigned char *data;
            char *name;
            long n;
            char type[CQL_TYPE_ROOM], marker[128];
            int bound;
            name = flags & 0x40 ? cql_read_text(r, 0) : NULL;
            n = cql_read_bytes(r, &data);
            if (r->bad) {
                free(name);
                return 0;
            }
            {
                /* The values' digest: each one's length, then its bytes. */
                long b;
                q->values = ((q->values ^ (unsigned long)(n & 0xFF)) * 16777619UL) & 0xFFFFFFFFUL;
                for (b = 0; b < n; b++) q->values = ((q->values ^ data[b]) * 16777619UL) & 0xFFFFFFFFUL;
            }
            bound = 0;
            for (k = 0; k < markers; k++) {
                if (name) {
                    size_t m;
                    cql_line(names, k, marker, sizeof(marker));
                    for (m = 0; marker[m] && name[m] &&
                                tolower((unsigned char)marker[m]) == tolower((unsigned char)name[m]); m++) {}
                    if (marker[m] || name[m]) continue;
                } else if (k != i) continue;
                cql_line(types, k, type, sizeof(type));
                if (cql_bind(stmt, k + 1, type, data, n == -2 ? -1 : n) != DB_OK) {
                    char message[160];
                    sprintf(message, "invalid value for the bind variable %lu (%.60s)", (unsigned long)k,
                            type[0] ? type : "of no known type");
                    free(name);
                    cql_error(c, c->cql_stream, CQLE_INVALID, message);
                    return -1;
                }
                bound = 1;
            }
            if (name && !bound) {
                char message[120];
                sprintf(message, "no bind variable named %.60s", name);
                free(name);
                cql_error(c, c->cql_stream, CQLE_INVALID, message);
                return -1;
            }
            free(name);
        }
    } else if (markers) {
        char message[120];
        sprintf(message, "there were %lu markers(?) in CQL but 0 bound variables", (unsigned long)markers);
        cql_error(c, c->cql_stream, CQLE_INVALID, message);
        return -1;
    }
    q->page_size = flags & 0x04 ? cql_read_int(r) : 0;
    if (flags & 0x08) q->state_size = cql_read_bytes(r, &q->state);
    if (q->state_size < 0) q->state = NULL;
    if (flags & 0x10) (void)cql_read_short(r);
    if (flags & 0x20) {
        if (r->at + 8 > r->n) r->bad = 1;
        else {
            q->timestamped = 1;
            q->time_high = get_int32(r->p + r->at);
            q->time_low = get_int32(r->p + r->at + 4);
            r->at += 8;
        }
    }
    return r->bad ? 0 : 1;
}

/* A statement this connection prepared, by its text: its id is the
 * text's digest, so preparing it again finds it. NULL with the error. */
static cql_prepared_t *cql_prepare(server_t *s, client_t *c, const char *text)
{
    cql_prepared_t *p;
    unsigned long h1, h2;
    size_t i;
    for (p = c->cql_prepared; p; p = p->next)
        if (!strcmp(p->text, text)) return p;
    h1 = 2166136261UL;
    h2 = 5381UL;
    for (i = 0; text[i]; i++) {
        h1 = ((h1 ^ (unsigned char)text[i]) * 16777619UL) & 0xFFFFFFFFUL;
        h2 = ((h2 << 5) + h2 + (unsigned char)text[i]) & 0xFFFFFFFFUL;
    }
    p = (cql_prepared_t *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->text = copy_text(text, strlen(text));
    if (!p->text || db_prepare(s->db, text, &p->stmt) != DB_OK) {
        free(p->text);
        free(p);
        return NULL;
    }
    set_int32(p->id, h1);
    set_int32(p->id + 4, h2);
    set_int32(p->id + 8, (unsigned long)i);
    set_int32(p->id + 12, (unsigned long)c->pid & 0xFFFFFFFFUL);
    p->next = c->cql_prepared;
    c->cql_prepared = p;
    return p;
}

static cql_prepared_t *cql_find(client_t *c, const unsigned char *id, size_t n)
{
    cql_prepared_t *p;
    if (n != 16) return NULL;
    for (p = c->cql_prepared; p; p = p->next)
        if (!memcmp(p->id, id, 16)) return p;
    return NULL;
}

static int cql_control(server_t *s, const char *sql)
{
    db_stmt_t *control;
    int ok;
    if (db_prepare(s->db, sql, &control) != DB_OK) return 0;
    ok = db_execute(control) == DB_OK;
    db_finalize(control);
    return ok;
}

/* A BATCH: its statements in one transaction, all of them or none. */
/* The client's timestamp after a BATCH's statements, read ahead: its
 * statements write at it. */
static void cql_batch_time(cql_reader_t *r, unsigned count, cql_query_t *q)
{
    cql_reader_t ahead;
    unsigned k, v, values;
    int flags;
    ahead = *r;
    memset(q, 0, sizeof(*q));
    for (k = 0; k < count && !ahead.bad; k++) {
        long n;
        if (cql_read_byte(&ahead) == 0) n = cql_read_int(&ahead);
        else n = (long)cql_read_short(&ahead);
        if (ahead.bad || n < 0 || (size_t)n > ahead.n - ahead.at) return;
        ahead.at += (size_t)n;
        values = cql_read_short(&ahead);
        for (v = 0; v < values && !ahead.bad; v++) {
            n = cql_read_int(&ahead);
            if (n > 0) {
                if ((size_t)n > ahead.n - ahead.at) return;
                ahead.at += (size_t)n;
            }
        }
    }
    (void)cql_read_short(&ahead);
    flags = cql_read_byte(&ahead);
    if (flags & 0x10) (void)cql_read_short(&ahead);
    if (ahead.bad || !(flags & 0x20) || ahead.at + 8 > ahead.n) return;
    q->timestamped = 1;
    q->time_high = get_int32(ahead.p + ahead.at);
    q->time_low = get_int32(ahead.p + ahead.at + 4);
}

static void cql_batch(server_t *s, client_t *c, unsigned stream, cql_reader_t *r)
{
    unsigned count, k;
    int failed, unprepared;
    db_status_t status;
    db_error_t saved;
    const unsigned char *missing;
    unsigned char gone_id[16];
    unsigned missing_size;
    size_t values_at;
    int again;
    cql_query_t timing;
    (void)cql_read_byte(r);
    count = cql_read_short(r);
    if (r->bad) {
        cql_error(c, stream, CQLE_PROTOCOL, "a malformed BATCH");
        return;
    }
    cql_batch_time(r, count, &timing);
    if (db_in_transaction(s->db)) {
        cql_error(c, stream, CQLE_INVALID, "a BATCH cannot run inside a transaction block");
        return;
    }
    if (!cql_control(s, "BEGIN")) {
        cql_db_error(s, c);
        return;
    }
    failed = unprepared = 0;
    status = DB_OK;
    missing = NULL;
    missing_size = 0;
    memset(&saved, 0, sizeof(saved));
    for (k = 0; k < count && !failed && !r->bad; k++) {
        int kind;
        db_stmt_t *stmt;
        cql_prepared_t *p;
        char *text;
        unsigned values, v;
        const char *types;
        kind = cql_read_byte(r);
        stmt = NULL;
        text = NULL;
        p = NULL;
        if (kind == 0) {
            text = cql_read_text(r, 1);
            if (text && db_prepare(s->db, text, &stmt) != DB_OK) {
                failed = 1;
                saved = *db_last_error(s->db);
            }
        } else {
            unsigned idn;
            idn = cql_read_short(r);
            if (r->bad || idn > r->n - r->at) {
                r->bad = 1;
                break;
            }
            p = cql_find(c, r->p + r->at, idn);
            if (!p) {
                failed = unprepared = 1;
                missing = r->p + r->at;
                missing_size = idn;
            } else {
                stmt = p->stmt;
                (void)db_clear_bindings(stmt);
            }
            r->at += idn;
        }
        values = cql_read_short(r);
        values_at = r->at;
        for (again = 0; again < 2; again++) {
            r->at = values_at;
            types = stmt ? db_cql_info(stmt, DB_CQL_MARKER_TYPES) : NULL;
            for (v = 0; v < values && !r->bad; v++) {
                const unsigned char *data;
                long len;
                char type[CQL_TYPE_ROOM];
                len = cql_read_bytes(r, &data);
                if (failed || r->bad || !stmt) continue;
                cql_line(types, v, type, sizeof(type));
                if (cql_bind(stmt, v + 1, type, data, len == -2 ? -1 : len) != DB_OK) {
                    failed = 1;
                    saved = *db_last_error(s->db);
                }
            }
            if (failed || r->bad || !stmt) break;
            db_cql_write_time(s->db, timing.timestamped, timing.time_high, timing.time_low);
            status = db_execute(stmt);
            if (status == DB_OK) {
                const db_batch_t *ignored;
                while ((status = db_next(stmt, &ignored)) == DB_ROW) {}
                if (status == DB_DONE) status = DB_OK;
            }
            db_cql_write_time(s->db, 0, 0, 0);
            db_reset(stmt);
            if (status == DB_OK) break;
            if (p && stale(s->db)) {
                /* The catalog changed under it: prepared again, it runs as
                 * it is if it reads alike; otherwise UNPREPARED. */
                db_stmt_t *fresh;
                if (!again && db_prepare(s->db, p->text, &fresh) == DB_OK) {
                    if (cql_same_shape(p->stmt, fresh)) {
                        db_finalize(p->stmt);
                        p->stmt = stmt = fresh;
                        (void)db_clear_bindings(stmt);
                        continue;
                    }
                    db_finalize(fresh);
                }
                failed = unprepared = 1;
                memcpy(gone_id, p->id, 16);
                missing = gone_id;
                missing_size = 16;
                cql_forget(c, p);
                p = NULL;
                stmt = NULL;
                break;
            }
            failed = 1;
            saved = *db_last_error(s->db);
            break;
        }
        if (!p && stmt) db_finalize(stmt);
        free(text);
    }
    if (failed || r->bad) {
        /* A statement that waits does so before the changes are undone. */
        int wait;
        wait = !r->bad && status == DB_BUSY ? must_wait(s, c) : 0;
        (void)cql_control(s, "ROLLBACK");
        if (wait) return;
        if (r->bad) cql_error(c, stream, CQLE_PROTOCOL, "a malformed BATCH");
        else if (unprepared) cql_unprepared(c, stream, missing, missing_size);
        else cql_state_error(c, saved.sqlstate[0] ? saved.sqlstate : "XX000", saved.message);
        return;
    }
    if (!cql_control(s, "COMMIT")) {
        cql_db_error(s, c);
        return;
    }
    {
        size_t at;
        at = cql_begin(c, stream, CQLOP_RESULT);
        cql_int(&c->held, 0x0001);
        cql_end(c, at);
    }
}

/* Login done (trust, or a password that matched): the session logs in,
 * speaks CQL, and READY (AUTH_SUCCESS after a password) goes out. */
static void cql_login(server_t *s, client_t *c, unsigned stream, int password)
{
    db_status_t status;
    size_t at;
    c->login_pending = 0;
    c->auth = 0;
    status = db_session_login(s->db, c->user);
    strcpy(c->role, "dsadb");
    if (status == DB_OK) strcpy(c->role, c->user);
    else if (status != DB_NOT_FOUND || c->strict_login) {
        const db_error_t *e;
        e = db_last_error(s->db);
        cql_error(c, stream, CQLE_CREDENTIALS, e->message[0] ? e->message : "login failed");
        c->closing = 1;
        return;
    }
    if (db_set_setting(s->db, "language", "cql") != DB_OK) {
        cql_db_error(s, c);
        c->closing = 1;
        return;
    }
    db_note_event(s->db, DB_EVENT_SESSION);
    at = cql_begin(c, stream, password ? CQLOP_AUTH_SUCCESS : CQLOP_READY);
    if (password) cql_int(&c->held, -1);
    cql_end(c, at);
    /* Compression from the next frame on: drivers read this one plain. */
    c->cql_compressing = c->cql_compression != 0;
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: CQL, user %s\n", c->pid, c->user);
}

/* STARTUP: a session; then READY once it logs in (trust), or a password
 * asked for. */
static void cql_startup(server_t *s, client_t *c, unsigned stream, cql_reader_t *r)
{
    unsigned pairs, k;
    int method;
    size_t at;
    pairs = cql_read_short(r);
    for (k = 0; k < pairs && !r->bad; k++) {
        char *key, *value;
        key = cql_read_text(r, 0);
        value = cql_read_text(r, 0);
        if (key && value && !strcmp(key, "COMPRESSION")) {
            int which;
            which = cql_same(value, "lz4") ? 1 : cql_same(value, "snappy") ? 2 : 0;
            free(key);
            free(value);
            if (!which) {
                cql_error(c, stream, CQLE_PROTOCOL, "COMPRESSION takes lz4 or snappy");
                return;
            }
            c->cql_compression = which;
            continue;
        }
        if (key && value && !strcmp(key, "DRIVER_NAME")) {
            strncpy(c->application, value, sizeof(c->application) - 1);
            c->application[sizeof(c->application) - 1] = '\0';
        }
        free(key);
        free(value);
    }
    if (r->bad) {
        cql_error(c, stream, CQLE_PROTOCOL, "a malformed STARTUP");
        c->closing = 1;
        return;
    }
    if (s->options.require_tls && !c->tls) {
        cql_error(c, stream, CQLE_PROTOCOL, "the server requires TLS for CQL connections (--require-tls)");
        c->closing = 1;
        return;
    }
    if (db_session_new(s->db, &c->session) != DB_OK) {
        cql_error(c, stream, CQLE_OVERLOADED, "out of memory");
        c->closing = 1;
        return;
    }
    (void)db_session_set_pid(c->session, c->pid);
    c->startup = 0;
    strcpy(c->user, "dsadb");
    method = s->options.auth;
    if (method == DB_AUTH_TRUST) {
        /* The session logs in once the database is free (cql_messages). */
        c->login_pending = 1;
        c->cql_login_stream = stream;
        return;
    }
    c->auth = method;
    at = cql_begin(c, stream, CQLOP_AUTHENTICATE);
    cql_string(&c->held, "org.apache.cassandra.auth.PasswordAuthenticator");
    cql_end(c, at);
}

/* AUTH_RESPONSE: SASL PLAIN's token, authorization NUL user NUL password. */
static void cql_auth_response(server_t *s, client_t *c, unsigned stream, cql_reader_t *r)
{
    const unsigned char *token;
    const char *user, *password, *end;
    char *copy;
    long n;
    db_login_t *login;
    db_status_t status;
    n = cql_read_bytes(r, &token);
    if (r->bad || n < 2) {
        cql_error(c, stream, CQLE_PROTOCOL, "a malformed AUTH_RESPONSE");
        c->closing = 1;
        return;
    }
    copy = (char *)malloc((size_t)n + 1);
    if (!copy) {
        cql_error(c, stream, CQLE_OVERLOADED, "out of memory");
        c->closing = 1;
        return;
    }
    memcpy(copy, token, (size_t)n);
    copy[n] = '\0';
    end = copy + n;
    user = (const char *)memchr(copy, '\0', (size_t)n);
    password = user && user + 1 < end ? (const char *)memchr(user + 1, '\0', (size_t)(end - user - 1)) : NULL;
    if (!user || !password) {
        free(copy);
        cql_error(c, stream, CQLE_CREDENTIALS, "expected SASL PLAIN: authorization, user and password");
        c->closing = 1;
        return;
    }
    user++;
    password++;
    login = NULL;
    status = strlen(user) < sizeof(c->user) ? db_login_start(s->db, user, &login) : DB_DENIED;
    if (status == DB_OK) status = db_login_password(login, password);
    if (login) db_login_free(login);
    if (status != DB_OK) {
        char message[160];
        sprintf(message, "Provided username %.60s and/or password are incorrect", user);
        memset(copy, 0, (size_t)n);
        free(copy);
        cql_error(c, stream, CQLE_CREDENTIALS, message);
        c->closing = 1;
        return;
    }
    strcpy(c->user, user);
    memset(copy, 0, (size_t)n);
    free(copy);
    cql_login(s, c, stream, 1);
}

/* PREPARE's RESULT: the id, the markers, the columns. */
static void cql_prepared_result(client_t *c, unsigned stream, cql_prepared_t *p)
{
    size_t at;
    at = cql_begin(c, stream, CQLOP_RESULT);
    cql_int(&c->held, 0x0004);
    cql_short(&c->held, 16);
    put_bytes(&c->held, p->id, 16);
    /* The markers, with no partition key indexes: one node holds every token. */
    cql_int(&c->held, 0x0001);
    cql_int(&c->held, (long)db_parameter_count(p->stmt));
    cql_int(&c->held, 0);
    cql_specs(c, &c->held, p->stmt, 1);
    if (db_column_count(p->stmt)) {
        cql_int(&c->held, 0x0001);
        cql_int(&c->held, (long)db_column_count(p->stmt));
        cql_specs(c, &c->held, p->stmt, 0);
    } else {
        cql_int(&c->held, 0x0004);
        cql_int(&c->held, 0);
    }
    cql_end(c, at);
}

/* One frame's request. */
static void cql_request(server_t *s, client_t *c, unsigned stream, int opcode, const unsigned char *body, size_t n)
{
    cql_reader_t r;
    size_t at;
    cql_reader(&r, body, n);
    if (opcode == CQLOP_OPTIONS) {
        at = cql_begin(c, stream, CQLOP_SUPPORTED);
        cql_short(&c->held, 3);
        cql_string(&c->held, "CQL_VERSION");
        cql_short(&c->held, 1);
        cql_string(&c->held, "3.4.5");
        cql_string(&c->held, "COMPRESSION");
        cql_short(&c->held, 2);
        cql_string(&c->held, "lz4");
        cql_string(&c->held, "snappy");
        cql_string(&c->held, "PROTOCOL_VERSIONS");
        cql_short(&c->held, 1);
        cql_string(&c->held, "4/v4");
        cql_end(c, at);
        return;
    }
    if (c->startup) {
        if (opcode == CQLOP_STARTUP) cql_startup(s, c, stream, &r);
        else cql_error(c, stream, CQLE_PROTOCOL, "STARTUP comes first");
        return;
    }
    if (c->auth) {
        if (opcode == CQLOP_AUTH_RESPONSE) cql_auth_response(s, c, stream, &r);
        else {
            cql_error(c, stream, CQLE_PROTOCOL, "expected AUTH_RESPONSE");
            c->closing = 1;
        }
        return;
    }
    if (opcode == CQLOP_STARTUP || opcode == CQLOP_AUTH_RESPONSE) {
        cql_error(c, stream, CQLE_PROTOCOL, "the connection is ready already");
        return;
    }
    if (opcode == CQLOP_REGISTER) {
        /* Events: one node's schema and topology change only on its connections. */
        at = cql_begin(c, stream, CQLOP_READY);
        cql_end(c, at);
        return;
    }
    if (opcode == CQLOP_QUERY || opcode == CQLOP_PREPARE) {
        char *text;
        text = cql_read_text(&r, 1);
        if (!text) {
            cql_error(c, stream, CQLE_PROTOCOL, "a malformed request");
            return;
        }
        activity_start(s, c, 'Q', text, strlen(text));
        if (opcode == CQLOP_PREPARE) {
            cql_prepared_t *p;
            p = cql_prepare(s, c, text);
            if (p) cql_prepared_result(c, stream, p);
            else cql_db_error(s, c);
        } else {
            db_stmt_t *stmt;
            cql_query_t q;
            if (db_prepare(s->db, text, &stmt) != DB_OK) cql_db_error(s, c);
            else {
                switch (cql_parameters(c, &r, stmt, &q)) {
                case 1: (void)cql_run(s, c, stream, stmt, text, &q, NULL); break;
                case 0: cql_error(c, stream, CQLE_PROTOCOL, "malformed query parameters"); break;
                default: break;
                }
                db_finalize(stmt);
            }
        }
        free(text);
        return;
    }
    if (opcode == CQLOP_EXECUTE) {
        unsigned idn;
        int again;
        cql_prepared_t *p;
        cql_query_t q;
        idn = cql_read_short(&r);
        if (r.bad || idn > r.n - r.at) {
            cql_error(c, stream, CQLE_PROTOCOL, "a malformed request");
            return;
        }
        p = cql_find(c, r.p + r.at, idn);
        if (!p) {
            cql_unprepared(c, stream, r.p + r.at, idn);
            return;
        }
        r.at += idn;
        activity_start(s, c, 'Q', p->text, strlen(p->text));
        for (again = 0; again < 2; again++) {
            cql_reader_t values;
            db_stmt_t *fresh;
            values = r;
            (void)db_clear_bindings(p->stmt);
            switch (cql_parameters(c, &values, p->stmt, &q)) {
            case 1:
                if (cql_run(s, c, stream, p->stmt, p->text, &q, p)) return;
                break;
            case 0: cql_error(c, stream, CQLE_PROTOCOL, "malformed query parameters"); return;
            default: return;
            }
            /* The catalog or the default schema changed under it: prepared
             * again, it runs as it is when it reads and answers alike;
             * otherwise UNPREPARED, and the driver prepares it again. */
            if (!again && db_prepare(s->db, p->text, &fresh) == DB_OK) {
                if (cql_same_shape(p->stmt, fresh)) {
                    db_finalize(p->stmt);
                    p->stmt = fresh;
                    continue;
                }
                db_finalize(fresh);
            }
            break;
        }
        cql_unprepared(c, stream, p->id, 16);
        cql_forget(c, p);
        return;
    }
    if (opcode == CQLOP_BATCH) {
        activity_start(s, c, 'Q', "BATCH", 5);
        cql_batch(s, c, stream, &r);
        return;
    }
    cql_error(c, stream, CQLE_PROTOCOL, "this request is not supported");
}

/* A CQL connection's complete frames, as handle_messages does a
 * PostgreSQL connection's messages. */
static int cql_messages(server_t *s, client_t *c, int *budget)
{
    while (*budget > 0 && !c->closing) {
        size_t available, length, start;
        const unsigned char *p;
        int version, opcode, flags;
        unsigned stream;
        unsigned long serial;
        if (!c->startup && ((s->owner && s->owner != c) || c->waits_for || (s->draining && !c->in_transaction)))
            return 1;
        if (c->login_pending) {
            if (!use_session(s, c)) return 1;
            c->cql_stream = c->cql_login_stream;
            cql_login(s, c, c->cql_login_stream, 0);
            if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
            continue;
        }
        available = c->in.used - c->consumed;
        p = c->in.data + c->consumed;
        if (available < 9) return 1;
        version = p[0] & 0x7F;
        flags = p[1];
        stream = ((unsigned)p[2] << 8) | p[3];
        opcode = p[4];
        length = get_int32(p + 5);
        c->cql_stream = stream;
        if (length > CQL_MAX_FRAME) {
            cql_error(c, stream, CQLE_PROTOCOL, "the frame is too large");
            release_held(c);
            c->closing = 1;
            return 1;
        }
        if (available < 9 + length) return 1;
        (*budget)--;
        c->active = time(NULL);
        start = c->consumed;
        c->consumed += 9 + length;
        if (version != CQL_VERSION || (p[0] & 0x80)) {
            /* The answer a driver reads to try version 4: in the version it sent. */
            char message[120];
            size_t at;
            at = c->held.used;
            put_byte(&c->held, 0x80 | (version >= 1 && version <= 5 ? version : CQL_VERSION));
            put_byte(&c->held, 0);
            cql_short(&c->held, stream);
            put_byte(&c->held, CQLOP_ERROR);
            cql_int(&c->held, 0);
            cql_int(&c->held, CQLE_PROTOCOL);
            sprintf(message, "Invalid or unsupported protocol version (%d); supported versions are (4/v4)", version);
            cql_string(&c->held, message);
            if (!c->held.failed) set_int32(c->held.data + at + 5, (unsigned long)(c->held.used - at - 9));
            release_held(c);
            if (c->startup) c->closing = 1;
            continue;
        }
        if ((flags & 0x01) && !c->cql_compression) {
            cql_error(c, stream, CQLE_PROTOCOL, "a compressed frame, but STARTUP asked for no compression");
            release_held(c);
            continue;
        }
        if (c->session && !use_session(s, c)) {
            /* Its transaction could not come back (memory): later. */
            c->consumed = start;
            return 1;
        }
        serial = db_stream_serial(s->db);
        {
            const unsigned char *body;
            unsigned char *unpacked;
            size_t size;
            int unreadable;
            body = p + 9;
            size = length;
            unpacked = NULL;
            unreadable = 0;
            if (flags & 0x01) {
                /* LZ4's body starts with its size; Snappy's with a varint. */
                long full, got;
                if (c->cql_compression == 1) full = size >= 4 ? (long)get_int32(body) : -1;
                else full = db_snappy_length(body, size);
                got = -1;
                if (full >= 0 && (unsigned long)full <= CQL_MAX_FRAME) {
                    unpacked = (unsigned char *)malloc((size_t)full + 1);
                    if (unpacked)
                        got = c->cql_compression == 1 ? db_lz4_decompress(body + 4, size - 4, unpacked, (size_t)full) :
                              db_snappy_decompress(body, size, unpacked, (size_t)full);
                }
                if (got != full) {
                    cql_error(c, stream, CQLE_PROTOCOL,
                              unpacked || full < 0 || (unsigned long)full > CQL_MAX_FRAME ?
                              "a compressed frame that does not decompress" : "out of memory");
                    unreadable = 1;
                }
                body = unpacked;
                size = (size_t)full;
            }
            if (!unreadable && (flags & 0x04)) {
                /* A custom payload: a bytes map before the body, passed by. */
                cql_reader_t r;
                unsigned pairs, k;
                cql_reader(&r, body, size);
                pairs = cql_read_short(&r);
                for (k = 0; k < pairs && !r.bad; k++) {
                    const unsigned char *ignored;
                    char *key;
                    key = cql_read_text(&r, 0);
                    free(key);
                    (void)cql_read_bytes(&r, &ignored);
                }
                body += r.at;
                size -= r.at;
            }
            if (!unreadable) cql_request(s, c, stream, opcode, body, size);
            free(unpacked);
        }
        if (c->busy) {
            /* A statement waits for another transaction: the frame is read
             * again when that one ends. */
            c->busy = 0;
            c->consumed = start;
            c->rerun = 1;
            if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
            return 1;
        }
        if (c->session && !c->login_pending && !c->auth) {
            settle_owner(s, c);
            activity_end(s, c, 'Q');
        }
        c->wait_deadline = 0;
        if (db_stream_serial(s->db) != serial) sync_note(s, c);
        /* What it could read is on disk: a reply needs no wait. */
        disk_note(s, c, db_stream_serial(s->db) != serial);
        if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
    }
    return 1;
}

/* A CQL connection's first byte, before it is read: a TLS handshake
 * record starts TLS on it, with the server's certificate. */
static void cql_sniff(server_t *s, client_t *c)
{
#ifdef DSADB_TLS
    unsigned char first;
    ssize_t n;
    if (!s->tls) {
        c->cql_sniffed = 1;
        return;
    }
    n = recv(c->fd, &first, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    c->cql_sniffed = 1;
    if (n != 1 || first != 0x16) return;
    ERR_clear_error();
    c->ssl = SSL_new(s->tls);
    if (!c->ssl || SSL_set_fd(c->ssl, c->fd) != 1) {
        if (c->ssl) SSL_free(c->ssl);
        c->ssl = NULL;
        c->closing = 2;
        return;
    }
    SSL_set_accept_state(c->ssl);
    c->tls_handshake = 1;
#else
    (void)s;
    c->cql_sniffed = 1;
#endif
}

static void cql_client_free(client_t *c)
{
    while (c->cql_prepared) {
        cql_prepared_t *p;
        p = c->cql_prepared;
        c->cql_prepared = p->next;
        db_finalize(p->stmt);
        free(p->text);
        free(p);
    }
    while (c->cql_pages) {
        cql_pages_t *e;
        e = c->cql_pages;
        c->cql_pages = e->next;
        cql_pages_free(e);
    }
}
