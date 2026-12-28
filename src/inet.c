/* PostgreSQL's network address types, kept as their text: inet (a host
 * address and its network's mask length), cidr (a network: no bits past
 * the mask), macaddr and macaddr8. A cast to one reads its text as
 * PostgreSQL's input does and writes it as PostgreSQL's output does, so
 * values stored through casts compare as PostgreSQL's equal ones do; the
 * functions (host, masklen, network, broadcast, ...) and the operators
 * <<, <<=, >>, >>= and && between two texts read them the same way. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

typedef struct inet {
    int family;                    /* 4 or 6. */
    int bits;                      /* The mask's length. */
    unsigned char a[16];           /* 4 or 16 bytes. */
} inet_t;

static int digit_value(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* a.b.c.d or fewer parts (the rest 0: *parts says how many), *end
 * after it; all four unless partial. */
static int ipv4(const char *s, size_t n, int partial, unsigned char out[4], size_t *end, int *parts)
{
    size_t i, k;
    long v;
    memset(out, 0, 4);
    i = 0;
    for (k = 0; k < 4; k++) {
        size_t start;
        start = i;
        v = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9' && i - start < 3) v = v * 10 + (s[i++] - '0');
        if (i == start || v > 255 || (i < n && s[i] >= '0' && s[i] <= '9')) return 0;
        out[k] = (unsigned char)v;
        if (k < 3 && i < n && s[i] == '.') { i++; continue; }
        break;
    }
    if (k < 3 && !partial) return 0;
    *parts = (int)(k < 4 ? k + 1 : 4);
    *end = i;
    return 1;
}

/* An IPv6 address, :: once, an IPv4 address at its end. */
static int ipv6(const char *s, size_t n, unsigned char out[16], size_t *end)
{
    unsigned char words[16];
    size_t i, count, gap;
    int has_gap;
    memset(words, 0, sizeof(words));
    i = count = gap = 0;
    has_gap = 0;
    if (n >= 2 && s[0] == ':' && s[1] == ':') {
        has_gap = 1;
        gap = 0;
        i = 2;
    } else if (n && s[0] == ':') return 0;
    while (i < n && s[i] != '/' && count < 16) {
        size_t start;
        long v;
        int d;
        start = i;
        v = 0;
        while (i < n && (d = digit_value((unsigned char)s[i])) >= 0 && i - start < 4) {
            v = v * 16 + d;
            i++;
        }
        if (i < n && s[i] == '.') {
            /* The last 32 bits as IPv4. */
            unsigned char four[4];
            size_t after;
            int parts;
            if (count > 12 || !ipv4(s + start, n - start, 0, four, &after, &parts)) return 0;
            memcpy(words + count, four, 4);
            count += 4;
            i = start + after;
            break;
        }
        if (i == start) return 0;
        if (i < n && digit_value((unsigned char)s[i]) >= 0) return 0;
        words[count++] = (unsigned char)(v >> 8);
        words[count++] = (unsigned char)v;
        if (i < n && s[i] == ':') {
            i++;
            if (i < n && s[i] == ':') {
                if (has_gap) return 0;
                has_gap = 1;
                gap = count;
                i++;
            } else if (i == n || s[i] == '/') return 0;
        }
    }
    if (has_gap) {
        if (count == 16) return 0;
        memset(out, 0, 16);
        memcpy(out, words, gap);
        memcpy(out + 16 - (count - gap), words + gap, count - gap);
    } else {
        if (count != 16) return 0;
        memcpy(out, words, 16);
    }
    *end = i;
    return 1;
}

/* text as inet or cidr: 1, or 0 for invalid text, -1 for a cidr with
 * bits past its mask. */
static int parse(const db_text_t *text, int cidr, inet_t *out)
{
    const char *s;
    size_t n, end, i;
    int parts;
    s = text->data;
    n = text->size;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    memset(out, 0, sizeof(*out));
    parts = 4;
    if (memchr(s, ':', n)) {
        if (!ipv6(s, n, out->a, &end)) return 0;
        out->family = 6;
        out->bits = 128;
    } else {
        if (!ipv4(s, n, 1, out->a, &end, &parts)) return 0;
        out->family = 4;
        out->bits = 32;
    }
    if (end < n) {
        long v;
        if (s[end] != '/' || end + 1 == n) return 0;
        v = 0;
        for (i = end + 1; i < n; i++) {
            if (s[i] < '0' || s[i] > '9' || i - end > 3) return 0;
            v = v * 10 + (s[i] - '0');
        }
        if (v > (out->family == 4 ? 32 : 128)) return 0;
        out->bits = (int)v;
        /* inet's input: the mask covers no more octets than were given. */
        if (!cidr && out->family == 4 && out->bits / 8 > parts) return 0;
    } else if (out->family == 4 && parts < 4) {
        /* An inet's four octets, or a cidr's classful network: at least
         * as many bits as the octets given (PostgreSQL's input). */
        if (!cidr) return 0;
        out->bits = out->a[0] >= 240 ? 32 : out->a[0] >= 224 ? 8 : out->a[0] >= 192 ? 24 : out->a[0] >= 128 ? 16 : 8;
        if (out->bits < parts * 8) out->bits = parts * 8;
        if (out->bits == 8 && out->a[0] == 224) out->bits = 4;
    }
    if (cidr) {
        int bit;
        for (bit = out->bits; bit < (out->family == 4 ? 32 : 128); bit++)
            if (out->a[bit / 8] & (0x80 >> (bit % 8))) return -1;
    }
    return 1;
}

/* PostgreSQL's output: IPv4 dotted, IPv6 with the longest run of two or
 * more zero words as ::, ::ffff:a.b.c.d for a mapped IPv4 address; the
 * mask unless an inet's is all bits, always for a cidr. */
static void format(const inet_t *x, int with_mask, char *out)
{
    size_t n;
    if (x->family == 4) {
        sprintf(out, "%d.%d.%d.%d", x->a[0], x->a[1], x->a[2], x->a[3]);
    } else {
        /* BIND's inet_net_ntop_ipv6, as PostgreSQL has it. */
        unsigned int w[8];
        int i, best, best_len, cur, cur_len;
        for (i = 0; i < 8; i++) w[i] = ((unsigned int)x->a[2 * i] << 8) | x->a[2 * i + 1];
        best = cur = -1;
        best_len = cur_len = 0;
        for (i = 0; i < 8; i++) {
            if (!w[i]) {
                if (cur < 0) { cur = i; cur_len = 1; }
                else cur_len++;
            } else if (cur >= 0) {
                if (best < 0 || cur_len > best_len) { best = cur; best_len = cur_len; }
                cur = -1;
            }
        }
        if (cur >= 0 && (best < 0 || cur_len > best_len)) { best = cur; best_len = cur_len; }
        if (best >= 0 && best_len < 2) best = -1;
        n = 0;
        for (i = 0; i < 8; i++) {
            if (best >= 0 && i >= best && i < best + best_len) {
                if (i == best) out[n++] = ':';
                continue;
            }
            if (i) out[n++] = ':';
            if (i == 6 && best == 0 && (best_len == 6 || (best_len == 5 && w[5] == 0xFFFF))) {
                n += (size_t)sprintf(out + n, "%d.%d.%d.%d", x->a[12], x->a[13], x->a[14], x->a[15]);
                break;
            }
            n += (size_t)sprintf(out + n, "%x", w[i]);
        }
        if (best >= 0 && best + best_len == 8) out[n++] = ':';
        out[n] = '\0';
    }
    n = strlen(out);
    if (with_mask) sprintf(out + n, "/%d", x->bits);
}

static int full_bits(const inet_t *x)
{
    return x->bits == (x->family == 4 ? 32 : 128);
}

static db_status_t text_out(db_stmt_t *s, const char *text, db_value_t *out)
{
    size_t n;
    char *dst;
    n = strlen(text);
    dst = (char *)db_text_alloc(s, n + 1);
    if (!dst) return db_alloc_error(s->db);
    memcpy(dst, text, n + 1);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
}

static db_status_t invalid(db_t *db, const char *type, const db_text_t *text, size_t offset)
{
    char message[160];
    sprintf(message, "invalid input syntax for type %s: \"%.*s\"", type, (int)(text->size <= 80 ? text->size : 80),
            text->data);
    return db_fail_state(db, "22P02", DB_TYPE, offset, message);
}

/* The address's text read as inet (cidr too) or fail. */
static db_status_t read_inet(db_t *db, const db_value_t *v, inet_t *x, size_t offset)
{
    if (v->type != DB_TEXT || parse(&v->u.basic.text, 0, x) != 1) {
        if (v->type == DB_TEXT) return invalid(db, "inet", &v->u.basic.text, offset);
        return db_fail_state(db, "42883", DB_TYPE, offset, "operator does not exist for these types");
    }
    return DB_OK;
}

/* x's network: its bits past the mask cleared. */
static void network(inet_t *x)
{
    int bit;
    for (bit = x->bits; bit < (x->family == 4 ? 32 : 128); bit++) x->a[bit / 8] &= (unsigned char)~(0x80 >> (bit % 8));
}

/* Whether a's first bits bits equal b's. */
static int same_prefix(const inet_t *a, const inet_t *b, int bits)
{
    int bit;
    if (a->family != b->family) return 0;
    for (bit = 0; bit < bits; bit++)
        if ((a->a[bit / 8] ^ b->a[bit / 8]) & (0x80 >> (bit % 8))) return 0;
    return 1;
}

/* <<, <<=, >>, >>= and && between two addresses' texts. */
db_status_t db_inet_compare_op(db_t *db, int which, const db_value_t *a, const db_value_t *b, size_t offset,
                               db_value_t *out)
{
    inet_t x, y;
    db_status_t status;
    int r;
    db_value_clear(out);
    if (a->type == DB_NULL || b->type == DB_NULL) return DB_OK;
    status = read_inet(db, a, &x, offset);
    if (status == DB_OK) status = read_inet(db, b, &y, offset);
    if (status != DB_OK) return status;
    switch (which) {
    case DB_INET_SUBNET: r = x.bits > y.bits && same_prefix(&x, &y, y.bits); break;
    case DB_INET_SUBNET_EQ: r = x.bits >= y.bits && same_prefix(&x, &y, y.bits); break;
    case DB_INET_SUPERNET: r = y.bits > x.bits && same_prefix(&x, &y, x.bits); break;
    case DB_INET_SUPERNET_EQ: r = y.bits >= x.bits && same_prefix(&x, &y, x.bits); break;
    default: r = same_prefix(&x, &y, x.bits < y.bits ? x.bits : y.bits); break;
    }
    out->type = DB_BOOLEAN;
    out->u.basic.integer = r;
    return DB_OK;
}

/* MAC addresses: six (or eight) bytes in any of PostgreSQL's input forms
 * (xx:xx:..., xx-xx-..., xxxx.xxxx.xxxx, xxxxxx:xxxxxx, xxxxxxxxxxxx). */
static int parse_mac(const db_text_t *text, unsigned char *out, size_t *count)
{
    size_t i, nibbles, n;
    int d;
    nibbles = 0;
    n = text->size;
    while (n && text->data[n - 1] == ' ') n--;
    for (i = 0; i < n; i++) {
        char c;
        c = text->data[i];
        if (c == ':' || c == '-' || c == '.') continue;
        d = digit_value((unsigned char)c);
        if (d < 0 || nibbles >= 16) return 0;
        if (nibbles % 2 == 0) out[nibbles / 2] = (unsigned char)(d << 4);
        else out[nibbles / 2] |= (unsigned char)d;
        nibbles++;
    }
    if (nibbles != 12 && nibbles != 16) return 0;
    *count = nibbles / 2;
    return 1;
}

/* CAST(x AS inet), AS cidr, AS macaddr, AS macaddr8: the text checked and
 * written as PostgreSQL writes it. */
db_status_t db_inet_cast(db_stmt_t *s, int kind, const db_value_t *in, size_t offset, db_value_t *out)
{
    char text[64];
    db_value_clear(out);
    if (in->type == DB_NULL) return DB_OK;
    if (in->type != DB_TEXT) return db_fail_state(s->db, "42846", DB_TYPE, offset, "cannot cast to a network address");
    if (kind == DB_INET_MACADDR || kind == DB_INET_MACADDR8) {
        unsigned char b[8];
        size_t count, i, n;
        if (!parse_mac(&in->u.basic.text, b, &count) || (kind == DB_INET_MACADDR && count != 6))
            return invalid(s->db, kind == DB_INET_MACADDR ? "macaddr" : "macaddr8", &in->u.basic.text, offset);
        if (kind == DB_INET_MACADDR8 && count == 6) {
            /* A 6-byte address as an EUI-64: FF:FE in its middle. */
            memmove(b + 5, b + 3, 3);
            b[3] = 0xFF;
            b[4] = 0xFE;
            count = 8;
        }
        for (i = n = 0; i < count; i++) n += (size_t)sprintf(text + n, i ? ":%02x" : "%02x", b[i]);
        return text_out(s, text, out);
    }
    {
        inet_t x;
        int r;
        r = parse(&in->u.basic.text, kind == DB_INET_CIDR, &x);
        if (r < 0) {
            char message[160];
            sprintf(message, "invalid cidr value: \"%.*s\"",
                    (int)(in->u.basic.text.size <= 80 ? in->u.basic.text.size : 80), in->u.basic.text.data);
            return db_fail_state(s->db, "22P02", DB_TYPE, offset, message);
        }
        if (!r) return invalid(s->db, kind == DB_INET_CIDR ? "cidr" : "inet", &in->u.basic.text, offset);
        format(&x, kind == DB_INET_CIDR || !full_bits(&x), text);
        return text_out(s, text, out);
    }
}

/* host, masklen, family, network, broadcast, netmask, hostmask,
 * set_masklen, abbrev, inet_same_family, inet_merge, and text's form of
 * an inet (always with its mask). */
db_status_t db_inet_function(db_stmt_t *s, int code, const db_value_t *args, size_t offset, db_value_t *out)
{
    inet_t x, y;
    char text[64];
    db_status_t status;
    int bit, size;
    db_value_clear(out);
    status = read_inet(s->db, &args[0], &x, offset);
    if (status != DB_OK) return status;
    size = x.family == 4 ? 32 : 128;
    switch (code) {
    case DB_INET_HOST:
        x.bits = size;
        format(&x, 0, text);
        return text_out(s, text, out);
    case DB_INET_TEXT:
        format(&x, 1, text);
        return text_out(s, text, out);
    case DB_INET_ABBREV:
        format(&x, !full_bits(&x), text);
        return text_out(s, text, out);
    case DB_INET_MASKLEN: case DB_INET_FAMILY:
        out->type = DB_INTEGER;
        out->u.basic.integer = code == DB_INET_MASKLEN ? x.bits : x.family;
        return DB_OK;
    case DB_INET_NETWORK:
        network(&x);
        format(&x, 1, text);
        return text_out(s, text, out);
    case DB_INET_BROADCAST:
        for (bit = x.bits; bit < size; bit++) x.a[bit / 8] |= (unsigned char)(0x80 >> (bit % 8));
        format(&x, !full_bits(&x), text);
        return text_out(s, text, out);
    case DB_INET_NETMASK: case DB_INET_HOSTMASK:
        for (bit = 0; bit < size; bit++) {
            int on;
            on = code == DB_INET_NETMASK ? bit < x.bits : bit >= x.bits;
            if (on) x.a[bit / 8] |= (unsigned char)(0x80 >> (bit % 8));
            else x.a[bit / 8] &= (unsigned char)~(0x80 >> (bit % 8));
        }
        x.bits = size;
        format(&x, 0, text);
        return text_out(s, text, out);
    case DB_INET_SET_MASKLEN: {
        long bits;
        if (args[1].type == DB_NULL) return DB_OK;
        bits = (long)db_to_double(&args[1]);
        if (bits == -1) bits = size;
        if (bits < 0 || bits > size)
            return db_fail_state(s->db, "22023", DB_RANGE, offset, "invalid mask length");
        x.bits = (int)bits;
        format(&x, !full_bits(&x), text);
        return text_out(s, text, out);
    }
    case DB_INET_SAME_FAMILY: case DB_INET_MERGE:
        status = read_inet(s->db, &args[1], &y, offset);
        if (status != DB_OK) return status;
        if (code == DB_INET_SAME_FAMILY) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = x.family == y.family;
            return DB_OK;
        }
        if (x.family != y.family)
            return db_fail_state(s->db, "22023", DB_RANGE, offset, "cannot merge addresses from different families");
        for (bit = 0; bit < (x.bits < y.bits ? x.bits : y.bits) && same_prefix(&x, &y, bit + 1); bit++) continue;
        x.bits = bit;
        network(&x);
        format(&x, 1, text);
        return text_out(s, text, out);
    default:
        return db_fail(s->db, DB_ERROR, offset, "unknown network address function");
    }
}
