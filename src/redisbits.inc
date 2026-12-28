/* Redis's bitmaps and HyperLogLogs (rediswire.inc includes this file).
 * Both are strings, read and written whole as Redis keeps them: a bit's
 * offset counts from the first byte's most significant bit, and a
 * HyperLogLog is Redis's own encoding of one (hyperloglog.c), byte for
 * byte, so GET answers what redis-server would hold. */

/* ---- bitmaps ------------------------------------------------------------------------------------ */

#define RD_LONG_BITS ((int)(sizeof(long) * CHAR_BIT))

/* b grown with zero bytes to n bytes at least: DB_NOMEM out of memory. */
static db_status_t rd_bytes_zero_to(rd_bytes_t *b, size_t n)
{
    static const char zeros[4096];
    while (b->n < n && !b->failed) rd_bytes_add(b, zeros, n - b->n < sizeof(zeros) ? n - b->n : sizeof(zeros));
    return b->failed ? DB_NOMEM : DB_OK;
}

/* A bit offset as Redis reads one (getBitOffsetFromArgument): an integer
 * of no sign, #n for n fields of bits each where hash allows it, inside
 * the largest string (2^32 bits); 0 with the error answered. */
static int rd_bit_offset(client_t *c, const rd_arg_t *a, int hash, int bits, unsigned long *out)
{
    long v;
    size_t use;
    unsigned long at;
    use = hash && bits > 0 && a->n && a->p[0] == '#';
    if (!rd_long(a->p + use, a->n - use, &v) || v < 0 ||
        (use && (unsigned long)v > ULONG_MAX / (unsigned long)bits)) {
        rd_error(c, "ERR bit offset is not an integer or out of range");
        return 0;
    }
    at = (unsigned long)v * (use ? (unsigned long)bits : 1UL);
    if (at >> 3 >= RD_MAX_BULK) {
        rd_error(c, "ERR bit offset is not an integer or out of range");
        return 0;
    }
    *out = at;
    return 1;
}

/* The bits set in a byte. */
static unsigned long rd_popcount8(unsigned v)
{
    unsigned long count;
    for (count = 0; v; v &= v - 1) count++;
    return count;
}

/* The bits set in n bytes, a word at a time. */
static unsigned long rd_popcount(const unsigned char *p, size_t n)
{
    const unsigned long m1 = ~0UL / 255 * 0x55, m2 = ~0UL / 255 * 0x33, m4 = ~0UL / 255 * 0x0f, h01 = ~0UL / 255;
    unsigned long count, w;
    size_t i;
    count = 0;
    for (i = 0; i + sizeof(w) <= n; i += sizeof(w)) {
        memcpy(&w, p + i, sizeof(w));
        w -= (w >> 1) & m1;
        w = (w & m2) + ((w >> 2) & m2);
        w = (w + (w >> 4)) & m4;
        count += (w * h01) >> ((sizeof(w) - 1) * CHAR_BIT);
    }
    for (; i < n; i++) count += rd_popcount8(p[i]);
    return count;
}

/* SETBIT key offset value: the bit's old value; the string made, or grown
 * with zero bytes, to hold it, and written only when that changed it. */
static db_status_t rd_setbit(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    unsigned long offset;
    size_t byte;
    long on;
    int found, shift, old;
    if (!rd_bit_offset(x->c, &x->argv[2], 0, 0, &offset)) return DB_OK;
    if (!rd_long(x->argv[3].p, x->argv[3].n, &on) || (on & ~1L)) {
        rd_error(x->c, "ERR bit is not an integer or out of range");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        byte = (size_t)(offset >> 3);
        shift = 7 - (int)(offset & 7);
        old = byte < k.value.n ? ((unsigned char)k.value.p[byte] >> shift) & 1 : 0;
        if (!found || byte >= k.value.n || old != (int)on) {
            status = rd_bytes_zero_to(&k.value, byte + 1);
            if (status == DB_OK) {
                ((unsigned char *)k.value.p)[byte] =
                    (unsigned char)(((unsigned char)k.value.p[byte] & ~(1 << shift)) | (int)on << shift);
                status = rd_write_string(x->s, x->c, x->db, &x->argv[1], k.value.p, k.value.n, found ? -2 : -1);
            }
        }
        if (status == DB_OK) rd_int(x->c, old);
    }
    rd_key_free(&k);
    return status;
}

/* GETBIT key offset: 0 past the string's end, or for no key. */
static db_status_t rd_getbit(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    unsigned long offset;
    int found;
    if (!rd_bit_offset(x->c, &x->argv[2], 0, 0, &offset)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0)
        rd_int(x->c, found && (offset >> 3) < k.value.n ?
                         ((unsigned char)k.value.p[offset >> 3] >> (7 - (int)(offset & 7))) & 1 : 0);
    rd_key_free(&k);
    return status;
}

/* start and end of BITCOUNT's and BITPOS's ranges at argv[at] and on (and
 * BYTE or BIT at argv[unit], when unit): from the end when negative, then
 * kept inside the string (of total bytes); bit ranges' masks of the bits
 * outside them in their first and last bytes. 0 with the error answered. */
static int rd_bit_range(rd_ctx_t *x, size_t at, int has_end, size_t unit, long total, long *start, long *end,
                        int *isbit, unsigned *first, unsigned *last)
{
    if (!rd_arg_long(x->c, &x->argv[at], start)) return 0;
    *isbit = 0;
    if (unit) {
        *isbit = rd_is(&x->argv[unit], "BIT");
        if (!*isbit && !rd_is(&x->argv[unit], "BYTE")) {
            rd_error(x->c, "ERR syntax error");
            return 0;
        }
    }
    if (has_end && !rd_arg_long(x->c, &x->argv[at + 1], end)) return 0;
    if (!has_end) *end = total - 1;
    if (*isbit) total *= 8;
    if (*start < 0) *start += total;
    if (*end < 0) *end += total;
    if (*start < 0) *start = 0;
    if (*end < 0) *end = 0;
    if (*end >= total) *end = total - 1;
    *first = *last = 0;
    if (*isbit && *start <= *end) {
        *first = ~((1U << (8 - (*start & 7))) - 1) & 0xFF;
        *last = (1U << (7 - (*end & 7))) - 1;
        *start >>= 3;
        *end >>= 3;
    }
    return 1;
}

