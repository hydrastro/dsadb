#include "internal.h"
#include <dsa/algorithms/hash.h>

/* Arithmetic scratch uses decimal digits, least significant first. Division
 * may append two operand scales to a coefficient before long division. */
typedef struct magnitude {
    unsigned char d[3 * DB_PRECISION + 2];
    int n;
} magnitude_t;

static void trim(magnitude_t *a)
{
    while (a->n && !a->d[a->n-1]) a->n--;
}

static void shift(magnitude_t *a, int places)
{
    if (!a->n || !places) return;
    if (places < 0) {
        places = -places;
        if (places >= a->n) { a->n = 0; return; }
        a->n -= places;
        memmove(a->d, a->d + places, (size_t)a->n);
    } else {
        memmove(a->d + places, a->d, (size_t)a->n);
        memset(a->d, 0, (size_t)places);
        a->n += places;
    }
}

static int compare(const magnitude_t *a, const magnitude_t *b)
{
    int i;
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    for (i = a->n; i-- > 0;)
        if (a->d[i] != b->d[i]) return a->d[i] < b->d[i] ? -1 : 1;
    return 0;
}

static void add(magnitude_t *a, const magnitude_t *b)
{
    int i, carry, v;
    carry = 0;
    for (i = 0; i < b->n || carry; i++) {
        v = carry + (i < b->n ? b->d[i] : 0);
        if (i < a->n) v += a->d[i];
        else a->n++;
        a->d[i] = (unsigned char)(v % 10);
        carry = v / 10;
    }
}

static void increment(magnitude_t *a)
{
    int i;
    for (i = 0; i < a->n && a->d[i] == 9; i++) a->d[i] = 0;
    if (i == a->n) { a->d[i] = 1; a->n++; }
    else a->d[i]++;
}

/* Requires a >= b. */
static void subtract(magnitude_t *a, const magnitude_t *b)
{
    int i, borrow, v;
    borrow = 0;
    for (i = 0; i < b->n || borrow; i++) {
        v = a->d[i] - (i < b->n ? b->d[i] : 0) - borrow;
        borrow = v < 0;
        a->d[i] = (unsigned char)(v + (borrow ? 10 : 0));
    }
    trim(a);
}

static void multiply(const magnitude_t *a, const magnitude_t *b, magnitude_t *r)
{
    int i, j, carry, v;
    memset(r, 0, sizeof(*r));
    r->n = a->n + b->n;
    for (i = 0; i < a->n; i++) {
        carry = 0;
        for (j = 0; j < b->n || carry; j++) {
            v = r->d[i+j] + carry + a->d[i] * (j < b->n ? b->d[j] : 0);
            r->d[i+j] = (unsigned char)(v % 10);
            carry = v / 10;
        }
    }
    trim(r);
}

static void divide(const magnitude_t *a, const magnitude_t *b, magnitude_t *q, magnitude_t *rem)
{
    int i;
    rem->n = 0;
    q->n = a->n;
    for (i = a->n; i-- > 0;) {
        shift(rem, 1);
        rem->d[0] = a->d[i];
        if (!rem->n && a->d[i]) rem->n = 1;
        q->d[i] = 0;
        while (compare(rem, b) >= 0) { subtract(rem, b); q->d[i]++; }
    }
    trim(q);
}

int db_is_wide(int type) { return type == DB_BIGINT || type == DB_DECIMAL; }
int db_is_numeric(int type) { return type == DB_INTEGER || db_is_wide(type); }

static void unpack(const db_value_t *v, magnitude_t *a, int *negative, int *scale)
{
    unsigned long n;
    int i;
    if (v->type == DB_INTEGER) {
        *negative = v->u.basic.integer < 0;
        n = (unsigned long)v->u.basic.integer;
        if (*negative) n = 0UL - n;
        a->n = *scale = 0;
        while (n) { a->d[a->n++] = (unsigned char)(n % 10); n /= 10; }
    } else {
        *negative = v->u.num.negative; *scale = v->u.num.scale;
        for (i = 0; i < DB_PRECISION/2; i++) {
            a->d[2*i] = (unsigned char)(v->u.num.pair[i] % 10);
            a->d[2*i+1] = (unsigned char)(v->u.num.pair[i] / 10);
        }
        a->n = DB_PRECISION;
        trim(a);
    }
}