/* BITCOUNT key [start end [BYTE|BIT]], as Redis 7.0 counts: the key read
 * before the range (none: 0 whatever the range), two negative bounds the
 * wrong way round 0 before the unit is read. */
static db_status_t rd_bitcount(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long start, end;
    unsigned first, last;
    int found, isbit;
    const unsigned char *p;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found <= 0) {
        if (!found) rd_int(x->c, 0);
        rd_key_free(&k);
        return status;
    }
    p = (const unsigned char *)k.value.p;
    if (x->argc == 4 || x->argc == 5) {
        long a, b;
        if (!rd_arg_long(x->c, &x->argv[2], &a) || !rd_arg_long(x->c, &x->argv[3], &b)) {
            rd_key_free(&k);
            return DB_OK;
        }
        if (a < 0 && b < 0 && a > b) {
            rd_int(x->c, 0);
            rd_key_free(&k);
            return DB_OK;
        }
        if (!rd_bit_range(x, 2, 1, x->argc == 5 ? 4 : 0, (long)k.value.n, &start, &end, &isbit, &first, &last)) {
            rd_key_free(&k);
            return DB_OK;
        }
    } else if (x->argc == 2) {
        start = 0;
        end = (long)k.value.n - 1;
        first = last = 0;
    } else {
        rd_error(x->c, "ERR syntax error");
        rd_key_free(&k);
        return DB_OK;
    }
    if (start > end) rd_int(x->c, 0);
    else {
        unsigned long count;
        count = rd_popcount(p + start, (size_t)(end - start + 1));
        count -= rd_popcount8(p[start] & first) + rd_popcount8(p[end] & last);
        rd_int(x->c, (long)count);
    }
    rd_key_free(&k);
    return DB_OK;
}

/* BITPOS key bit [start [end [BYTE|BIT]]]: the first bit of that value in
 * the range; none, -1, but for 0 past a range with no end given: the
 * first bit after it (the string reads as zeros past its end). No key: 0
 * for 0, -1 for 1, the range not read. */
static db_status_t rd_bitpos(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long bit, start, end;
    unsigned first, last;
    int found, isbit;
    const unsigned char *p;
    if (!rd_arg_long(x->c, &x->argv[2], &bit)) return DB_OK;
    if (bit != 0 && bit != 1) {
        rd_error(x->c, "ERR The bit argument must be 1 or 0.");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found <= 0) {
        if (!found) rd_int(x->c, bit ? -1 : 0);
        rd_key_free(&k);
        return status;
    }
    p = (const unsigned char *)k.value.p;
    first = last = 0;
    if (x->argc >= 4 && x->argc <= 6) {
        if (!rd_bit_range(x, 3, x->argc >= 5, x->argc == 6 ? 5 : 0, (long)k.value.n, &start, &end, &isbit, &first,
                          &last)) {
            rd_key_free(&k);
            return DB_OK;
        }
    } else if (x->argc == 3) {
        start = 0;
        end = (long)k.value.n - 1;
    } else {
        rd_error(x->c, "ERR syntax error");
        rd_key_free(&k);
        return DB_OK;
    }
    if (start > end) rd_int(x->c, -1);
    else {
        /* Bit positions lo..hi: the edge bytes' masked bits left out. */
        unsigned long i, lo, hi;
        long at;
        lo = (unsigned long)start * 8;
        hi = (unsigned long)end * 8 + 7;
        while (first & (0x80U >> (lo & 7))) lo++;
        while (last & (0x80U >> (hi & 7))) hi--;
        at = -1;
        for (i = lo; i <= hi;) {
            if (!(i & 7) && i + 7 <= hi && p[i >> 3] == (bit ? 0x00 : 0xFF)) {
                i += 8;
                continue;
            }
            if ((long)((p[i >> 3] >> (7 - (i & 7))) & 1) == bit) {
                at = (long)i;
                break;
            }
            i++;
        }
        if (at < 0 && !bit && x->argc < 5) at = (long)hi + 1;
        rd_int(x->c, at);
    }
    rd_key_free(&k);
    return DB_OK;
}

/* BITOP AND|OR|XOR|NOT destkey key [key ...]: the source strings, zeros
 * past their ends, combined to the longest's length and written to destkey
 * (whatever it held, its deadline gone); all empty, destkey removed. */
static db_status_t rd_bitop(rd_ctx_t *x)
{
    rd_key_t *in, d;
    db_status_t status;
    size_t i, j, keys, longest;
    unsigned char *out;
    int op;
    op = rd_is(&x->argv[1], "AND") ? '&' : rd_is(&x->argv[1], "OR") ? '|' : rd_is(&x->argv[1], "XOR") ? '^' :
         rd_is(&x->argv[1], "NOT") ? '~' : 0;
    if (!op) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    if (op == '~' && x->argc != 4) {
        rd_error(x->c, "ERR BITOP NOT must be called with a single source key.");
        return DB_OK;
    }
    keys = x->argc - 3;
    in = (rd_key_t *)calloc(keys, sizeof(rd_key_t));
    if (!in) return DB_NOMEM;
    out = NULL;
    longest = 0;
    status = DB_OK;
    for (i = 0; i < keys; i++) {
        int found;
        found = rd_want(x, &x->argv[3 + i], RK_STRING, &in[i], &status);
        if (found < 0) {
            keys = i + 1;
            goto done;
        }
        if (in[i].value.n > longest) longest = in[i].value.n;
    }
    if (longest) {
        out = (unsigned char *)malloc(longest);
        if (!out) {
            status = DB_NOMEM;
            goto done;
        }
        for (j = 0; j < longest; j++) {
            unsigned v;
            v = j < in[0].value.n ? (unsigned char)in[0].value.p[j] : 0;
            if (op == '~') v = ~v & 0xFF;
            for (i = 1; i < keys; i++) {
                unsigned b;
                b = j < in[i].value.n ? (unsigned char)in[i].value.p[j] : 0;
                if (op == '&') v &= b;
                else if (op == '|') v |= b;
                else v ^= b;
            }
            out[j] = (unsigned char)v;
        }
    }
    status = rd_lookup(x->s, x->c, x->db, &x->argv[2], &d);
    rd_key_free(&d);
    if (status == DB_OK && longest)
        status = rd_put_string(x, &x->argv[2], (const char *)out, longest, -1, d.kind);
    else if (status == DB_OK && d.kind) status = rd_remove(x->s, x->c, x->db, &x->argv[2], d.kind);
    if (status == DB_OK) rd_int(x->c, (long)longest);
done:
    for (i = 0; i < keys; i++) rd_key_free(&in[i]);
    free(in);
    free(out);
    return status;
}