static void pack(db_value_t *v, db_type_t type, const magnitude_t *a, int negative, int scale)
{
    int i;
    db_value_clear(v);
    v->type = type;
    v->u.num.negative = (unsigned char)(a->n && negative);
    v->u.num.scale = (unsigned char)scale;
    for (i = 0; i < a->n; i++)
        v->u.num.pair[i/2] += (unsigned char)(a->d[i] * (i % 2 ? 10 : 1));
}

static int fits_bigint(const magnitude_t *a, int neg)
{
    const char *limit;
    int i, cmp;
    if (a->n != 19) return a->n < 19;
    limit = neg ? "9223372036854775808" : "9223372036854775807";
    for (i = 0; i < 19; i++) {
        cmp = a->d[18-i] - (limit[i]-'0');
        if (cmp) return cmp < 0;
    }
    return 1;
}

void db_widen(db_value_t *v, int type)
{
    magnitude_t a;
    int neg, scale;
    if (type == DB_TIMESTAMP && v->type == DB_DATE) { v->type = DB_TIMESTAMP; return; }
    if (!db_is_wide(type) || v->type == DB_NULL || (int)v->type == type) return;
    unpack(v, &a, &neg, &scale);
    pack(v, (db_type_t)type, &a, neg, scale);
}

db_status_t db_parse_number(db_t *db, const char *str, size_t size, int negative,
                            db_type_t type, size_t offset, db_value_t *out)
{
    magnitude_t a;
    size_t i;
    int point, digits, scale, digit;
    i = 0; a.n = point = digits = scale = 0;
    if (size && (str[0] == '-' || str[0] == '+')) { negative ^= str[0] == '-'; i++; }
    for (; i < size; i++) {
        if (str[i] == '.' && type == DB_DECIMAL && !point) { point = 1; continue; }
        if (str[i] < '0' || str[i] > '9') break;
        digits = 1; digit = str[i]-'0';
        if (point && ++scale > DB_PRECISION) goto range;
        if (a.n == DB_PRECISION) goto range;
        shift(&a, 1);
        if (!a.n && digit) a.n = 1;
        a.d[0] = (unsigned char)digit;
    }
    if (!digits || i != size) return db_fail(db, DB_TYPE, offset, "invalid exact numeric literal");
    if (type == DB_BIGINT && !fits_bigint(&a, negative)) goto range;
    pack(out, type, &a, negative, scale);
    return DB_OK;
range:
    return db_fail(db, DB_RANGE, offset, "numeric literal exceeds precision or range");
}

size_t db_format_number(const db_value_t *v, char *out)
{
    magnitude_t a;
    int negative, scale, i;
    size_t n;
    unpack(v, &a, &negative, &scale);
    n = 0;
    if (negative) out[n++] = '-';
    if (a.n <= scale) out[n++] = '0';
    for (i = a.n; i-- > scale;) out[n++] = (char)('0' + a.d[i]);
    if (scale) out[n++] = '.';
    for (i = scale; i-- > 0;) out[n++] = (char)('0' + (i < a.n ? a.d[i] : 0));
    out[n] = '\0';
    return n;
}

static int align_scales(magnitude_t *a, int sa, magnitude_t *b, int sb)
{
    if (sa < sb) { shift(a, sb-sa); return sb; }
    shift(b, sa-sb); return sa;
}

int db_numeric_compare(const db_value_t *x, const db_value_t *y)
{
    magnitude_t a,b;
    int na,nb,sa,sb,cmp;
    unpack(x,&a,&na,&sa); unpack(y,&b,&nb,&sb);
    if (na != nb) return na ? -1 : 1;
    align_scales(&a,sa,&b,sb);
    cmp = compare(&a,&b);
    return na ? -cmp : cmp;
}

unsigned long db_numeric_hash(const db_value_t *v)
{
    magnitude_t a;
    int neg, scale, drop;
    unsigned long h;
    unpack(v,&a,&neg,&scale);
    for (drop = 0; drop < scale && drop < a.n && !a.d[drop]; drop++) {}
    if (!a.n) return 0;
    h = ds_hash_fnv1a32(a.d + drop, (size_t)(a.n-drop));
    return ds_hash_combine32(h, (unsigned long)((scale-drop)*2+neg));
}

db_status_t db_numeric_assign(db_t *db, const db_column_t *c,
                              const db_value_t *v, db_value_t *out)
{
    magnitude_t a;
    int neg, scale, drop, round, i;
    unsigned long n, limit;
    unpack(v,&a,&neg,&scale);
    drop = scale - (c->type == DB_DECIMAL ? c->scale : 0);
    if (drop > 0) {
        if (c->type != DB_DECIMAL)
            for (i = 0; i < drop && i < a.n; i++) if (a.d[i]) goto range;
        round = drop <= a.n && a.d[drop-1] >= 5;
        shift(&a,-drop);
        if (round) increment(&a);
    } else shift(&a,-drop);
    if (c->type == DB_DECIMAL) {
        if (a.n > c->precision) goto range;
        pack(out,DB_DECIMAL,&a,neg,c->scale);
    } else if (c->type == DB_BIGINT) {
        if (!fits_bigint(&a,neg)) goto range;
        pack(out,DB_BIGINT,&a,neg,0);
    } else {
        limit = (c->smallint ? 32767UL : 2147483647UL) + (unsigned long)neg;
        n = 0;
        for (i = a.n; i-- > 0;) {
            if (n > (limit-a.d[i])/10UL) goto range;
            n = n*10UL + a.d[i];
        }
        db_value_clear(out); out->type = DB_INTEGER;
        out->u.basic.integer = neg && n ? -(long)(n-1)-1 : (long)n;
    }
    return DB_OK;
range:
    return db_fail(db,DB_RANGE,0,"numeric assignment outside column range");
}

db_status_t db_numeric_op(db_t *db, db_op_t op, const db_value_t *x,
                          const db_value_t *y, size_t offset, db_value_t *out)
{
    magnitude_t a,b,r,rem;
    int na,nb,sa,sb,scale,neg,cmp;
    db_type_t type;
    unpack(x,&a,&na,&sa); unpack(y,&b,&nb,&sb);
    type = x->type == DB_DECIMAL || y->type == DB_DECIMAL ? DB_DECIMAL : DB_BIGINT;
    neg = na;
    if (op == OP_POS || op == OP_NEG) {
        r = a; scale = sa; neg = op == OP_NEG ? !na : na;
    } else if (op == OP_MUL) {
        multiply(&a,&b,&r); scale = sa+sb; neg = na != nb;
    } else if (op == OP_DIV || op == OP_REM) {
        if (!b.n) return db_fail(db,DB_RANGE,offset,"division by zero");
        if (op == OP_DIV && type == DB_DECIMAL) {
            scale = sa > sb ? sa : sb;
            if (scale < 6) scale = 6;
            shift(&a, scale+sb-sa);
            divide(&a,&b,&r,&rem);
            add(&rem,&rem);
            if (compare(&rem,&b) >= 0) increment(&r);
        } else {
            scale = align_scales(&a,sa,&b,sb);
            divide(&a,&b,&r,&rem);
            if (op == OP_REM) r = rem;
        }
        if (op == OP_DIV) neg = na != nb;
    } else {
        scale = align_scales(&a,sa,&b,sb);
        if (op == OP_SUB) nb = !nb;
        if (na == nb) { r = a; add(&r,&b); }
        else {
            cmp = compare(&a,&b);
            if (cmp >= 0) { r = a; subtract(&r,&b); }
            else { r = b; subtract(&r,&a); neg = nb; }
        }
    }
    /* Preserve exact arithmetic when a wide intermediate has removable zeros. */
    while (scale && (r.n > DB_PRECISION || scale > DB_PRECISION) && (!r.n || !r.d[0])) {
        shift(&r,-1); scale--;
    }
    if (r.n > DB_PRECISION || scale > DB_PRECISION ||
        (type == DB_BIGINT && !fits_bigint(&r,neg)))
        return db_fail(db,DB_RANGE,offset,"numeric arithmetic overflow");
    pack(out,type,&r,neg,scale);
    return DB_OK;
}

/* Positive places retain at most the input scale. Negative places round
 * integral digits and preserve the input's SQL numeric type. */