/* ---- BITFIELD ----------------------------------------------------------------------------------- */

typedef struct rd_bf_op {
    unsigned long offset;
    long value;
    int op;                        /* 'g' GET, 's' SET, 'i' INCRBY. */
    int how;                       /* OVERFLOW's: 'w' WRAP, 's' SAT, 'f' FAIL. */
    int bits, sign;
} rd_bf_op_t;

/* A long's bits as an unsigned long's, read back (two's complement, no
 * overflow on the way). */
static long rd_signed_of(unsigned long u)
{
    return u <= (unsigned long)LONG_MAX ? (long)u : -(long)(~u) - 1;
}

/* A negative long's magnitude. */
static unsigned long rd_magnitude(long v)
{
    return (unsigned long)(-(v + 1)) + 1UL;
}

/* bits bits at offset of p (zeros past its n bytes), the first the most
 * significant. */
static unsigned long rd_bf_get(const unsigned char *p, size_t n, unsigned long offset, int bits)
{
    unsigned long v;
    int i;
    for (v = 0, i = 0; i < bits; i++, offset++)
        v = v << 1 | ((offset >> 3) < n ? ((unsigned long)p[offset >> 3] >> (7 - (offset & 7))) & 1UL : 0UL);
    return v;
}

static void rd_bf_put(unsigned char *p, unsigned long offset, int bits, unsigned long v)
{
    int i;
    for (i = 0; i < bits; i++, offset++) {
        unsigned shift;
        shift = 7U - (unsigned)(offset & 7);
        p[offset >> 3] = (unsigned char)((p[offset >> 3] & ~(1U << shift)) | (unsigned)(v >> (bits - 1 - i) & 1UL)
                                                                                << shift);
    }
}

/* value plus incr as an unsigned field of bits: 0 when it fits, 1 past
 * the top, -1 below 0, with *limit what WRAP (the sum's low bits) or SAT
 * leaves (checkUnsignedBitfieldOverflow). */
static int rd_bf_unsigned(unsigned long value, long incr, int bits, int how, unsigned long *limit)
{
    unsigned long max;
    int r;
    max = bits >= RD_LONG_BITS ? ~0UL : (1UL << bits) - 1;
    r = 0;
    if (value > max || (incr > 0 && (unsigned long)incr > max - value)) r = 1;
    else if (incr < 0 && rd_magnitude(incr) > value) r = -1;
    if (r && how == 'w') *limit = (value + (unsigned long)incr) & max;
    else if (r && how == 's') *limit = r > 0 ? max : 0;
    return r;
}

/* The same for a signed field (checkSignedBitfieldOverflow): WRAP the
 * sum's low bits, their sign carried up. */
static int rd_bf_signed(long value, long incr, int bits, int how, long *limit)
{
    long max, min;
    int r;
    max = bits >= RD_LONG_BITS ? LONG_MAX : (long)((1UL << (bits - 1)) - 1);
    min = -max - 1;
    r = 0;
    if (value > max) r = 1;
    else if (value < min) r = -1;
    else if (incr > 0 && (unsigned long)incr > (unsigned long)max - (unsigned long)value) r = 1;
    else if (incr < 0 && rd_magnitude(incr) > (unsigned long)value - (unsigned long)min) r = -1;
    if (r && how == 'w') {
        unsigned long sum;
        sum = (unsigned long)value + (unsigned long)incr;
        if (bits < RD_LONG_BITS)
            sum = sum & 1UL << (bits - 1) ? sum | ~0UL << bits : sum & ~(~0UL << bits);
        *limit = rd_signed_of(sum);
    } else if (r && how == 's') *limit = r > 0 ? max : min;
    return r;
}

/* BITFIELD key [GET type offset | [OVERFLOW WRAP|SAT|FAIL] SET type offset
 * value | INCRBY type offset increment ...], and BITFIELD_RO of GETs:
 * every operation read before any runs; a write makes the string, or
 * grows it with zero bytes, to the last bit a write reaches, even one
 * that FAIL then stops. Types i1 to i64, u1 to u63 (where a long has 64
 * bits). */
static db_status_t rd_bitfield(rd_ctx_t *x)
{
    rd_bf_op_t *ops;
    rd_key_t k;
    db_status_t status;
    size_t i, j, count;
    unsigned long reach;
    int how, writes, found;
    ops = (rd_bf_op_t *)malloc((x->argc / 2 + 1) * sizeof(rd_bf_op_t));
    if (!ops) return DB_NOMEM;
    count = 0;
    how = 'w';
    writes = 0;
    reach = 0;
    for (j = 2; j < x->argc; j++) {
        size_t left;
        rd_bf_op_t *o;
        long bits;
        left = x->argc - j - 1;
        o = &ops[count];
        if (rd_is(&x->argv[j], "GET") && left >= 2) o->op = 'g';
        else if (rd_is(&x->argv[j], "SET") && left >= 3) o->op = 's';
        else if (rd_is(&x->argv[j], "INCRBY") && left >= 3) o->op = 'i';
        else if (rd_is(&x->argv[j], "OVERFLOW") && left >= 1) {
            j++;
            how = rd_is(&x->argv[j], "WRAP") ? 'w' : rd_is(&x->argv[j], "SAT") ? 's' :
                  rd_is(&x->argv[j], "FAIL") ? 'f' : 0;
            if (!how) {
                rd_error(x->c, "ERR Invalid OVERFLOW type specified");
                free(ops);
                return DB_OK;
            }
            continue;
        } else {
            rd_error(x->c, "ERR syntax error");
            free(ops);
            return DB_OK;
        }
        o->sign = x->argv[j + 1].n ? x->argv[j + 1].p[0] == 'i' : 0;
        if (!x->argv[j + 1].n || (x->argv[j + 1].p[0] != 'i' && x->argv[j + 1].p[0] != 'u') ||
            !rd_long(x->argv[j + 1].p + 1, x->argv[j + 1].n - 1, &bits) || bits < 1 ||
            bits > RD_LONG_BITS - !o->sign) {
            rd_error(x->c, "ERR Invalid bitfield type. Use something like i16 u8. Note that u64 is not supported "
                     "but i64 is.");
            free(ops);
            return DB_OK;
        }
        o->bits = (int)bits;
        if (!rd_bit_offset(x->c, &x->argv[j + 2], 1, o->bits, &o->offset)) {
            free(ops);
            return DB_OK;
        }
        o->value = 0;
        if (o->op != 'g') {
            writes = 1;
            if (reach < o->offset + (unsigned long)o->bits - 1) reach = o->offset + (unsigned long)o->bits - 1;
            if (!rd_arg_long(x->c, &x->argv[j + 3], &o->value)) {
                free(ops);
                return DB_OK;
            }
        }
        o->how = how;
        count++;
        j += o->op == 'g' ? 2 : 3;
    }
    if (writes && rd_is(&x->argv[0], "BITFIELD_RO")) {
        rd_error(x->c, "ERR BITFIELD_RO only supports the GET subcommand");
        free(ops);
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0 && writes) status = rd_bytes_zero_to(&k.value, (size_t)(reach >> 3) + 1);
    if (found >= 0 && status == DB_OK) {
        unsigned char *p;
        p = (unsigned char *)k.value.p;
        rd_array(x->c, count);
        for (i = 0; i < count; i++) {
            const rd_bf_op_t *o;
            unsigned long u;
            o = &ops[i];
            u = rd_bf_get(p, k.value.n, o->offset, o->bits);
            if (o->sign) {
                long old, now, limit;
                int r;
                if (o->bits < RD_LONG_BITS && u & 1UL << (o->bits - 1)) u |= ~0UL << o->bits;
                old = rd_signed_of(u);
                if (o->op == 'g') {
                    rd_int(x->c, old);
                    continue;
                }
                limit = 0;
                r = o->op == 'i' ? rd_bf_signed(old, o->value, o->bits, o->how, &limit) :
                    rd_bf_signed(o->value, 0, o->bits, o->how, &limit);
                now = r ? limit : o->op == 'i' ? old + o->value : o->value;
                if (r && o->how == 'f') rd_null(x->c);
                else {
                    rd_int(x->c, o->op == 'i' ? now : old);
                    rd_bf_put(p, o->offset, o->bits, (unsigned long)now);
                }
            } else {
                unsigned long now, limit;
                int r;
                if (o->op == 'g') {
                    rd_int(x->c, (long)u);
                    continue;
                }
                limit = 0;
                r = o->op == 'i' ? rd_bf_unsigned(u, o->value, o->bits, o->how, &limit) :
                    rd_bf_unsigned((unsigned long)o->value, 0, o->bits, o->how, &limit);
                now = r ? limit : o->op == 'i' ? u + (unsigned long)o->value : (unsigned long)o->value;
                if (r && o->how == 'f') rd_null(x->c);
                else {
                    rd_int(x->c, (long)(o->op == 'i' ? now : u));
                    rd_bf_put(p, o->offset, o->bits, now);
                }
            }
        }
        if (writes)
            status = rd_write_string(x->s, x->c, x->db, &x->argv[1], k.value.p ? k.value.p : "", k.value.n,
                                     found ? -2 : -1);
    }
    rd_key_free(&k);
    free(ops);
    return status;
}

/* ---- HyperLogLog -------------------------------------------------------------------------------- */

/* Redis's layout: "HYLL", the encoding (0 dense, 1 sparse), three unused
 * bytes, the cached count (8 bytes, little-endian; bit 7 of the last set
 * when it is stale), then 16384 registers of 6 bits each (dense) or the
 * sparse opcodes: ZERO 00xxxxxx (1 to 64 zero registers), XZERO 01xxxxxx
 * yyyyyyyy (1 to 16384), VAL 1vvvvvxx (1 to 4 registers of 1 to 32). */
#define RD_HLL_REGISTERS 16384
#define RD_HLL_Q 50
#define RD_HLL_HEADER 16
#define RD_HLL_DENSE (RD_HLL_HEADER + RD_HLL_REGISTERS * 6 / 8)
#define RD_HLL_SPARSE_MAX 3000       /* hll-sparse-max-bytes, CONFIG SET's. */

static const char *rd_hll_invalid = "INVALIDOBJ Corrupted HLL object detected";

/* A HyperLogLog being changed: zero bytes past n, 8 at least. */
typedef struct rd_hll {
    unsigned char *p;
    size_t n, cap;
} rd_hll_t;

static int rd_hll_reserve(rd_hll_t *h, size_t need)
{
    unsigned char *grown;
    if (need + 8 <= h->cap) return 1;
    grown = (unsigned char *)realloc(h->p, need + 64);
    if (!grown) return 0;
    memset(grown + h->cap, 0, need + 64 - h->cap);
    h->p = grown;
    h->cap = need + 64;
    return 1;
}

/* h a copy of the string v, or (v NULL) a new HyperLogLog: one XZERO
 * opcode for all the registers. 0 out of memory. */
static int rd_hll_load(rd_hll_t *h, const rd_bytes_t *v)
{
    memset(h, 0, sizeof(*h));
    if (!rd_hll_reserve(h, v ? v->n : RD_HLL_HEADER + 2)) return 0;
    if (v) {
        memcpy(h->p, v->p, v->n);
        h->n = v->n;
        return 1;
    }
    memcpy(h->p, "HYLL\1", 5);
    h->p[16] = 0x7f;
    h->p[17] = 0xff;
    h->n = RD_HLL_HEADER + 2;
    return 1;
}

/* A string that is a HyperLogLog (isHLLObjectOrReply); the error answered
 * when not. */
static int rd_hll_is(client_t *c, const rd_bytes_t *v)
{
    const unsigned char *p;
    p = (const unsigned char *)v->p;
    if (v->n < RD_HLL_HEADER || memcmp(p, "HYLL", 4) || p[4] > 1 || (!p[4] && v->n != RD_HLL_DENSE)) {
        rd_error(c, "WRONGTYPE Key is not a valid HyperLogLog string value.");
        return 0;
    }
    return 1;
}

static int rd_hz(const unsigned char *p)
{
    return (*p & 0xc0) == 0;
}

static int rd_hxz(const unsigned char *p)
{
    return (*p & 0xc0) == 0x40;
}