db_status_t db_round_number(db_t *db, db_op_t op, const db_value_t *value,
                            long places, size_t offset, db_value_t *out)
{
    magnitude_t a;
    db_column_t target;
    db_value_t exact;
    int negative, scale, remove, i, adjust, discarded;
    unpack(value, &a, &negative, &scale);
    if (places >= scale) { *out = *value; return DB_OK; }
    if (places < -DB_PRECISION) {
        a.n = 0;
        places = 0;
    }
    remove = scale - (int)places;
    discarded = 0;
    for (i = 0; i < remove && i < a.n; i++)
        if (a.d[i]) discarded = 1;
    adjust = (op == OP_FLOOR && negative && discarded) ||
             (op == OP_CEIL && !negative && discarded) ||
             (op == OP_ROUND && remove && remove <= a.n && a.d[remove-1] >= 5);
    shift(&a, -remove);
    if (adjust) increment(&a);
    if (places < 0) shift(&a, -(int)places);
    if (a.n > DB_PRECISION)
        return db_fail(db, DB_RANGE, offset, "rounded value exceeds decimal precision");
    pack(&exact, DB_DECIMAL, &a, negative, places > 0 ? (int)places : 0);
    if (value->type == DB_DECIMAL) { *out = exact; return DB_OK; }
    memset(&target, 0, sizeof(target));
    target.type = value->type;
    return db_numeric_assign(db, &target, &exact, out);
}

db_status_t db_average_add(db_t *db, db_average_t *avg, const db_value_t *value, int distinct)
{
    magnitude_t sum, term;
    int negative, scale, common;
    if (avg->count == DB_INTEGER_MAX)
        return db_fail(db, DB_RANGE, 0, "AVG input count exceeds INTEGER range");
    sum.n = avg->length;
    memcpy(sum.d, avg->digits, (size_t)sum.n);
    unpack(value, &term, &negative, &scale);
    /* Equal DISTINCT values may carry different scales. Use their shortest
     * exact representation whichever representative the sorter retains. */
    if (distinct) {
        while (scale && (!term.n || !term.d[0])) {
            shift(&term, -1);
            scale--;
        }
    }
    common = align_scales(&sum, avg->scale, &term, scale);
    if (avg->negative == negative) add(&sum, &term);
    else if (compare(&sum, &term) >= 0) subtract(&sum, &term);
    else {
        subtract(&term, &sum);
        sum = term;
        avg->negative = negative;
    }
    avg->scale = common;
    avg->length = sum.n;
    if (!sum.n) avg->negative = 0;
    memcpy(avg->digits, sum.d, (size_t)sum.n);
    avg->count++;
    return DB_OK;
}

void db_average_result(const db_average_t *avg, db_value_t *out)
{
    magnitude_t sum, count, quotient, rem;
    unsigned long n;
    int scale, drop, adjust;
    db_value_clear(out);
    if (!avg->count) return;
    sum.n = avg->length;
    memcpy(sum.d, avg->digits, (size_t)sum.n);
    count.n = 0;
    for (n = avg->count; n; n /= 10)
        count.d[count.n++] = (unsigned char)(n % 10);
    scale = avg->scale < 6 ? 6 : avg->scale;
    shift(&sum, scale - avg->scale);
    divide(&sum, &count, &quotient, &rem);
    drop = quotient.n > DB_PRECISION ? quotient.n - DB_PRECISION : 0;
    if (drop) {
        adjust = quotient.d[drop-1] >= 5;
        shift(&quotient, -drop);
        scale -= drop;
    } else {
        add(&rem, &rem);
        adjust = compare(&rem, &count) >= 0;
    }
    if (adjust) increment(&quotient);
    if (quotient.n > DB_PRECISION) { shift(&quotient, -1); scale--; }
    pack(out, DB_DECIMAL, &quotient, avg->negative, scale);
}