/* An XZERO's run; past end, its second byte reads 0. */
static long rd_hxz_len(const unsigned char *p, const unsigned char *end)
{
    return ((long)(*p & 0x3f) << 8 | (p + 1 < end ? p[1] : 0)) + 1;
}

static void rd_hv_set(unsigned char *p, long value, long len)
{
    *p = (unsigned char)(((value - 1) << 2 | (len - 1)) | 0x80);
}

static void rd_hz_set(unsigned char *p, long len)
{
    *p = (unsigned char)(len - 1);
}

static void rd_hxz_set(unsigned char *p, long len)
{
    p[0] = (unsigned char)((len - 1) >> 8 | 0x40);
    p[1] = (unsigned char)((len - 1) & 0xff);
}

/* Dense register i (reading the byte after the last register's). */
static int rd_hll_get(const unsigned char *r, long i)
{
    unsigned long byte, fb;
    byte = (unsigned long)i * 6 / 8;
    fb = (unsigned long)i * 6 & 7;
    return (int)(((unsigned long)r[byte] >> fb | (unsigned long)r[byte + 1] << (8 - fb)) & 63);
}

static void rd_hll_put(unsigned char *r, long i, int v)
{
    unsigned long byte, fb;
    byte = (unsigned long)i * 6 / 8;
    fb = (unsigned long)i * 6 & 7;
    r[byte] = (unsigned char)(((unsigned long)r[byte] & ~(63UL << fb)) | (unsigned long)v << fb);
    r[byte + 1] = (unsigned char)(((unsigned long)r[byte + 1] & ~(63UL >> (8 - fb))) | (unsigned long)v >> (8 - fb));
}

/* A dense register raised to count: 1 raised. */
static int rd_hll_raise(unsigned char *r, long i, int count)
{
    if (count <= rd_hll_get(r, i)) return 0;
    rd_hll_put(r, i, count);
    return 1;
}

/* h made dense (hllSparseToDense), its header kept: 1, 0 when its opcodes
 * do not cover the registers exactly, -1 out of memory. */
static int rd_hll_densify(rd_hll_t *h)
{
    unsigned char *d, *p, *end;
    long idx;
    if (!h->p[4]) return 1;
    d = (unsigned char *)calloc(RD_HLL_DENSE + 64, 1);
    if (!d) return -1;
    memcpy(d, h->p, RD_HLL_HEADER);
    d[4] = 0;
    idx = 0;
    for (p = h->p + RD_HLL_HEADER, end = h->p + h->n; p < end;) {
        if (rd_hz(p)) {
            idx += (*p & 0x3f) + 1;
            p++;
        } else if (rd_hxz(p)) {
            idx += rd_hxz_len(p, end);
            p += 2;
        } else {
            long run;
            int v;
            run = (*p & 3) + 1;
            v = ((*p >> 2) & 0x1f) + 1;
            if (run + idx > RD_HLL_REGISTERS) break;
            while (run--) rd_hll_put(d + RD_HLL_HEADER, idx++, v);
            p++;
        }
    }
    if (idx != RD_HLL_REGISTERS) {
        free(d);
        return 0;
    }
    free(h->p);
    h->p = d;
    h->n = RD_HLL_DENSE;
    h->cap = RD_HLL_DENSE + 64;
    return 1;
}

/* Register index of a sparse h raised to count (hllSparseSet): 1 raised, 0
 * it held as much, -1 h is no HyperLogLog's, -2 out of memory. A count
 * past 32, or an opcode split that would take h past max bytes, makes h
 * dense first. The split's neighbours merge where their values match. */
static int rd_hll_sparse_set(rd_hll_t *h, long index, int count, size_t max)
{
    unsigned char *sparse, *p, *end, *prev, *next, seq[5], *n;
    long first, span, runlen, last, delta;
    int is_zero, is_xzero, scan, r;
    if (count > 32) goto promote;
    if (!rd_hll_reserve(h, h->n + 3)) return -2;
    sparse = p = h->p + RD_HLL_HEADER;
    end = h->p + h->n;
    first = span = 0;
    prev = NULL;
    while (p < end) {
        long oplen;
        oplen = 1;
        if (rd_hz(p)) span = (*p & 0x3f) + 1;
        else if (*p & 0x80) span = (*p & 3) + 1;
        else {
            span = rd_hxz_len(p, end);
            oplen = 2;
        }
        if (index <= first + span - 1) break;
        prev = p;
        p += oplen;
        first += span;
    }
    if (span == 0 || p >= end) return -1;
    next = rd_hxz(p) ? p + 2 : p + 1;
    if (next >= end) next = NULL;
    is_zero = rd_hz(p);
    is_xzero = rd_hxz(p);
    runlen = is_zero ? (*p & 0x3f) + 1 : is_xzero ? rd_hxz_len(p, end) : (*p & 3) + 1;
    if (!is_zero && !is_xzero) {
        if (((*p >> 2) & 0x1f) + 1 >= count) return 0;
        if (runlen == 1) {
            rd_hv_set(p, count, 1);
            goto updated;
        }
    }
    if (is_zero && runlen == 1) {
        rd_hv_set(p, count, 1);
        goto updated;
    }
    /* The opcode split around the register: XZERO-VAL-XZERO at most. */
    n = seq;
    last = first + span - 1;
    if (is_zero || is_xzero) {
        if (index != first) {
            if (index - first > 64) {
                rd_hxz_set(n, index - first);
                n += 2;
            } else rd_hz_set(n++, index - first);
        }
        rd_hv_set(n++, count, 1);
        if (index != last) {
            if (last - index > 64) {
                rd_hxz_set(n, last - index);
                n += 2;
            } else rd_hz_set(n++, last - index);
        }
    } else {
        long value;
        value = ((*p >> 2) & 0x1f) + 1;
        if (index != first) rd_hv_set(n++, value, index - first);
        rd_hv_set(n++, count, 1);
        if (index != last) rd_hv_set(n++, value, last - index);
    }
    delta = (long)(n - seq) - (is_xzero ? 2 : 1);
    if (delta > 0 && h->n + (size_t)delta > max) goto promote;
    if (delta && next) memmove(next + delta, next, (size_t)(end - next));
    h->n = (size_t)((long)h->n + delta);
    h->p[h->n] = 0;
    memcpy(p, seq, (size_t)(n - seq));
    end += delta;
updated:
    /* Up to 5 opcodes from the one before: two VALs of a value merged. */
    p = prev ? prev : sparse;
    scan = 5;
    while (p < end && scan--) {
        if (rd_hxz(p)) {
            p += 2;
            continue;
        }
        if (rd_hz(p)) {
            p++;
            continue;
        }
        if (p + 1 < end && (p[1] & 0x80) && ((*p >> 2) & 0x1f) == ((p[1] >> 2) & 0x1f) &&
            (*p & 3) + (p[1] & 3) + 2 <= 4) {
            rd_hv_set(p + 1, ((*p >> 2) & 0x1f) + 1, (*p & 3) + (p[1] & 3) + 2);
            memmove(p, p + 1, (size_t)(end - p));
            h->n--;
            h->p[h->n] = 0;
            end--;
            continue;
        }
        p++;
    }
    h->p[15] |= 0x80;
    return 1;
promote:
    r = rd_hll_densify(h);
    if (r <= 0) return r < 0 ? -2 : -1;
    rd_hll_raise(h->p + RD_HLL_HEADER, index, count);
    return 1;
}