/* Index keys and persisted BIGINTs use the same eight little-endian bytes. */
int db_primary_key(const db_value_t *v, db_key_t *out)
{
    magnitude_t a;
    int neg,scale,i,j,carry,k;
    unsigned long small;
    memset(out,0,sizeof(*out));
    if (v->type == DB_INTEGER) {
        small = (unsigned long)v->u.basic.integer;
        for (j=0; j<4; j++) { out->bytes[j]=(unsigned char)(small & 255UL); small >>= 8; }
        memset(out->bytes+4,v->u.basic.integer < 0 ? 255 : 0,4);
        return 1;
    }
    if (!db_is_wide(v->type)) return 0;
    unpack(v,&a,&neg,&scale);
    for (i=0; i<scale && i<a.n; i++) if (a.d[i]) return 0;
    shift(&a,-scale);
    if (!fits_bigint(&a,neg)) return 0;
    for (i=a.n; i-- > 0;) {
        carry = a.d[i];
        for (j=0; j<8; j++) {
            k = 10*out->bytes[j]+carry;
            out->bytes[j]=(unsigned char)(k % 256); carry=k/256;
        }
    }
    if (neg) {
        carry=1;
        for (j=0; j<8; j++) {
            k=255-out->bytes[j]+carry; out->bytes[j]=(unsigned char)(k % 256); carry=k/256;
        }
    }
    return 1;
}

void db_decode_bigint(const db_key_t *key, db_value_t *out)
{
    magnitude_t a;
    int neg,i,j,carry,k;
    unsigned char bytes[8];
    neg = key->bytes[7] >= 128; carry = neg;
    for (i=0; i<8; i++) {
        k = neg ? 255-key->bytes[i]+carry : key->bytes[i];
        bytes[i]=(unsigned char)(k % 256); carry=k/256;
    }
    a.n=0;
    for (i=8; i-- > 0;) {
        carry=bytes[i];
        for (j=0; j<a.n || carry; j++) {
            k = carry + (j<a.n ? 256*a.d[j] : 0);
            if (j==a.n) a.n++;
            a.d[j]=(unsigned char)(k%10); carry=k/10;
        }
    }
    pack(out,DB_BIGINT,&a,neg,0);
}

db_value_t db_row_id_value(unsigned long id)
{
    size_t i;
    db_value_t value;
    db_value_clear(&value);
    if (id) {
        value.type = DB_BIGINT;
        i = 0;
        while (id) {
            value.u.num.pair[i++] = (unsigned char)(id % 100UL);
            id /= 100UL;
        }
    }
    return value;
}

/* Use the portable two's-complement key representation for both widths.
 * No host signed shifts, implementation-defined narrowing or C99 int64_t. */
void db_bitwise(db_op_t op, const db_value_t *left, const db_value_t *right, db_value_t *out)
{
    db_key_t a, b;
    size_t i, width;
    unsigned int bits;
    unsigned long low;
    long count;
    width = left->type == DB_BIGINT || right->type == DB_BIGINT ? 8 : 4;
    db_primary_key(left, &a);
    if (op != OP_BITNOT && op != OP_BIT_COUNT) db_primary_key(right, &b);
    count = 0;
    for (i = 0; i < width; i++) {
        if (op == OP_BITAND) a.bytes[i] &= b.bytes[i];
        else if (op == OP_BITOR) a.bytes[i] |= b.bytes[i];
        else if (op == OP_BITXOR) a.bytes[i] ^= b.bytes[i];
        else if (op == OP_BITNOT) a.bytes[i] ^= 255U;
        else {
            bits = a.bytes[i];
            while (bits) { bits &= bits - 1U; count++; }
        }
    }
    db_value_clear(out);
    if (op == OP_BIT_COUNT) {
        out->type = DB_INTEGER;
        out->u.basic.integer = count;
    } else if (width == 8) db_decode_bigint(&a, out);
    else {
        low = 0;
        for (i = width; i > 0; i--) low = (low << 8) | a.bytes[i-1];
        out->type = DB_INTEGER;
        out->u.basic.integer = low <= DB_INTEGER_MAX ? (long)low : -1L - (long)(4294967295UL - low);
    }
}

static unsigned long key_hash(const void *key, void *user)
{
    (void)user;
    return ds_hash_fnv1a32(key,sizeof(db_key_t));
}

static bool key_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return memcmp(a,b,sizeof(db_key_t)) == 0;
}

void db_key_config(db_t *db, ds_rh_map_config_t *config)
{
    ds_rh_map_config_init(config);
    config->key_size = sizeof(db_key_t); config->value_size = sizeof(size_t);
    config->hash = key_hash; config->equal = key_equal; config->context = &db->context;
}