/* 64-bit values in two 32-bit halves (unsigned long has 32 at least). */
typedef struct rd_u64 {
    unsigned long hi, lo;
} rd_u64_t;

/* a times b, mod 2^64. */
static rd_u64_t rd_u64_mul(rd_u64_t a, rd_u64_t b)
{
    rd_u64_t r;
    unsigned long a0, a1, b0, b1, p00, p01, p10, mid;
    a0 = a.lo & 0xffffUL;
    a1 = a.lo >> 16;
    b0 = b.lo & 0xffffUL;
    b1 = b.lo >> 16;
    p00 = a0 * b0;
    p01 = a0 * b1;
    p10 = a1 * b0;
    mid = (p00 >> 16) + (p01 & 0xffffUL) + (p10 & 0xffffUL);
    r.lo = ((mid & 0xffffUL) << 16 | (p00 & 0xffffUL)) & 0xffffffffUL;
    r.hi = (a1 * b1 + (p01 >> 16) + (p10 >> 16) + (mid >> 16) + a.hi * b.lo + a.lo * b.hi) & 0xffffffffUL;
    return r;
}

/* x ^ x >> 47. */
static rd_u64_t rd_u64_mix(rd_u64_t x)
{
    x.lo ^= x.hi >> 15;
    return x;
}

/* MurmurHash64A, seed 0xadc83b19: how Redis hashes an element. */
static rd_u64_t rd_murmur64a(const unsigned char *p, size_t n)
{
    rd_u64_t m, h, k;
    size_t i, whole;
    m.hi = 0xc6a4a793UL;
    m.lo = 0x5bd1e995UL;
    h.hi = 0;
    h.lo = (unsigned long)n & 0xffffffffUL;
    h = rd_u64_mul(h, m);
    h.lo ^= 0xadc83b19UL;
    whole = n - (n & 7);
    for (i = 0; i < whole; i += 8) {
        k.lo = (unsigned long)p[i] | (unsigned long)p[i + 1] << 8 | (unsigned long)p[i + 2] << 16 |
               (unsigned long)p[i + 3] << 24;
        k.hi = (unsigned long)p[i + 4] | (unsigned long)p[i + 5] << 8 | (unsigned long)p[i + 6] << 16 |
               (unsigned long)p[i + 7] << 24;
        k = rd_u64_mul(rd_u64_mix(rd_u64_mul(k, m)), m);
        h.hi ^= k.hi;
        h.lo ^= k.lo;
        h = rd_u64_mul(h, m);
    }
    switch (n & 7) {
    case 7:
        h.hi ^= (unsigned long)p[whole + 6] << 16;
        /* falls through */
    case 6:
        h.hi ^= (unsigned long)p[whole + 5] << 8;
        /* falls through */
    case 5:
        h.hi ^= (unsigned long)p[whole + 4];
        /* falls through */
    case 4:
        h.lo ^= (unsigned long)p[whole + 3] << 24;
        /* falls through */
    case 3:
        h.lo ^= (unsigned long)p[whole + 2] << 16;
        /* falls through */
    case 2:
        h.lo ^= (unsigned long)p[whole + 1] << 8;
        /* falls through */
    case 1:
        h.lo ^= (unsigned long)p[whole];
        h = rd_u64_mul(h, m);
        break;
    default:
        break;
    }
    return rd_u64_mix(rd_u64_mul(rd_u64_mix(h), m));
}

/* An element's register (the hash's low 14 bits) and count: the bits of
 * the rest up to and with its first 1, 51 at most (hllPatLen). */
static int rd_hll_pattern(const char *p, size_t n, long *reg)
{
    rd_u64_t h;
    unsigned long lo, hi;
    int count;
    h = rd_murmur64a((const unsigned char *)p, n);
    *reg = (long)(h.lo & 0x3fffUL);
    lo = (h.lo >> 14 | (h.hi & 0x3fffUL) << 18) & 0xffffffffUL;
    hi = h.hi >> 14 | 1UL << 18;
    count = 1;
    if (!lo) {
        count += 32;
        lo = hi;
    }
    for (; !(lo & 1); lo >>= 1) count++;
    return count;
}

/* An element added (hllAdd): 1 a register rose, 0 none, -1 h is no
 * HyperLogLog's, -2 out of memory. */
static int rd_hll_add(rd_hll_t *h, const char *p, size_t n, size_t max)
{
    long reg;
    int count;
    count = rd_hll_pattern(p, n, &reg);
    if (!h->p[4]) return rd_hll_raise(h->p + RD_HLL_HEADER, reg, count);
    return rd_hll_sparse_set(h, reg, count, max);
}

/* Each register of the HyperLogLog v raised to max's (hllMerge): 0 when v
 * is no HyperLogLog's. */
static int rd_hll_merge(unsigned char *max, const rd_bytes_t *v)
{
    const unsigned char *p, *end;
    long i;
    p = (const unsigned char *)v->p;
    if (!p[4]) {
        for (i = 0; i < RD_HLL_REGISTERS; i++) {
            int r;
            r = rd_hll_get(p + RD_HLL_HEADER, i);
            if (r > max[i]) max[i] = (unsigned char)r;
        }
        return 1;
    }
    end = p + v->n;
    for (i = 0, p += RD_HLL_HEADER; p < end;) {
        if (rd_hz(p)) {
            i += (*p & 0x3f) + 1;
            p++;
        } else if (rd_hxz(p)) {
            i += rd_hxz_len(p, end);
            p += 2;
        } else {
            long run;
            int r;
            run = (*p & 3) + 1;
            r = ((*p >> 2) & 0x1f) + 1;
            if (run + i > RD_HLL_REGISTERS) break;
            for (; run--; i++)
                if (r > max[i]) max[i] = (unsigned char)r;
            p++;
        }
    }
    return i == RD_HLL_REGISTERS;
}

/* The registers counted by value, of v (or, v NULL, of raw: a register a
 * byte): 0 when a sparse v does not cover them exactly. */
static int rd_hll_histogram(const rd_bytes_t *v, const unsigned char *raw, long *histo)
{
    const unsigned char *p, *end;
    long i;
    memset(histo, 0, 64 * sizeof(long));
    if (!v || !((const unsigned char *)v->p)[4]) {
        for (i = 0; i < RD_HLL_REGISTERS; i++)
            histo[raw ? raw[i] & 63 : rd_hll_get((const unsigned char *)v->p + RD_HLL_HEADER, i)]++;
        return 1;
    }
    p = (const unsigned char *)v->p;
    end = p + v->n;
    for (i = 0, p += RD_HLL_HEADER; p < end;) {
        long run;
        if (rd_hz(p)) {
            run = (*p & 0x3f) + 1;
            histo[0] += run;
            p++;
        } else if (rd_hxz(p)) {
            run = rd_hxz_len(p, end);
            histo[0] += run;
            p += 2;
        } else {
            run = (*p & 3) + 1;
            histo[((*p >> 2) & 0x1f) + 1] += run;
            p++;
        }
        i += run;
    }
    return i == RD_HLL_REGISTERS;
}

/* Otmar Ertl's sigma and tau ("New cardinality estimation algorithms for
 * HyperLogLog sketches", arXiv:1702.01284), as Redis computes them. */
static double rd_hll_sigma(double x)
{
    double z, y, previous;
    if (x == 1.) return HUGE_VAL;
    y = 1;
    z = x;
    do {
        x *= x;
        previous = z;
        z += x * y;
        y += y;
    } while (previous != z);
    return z;
}

static double rd_hll_tau(double x)
{
    double z, y, previous;
    if (x == 0. || x == 1.) return 0.;
    y = 1.0;
    z = 1 - x;
    do {
        x = sqrt(x);
        previous = z;
        y *= 0.5;
        z -= pow(1 - x, 2) * y;
    } while (previous != z);
    return z / 3;
}

/* The count a histogram estimates (hllCount), rounded half away from 0. */
static double rd_hll_estimate(const long *histo)
{
    double m, z, e, r;
    int j;
    m = RD_HLL_REGISTERS;
    z = m * rd_hll_tau((m - (double)histo[RD_HLL_Q + 1]) / m);
    for (j = RD_HLL_Q; j >= 1; --j) {
        z += (double)histo[j];
        z *= 0.5;
    }
    z += m * rd_hll_sigma((double)histo[0] / m);
    e = 0.721347520444481703680 * m * m / z;
    r = floor(e);
    return e - r >= 0.5 ? r + 1 : r;
}

static void rd_hll_cache(unsigned char *p, double count)
{
    int i;
    for (i = 0; i < 8; i++) {
        double q;
        q = floor(count / 256);
        p[8 + i] = (unsigned char)(count - q * 256);
        count = q;
    }
}

static void rd_hll_reply(client_t *c, double count)
{
    char text[48];
    sprintf(text, ":%.0f\r\n", count);
    rd_put(c, text);
}

/* PFADD key [element ...]: 1 when a register rose, or the key was made. */
static db_status_t rd_pfadd(rd_ctx_t *x)
{
    rd_key_t k;
    rd_hll_t h;
    db_status_t status;
    size_t i;
    int found, updated;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found < 0 || (found && !rd_hll_is(x->c, &k.value))) {
        rd_key_free(&k);
        return status;
    }
    if (!rd_hll_load(&h, found ? &k.value : NULL)) {
        rd_key_free(&k);
        return DB_NOMEM;
    }
    updated = !found;
    for (i = 2; i < x->argc; i++) {
        int r;
        r = rd_hll_add(&h, x->argv[i].p, x->argv[i].n, x->s->redis_hll_sparse);
        if (r == -1) {
            rd_error(x->c, rd_hll_invalid);
            goto done;
        }
        if (r < -1) {
            status = DB_NOMEM;
            goto done;
        }
        updated |= r;
    }
    if (updated) {
        h.p[15] |= 0x80;
        status = rd_write_string(x->s, x->c, x->db, &x->argv[1], (const char *)h.p, h.n, found ? -2 : -1);
    }
    if (status == DB_OK) rd_int(x->c, updated ? 1 : 0);
done:
    free(h.p);
    rd_key_free(&k);
    return status;
}

/* PFCOUNT key [key ...]: one key's cached count, or its count computed and
 * cached in the key (a write, as Redis's is); for more keys, the count of
 * their union, nothing written. */
static db_status_t rd_pfcount(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long histo[64];
    size_t j;
    int found;
    if (x->argc > 2) {
        unsigned char *max;
        max = (unsigned char *)calloc(RD_HLL_REGISTERS, 1);
        if (!max) return DB_NOMEM;
        status = DB_OK;
        for (j = 1; j < x->argc; j++) {
            found = rd_want(x, &x->argv[j], RK_STRING, &k, &status);
            if (found > 0 && !rd_hll_is(x->c, &k.value)) found = -1;
            else if (found > 0 && !rd_hll_merge(max, &k.value)) {
                rd_error(x->c, rd_hll_invalid);
                found = -1;
            }
            rd_key_free(&k);
            if (found < 0) break;
        }
        if (j == x->argc) {
            rd_hll_histogram(NULL, max, histo);
            rd_hll_reply(x->c, rd_hll_estimate(histo));
        }
        free(max);
        return status;
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found == 0) rd_int(x->c, 0);
    if (found > 0 && rd_hll_is(x->c, &k.value)) {
        unsigned char *p;
        double count;
        int i;
        p = (unsigned char *)k.value.p;
        if (!(p[15] & 0x80)) {
            for (count = 0, i = 7; i >= 0; i--) count = count * 256 + p[8 + i];
            rd_hll_reply(x->c, count);
        } else if (!rd_hll_histogram(&k.value, NULL, histo)) rd_error(x->c, rd_hll_invalid);
        else {
            count = rd_hll_estimate(histo);
            rd_hll_cache(p, count);
            status = rd_write_string(x->s, x->c, x->db, &x->argv[1], k.value.p, k.value.n, -2);
            if (status == DB_OK) rd_hll_reply(x->c, count);
        }
    }
    rd_key_free(&k);
    return status;
}

/* PFMERGE destkey [sourcekey ...]: destkey's registers (it counts as a
 * source) raised to every source's; dense when a source was. */
static db_status_t rd_pfmerge(rd_ctx_t *x)
{
    rd_key_t k;
    rd_hll_t h;
    db_status_t status;
    unsigned char *max;
    size_t j;
    long i;
    int found, dense, exists;
    max = (unsigned char *)calloc(RD_HLL_REGISTERS, 1);
    if (!max) return DB_NOMEM;
    dense = exists = 0;
    status = DB_OK;
    for (j = 1; j < x->argc; j++) {
        found = rd_want(x, &x->argv[j], RK_STRING, &k, &status);
        if (found > 0 && !rd_hll_is(x->c, &k.value)) found = -1;
        else if (found > 0 && !rd_hll_merge(max, &k.value)) {
            rd_error(x->c, rd_hll_invalid);
            found = -1;
        } else if (found > 0 && !((const unsigned char *)k.value.p)[4]) dense = 1;
        if (j == 1) exists = found > 0;
        rd_key_free(&k);
        if (found < 0) {
            free(max);
            return status;
        }
    }
    h.p = NULL;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0 && !rd_hll_load(&h, exists ? &k.value : NULL)) status = DB_NOMEM;
    if (found >= 0 && status == DB_OK && dense) {
        int r;
        r = rd_hll_densify(&h);
        if (r < 0) status = DB_NOMEM;
        else if (!r) {
            rd_error(x->c, rd_hll_invalid);
            found = -1;
        }
    }
    for (i = 0; found >= 0 && status == DB_OK && i < RD_HLL_REGISTERS; i++) {
        if (!max[i]) continue;
        if (!h.p[4]) rd_hll_raise(h.p + RD_HLL_HEADER, i, max[i]);
        else if (rd_hll_sparse_set(&h, i, max[i], x->s->redis_hll_sparse) == -2) status = DB_NOMEM;
    }
    if (found >= 0 && status == DB_OK) {
        h.p[15] |= 0x80;
        status = rd_write_string(x->s, x->c, x->db, &x->argv[1], (const char *)h.p, h.n, exists ? -2 : -1);
        if (status == DB_OK) rd_ok(x->c);
    }
    free(h.p);
    free(max);
    rd_key_free(&k);
    return status;
}

/* PFDEBUG GETREG|DECODE|ENCODING|TODENSE key: a HyperLogLog's registers
 * (made dense), its sparse opcodes as text, its encoding, or made dense. */
static db_status_t rd_pfdebug(rd_ctx_t *x)
{
    rd_key_t k;
    rd_hll_t h;
    db_status_t status;
    char text[96], name[48];
    size_t n;
    int found, was_sparse;
    n = x->argv[1].n < 40 ? x->argv[1].n : 40;
    memcpy(name, x->argv[1].p, n);
    name[n] = '\0';
    found = rd_want(x, &x->argv[2], RK_STRING, &k, &status);
    if (found == 0) rd_error(x->c, "ERR The specified key does not exist");
    if (found <= 0 || !rd_hll_is(x->c, &k.value)) {
        rd_key_free(&k);
        return status;
    }
    was_sparse = ((const unsigned char *)k.value.p)[4];
    h.p = NULL;
    if (rd_is(&x->argv[1], "ENCODING")) rd_simple(x->c, was_sparse ? "sparse" : "dense");
    else if (rd_is(&x->argv[1], "DECODE")) {
        rd_bytes_t out;
        const unsigned char *p, *end;
        if (!was_sparse) rd_error(x->c, "ERR HLL encoding is not sparse");
        else {
            memset(&out, 0, sizeof(out));
            p = (const unsigned char *)k.value.p + RD_HLL_HEADER;
            end = (const unsigned char *)k.value.p + k.value.n;
            while (p < end) {
                if (rd_hz(p)) sprintf(text, "%sz:%d", out.n ? " " : "", (*p & 0x3f) + 1);
                else if (rd_hxz(p)) sprintf(text, "%sZ:%ld", out.n ? " " : "", rd_hxz_len(p, end));
                else sprintf(text, "%sv:%d,%d", out.n ? " " : "", ((*p >> 2) & 0x1f) + 1, (*p & 3) + 1);
                p += rd_hxz(p) ? 2 : 1;
                rd_bytes_add(&out, text, strlen(text));
            }
            if (out.failed) status = DB_NOMEM;
            else rd_bulk(x->c, out.p ? out.p : "", out.n);
            rd_bytes_free(&out);
        }
    } else if (rd_is(&x->argv[1], "GETREG") || rd_is(&x->argv[1], "TODENSE")) {
        int r;
        long i;
        r = rd_hll_load(&h, &k.value) ? rd_hll_densify(&h) : -1;
        if (r < 0) status = DB_NOMEM;
        else if (!r) rd_error(x->c, rd_hll_invalid);
        else {
            if (was_sparse)
                status = rd_write_string(x->s, x->c, x->db, &x->argv[2], (const char *)h.p, h.n, -2);
            if (status == DB_OK && rd_is(&x->argv[1], "TODENSE")) rd_int(x->c, was_sparse);
            else if (status == DB_OK) {
                rd_array(x->c, RD_HLL_REGISTERS);
                for (i = 0; i < RD_HLL_REGISTERS; i++) rd_int(x->c, rd_hll_get(h.p + RD_HLL_HEADER, i));
            }
        }
    } else {
        sprintf(text, "ERR Unknown PFDEBUG subcommand '%s'", name);
        rd_error(x->c, text);
    }
    free(h.p);
    rd_key_free(&k);
    return status;
}
