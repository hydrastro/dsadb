#include "internal.h"
#include <stdio.h>
#include "jsonb.h"
#include <dsa/algorithms/hash.h>

/* A sizing pass precedes allocation for variable-size byte operations. */
static int append(char *dst, size_t *used, db_text_t part)
{
    if (part.size >= DB_NONE - *used) return 0;
    if (dst && part.size) memcpy(dst+*used,part.data,part.size);
    *used += part.size;
    return 1;
}

/* A value's text as append adds it: a document's JSON text written in
 * place (dst sized by a first pass), any other value's db_text_form. */
static int append_form(char *dst, size_t *used, const db_value_t *x, char *buffer)
{
    size_t n;
    if (x->type != DB_JSONB) return append(dst, used, db_text_form(x, buffer));
    n = db_jsonb_value_text(x, DB_JSONB_TEXT_SQL, NULL, 0);
    if (n >= DB_NONE - *used) return 0;
    if (dst) (void)db_jsonb_value_text(x, DB_JSONB_TEXT_SQL, dst + *used, n);
    *used += n;
    return 1;
}

/* CONCAT's and CONCAT_WS's text of any value, as CAST (x AS TEXT) writes
 * it: buffer holds what does not point into the value. A document's is
 * the compact text that fits (append_form writes it whole). */
db_text_t db_text_form(const db_value_t *x, char *buffer)
{
    db_text_t t;
    if (x->type == DB_TEXT || x->type == DB_BINARY) return x->u.basic.text;
    if (x->type == DB_JSONB) {
        t.data = buffer;
        t.size = db_jsonb_value_text(x, DB_JSONB_TEXT_DOCUMENT, buffer, DB_NUMBER_BUFFER);
        if (t.size > DB_NUMBER_BUFFER) t.size = DB_NUMBER_BUFFER;
        return t;
    }
    t.data = buffer;
    if (x->type == DB_BOOLEAN) t.data = x->u.basic.integer ? "TRUE" : "FALSE";
    t.size = x->type == DB_BOOLEAN ? (x->u.basic.integer ? 4 : 5) :
             db_is_any_interval(x->type) ? db_format_interval(x, buffer) :
             db_is_temporal(x->type) ? db_format_temporal(x, buffer) :
             x->type == DB_DOUBLE ? db_format_double(x->u.real, buffer) : db_format_number(x, buffer);
    return t;
}

static size_t locate(db_text_t source, db_text_t needle, size_t start)
{
    size_t i;
    if (!needle.size || needle.size > source.size) return source.size;
    for (i=start;i<=source.size-needle.size;i++)
        if (source.data[i]==needle.data[0] && !memcmp(source.data+i,needle.data,needle.size)) return i;
    return source.size;
}

static int hex_digit(int c)
{
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}

static db_status_t split_part(db_stmt_t *s, const db_instruction_t *ins,
                              const db_value_t *args, db_value_t *out)
{
    db_text_t input, delim;
    long field;
    size_t at, end, count, target;
    unsigned long back;
    input=args[0].u.basic.text; delim=args[1].u.basic.text;
    field=args[2].u.basic.integer;
    if (!field) return db_fail(s->db,DB_RANGE,ins->offset,"field index starts at one");
    out->type=DB_TEXT;
    out->u.basic.text.data="";
    if (field<0) {
        count=1; at=0;
        while ((end=locate(input,delim,at))<input.size) { count++; at=end+delim.size; }
        back=0UL-(unsigned long)field;
        if (back>count) return DB_OK;
        target=count-(size_t)back;
    } else target=(size_t)(field-1);
    at=0;
    while (target--) {
        end=locate(input,delim,at);
        if (end==input.size) return DB_OK;
        at=end+delim.size;
    }
    end=locate(input,delim,at);
    out->u.basic.text.data=input.size ? input.data+at : "";
    out->u.basic.text.size=end-at;
    return DB_OK;
}

/* Byte boundary after at most n code points in validated UTF-8. */
static size_t boundary(db_text_t text, size_t n)
{
    size_t i=0;
    while (i<text.size && n) {
        i++;
        while (i<text.size && ((unsigned char)text.data[i]&192)==128) i++;
        n--;
    }
    return i;
}

static db_status_t shape_text(db_stmt_t *s,const db_instruction_t *ins,
                              const db_value_t *args,db_value_t *out)
{
    db_text_t input, part;
    size_t chars,part_chars,start,end,left,right,total,full,tail,needed;
    char *dst,*fill;
    long pos;
    input=args[0].u.basic.text;
    if (ins->op==OP_OVERLAY) part=args[1].u.basic.text;
    else if (ins->index==3) part=args[2].u.basic.text;
    else { part.data=" "; part.size=1; }
    chars=input.size; part_chars=part.size;
    if (args[0].type!=DB_BINARY && (!db_utf8_length(&input,&chars) || !db_utf8_length(&part,&part_chars)))
        return db_fail(s->db,DB_TYPE,ins->offset,"invalid UTF-8");
    out->type=args[0].type==DB_BINARY ? DB_BINARY : DB_TEXT;
    if (ins->op==OP_OVERLAY) {
        int octets;
        /* USING OCTETS counts bytes, cutting only between characters; a
         * binary string has octets only. */
        octets=ins->value.u.basic.integer==1 || args[0].type==DB_BINARY;
        if (octets) { chars=input.size; part_chars=part.size; }
        pos=args[2].u.basic.integer;
        if (pos<1 || (ins->index==4 && args[3].u.basic.integer<0))
            return db_fail(s->db,DB_RANGE,ins->offset,"invalid OVERLAY bounds");
        start=(size_t)(pos-1);
        if (start>chars) start=chars;
        needed=ins->index==4 ? (size_t)args[3].u.basic.integer : part_chars;
        end=start+(needed<chars-start?needed:chars-start);
        if (octets) {
            left=start; right=end;
            if (args[0].type!=DB_BINARY &&
                ((left<input.size && ((unsigned char)input.data[left]&192)==128) ||
                 (right<input.size && ((unsigned char)input.data[right]&192)==128)))
                return db_fail(s->db,DB_RANGE,ins->offset,"OVERLAY USING OCTETS would split a character");
        } else { left=boundary(input,start); right=boundary(input,end); }
        if (part.size>=DB_NONE-(input.size-(right-left))) goto limit;
        total=input.size-(right-left)+part.size;
        dst=(char *)db_text_alloc(s,total+1);
        if (!dst) return db_alloc_error(s->db);
        if (left) memcpy(dst,input.data,left);
        if (part.size) memcpy(dst+left,part.data,part.size);
        if (right<input.size) memcpy(dst+left+part.size,input.data+right,input.size-right);
    } else {
        pos=args[1].u.basic.integer;
        needed=pos>0?(size_t)pos:0;
        if (needed<=chars || !part_chars) {
            out->u.basic.text=input;
            if (needed<chars) out->u.basic.text.size=boundary(input,needed);
            return DB_OK;
        }
        needed-=chars;
        full=needed/part_chars;
        tail=boundary(part,needed%part_chars);
        if (tail>=DB_NONE-input.size || full>(DB_NONE-1-input.size-tail)/part.size) goto limit;
        total=input.size+full*part.size+tail;
        dst=(char *)db_text_alloc(s,total+1);
        if (!dst) return db_alloc_error(s->db);
        fill=ins->op==OP_LPAD ? dst : dst+input.size;
        if (input.size) memcpy(ins->op==OP_LPAD ? dst+total-input.size : dst,input.data,input.size);
        while (full--) { memcpy(fill,part.data,part.size); fill+=part.size; }
        if (tail) memcpy(fill,part.data,tail);
    }
    out->u.basic.text.data=dst; out->u.basic.text.size=total;
    return DB_OK;
limit:
    return db_fail(s->db,DB_LIMIT,ins->offset,"text exceeds host limit");
}

/* One UTF-8 scalar value starting at text[*at]; advances *at. Invalid
 * sequences count as one byte each. */
static unsigned long next_code(const db_text_t *text, size_t *at)
{
    const unsigned char *p;
    size_t i, n;
    unsigned long code;
    p = (const unsigned char *)text->data + *at;
    n = text->size - *at;
    if (p[0] < 128 || n < 2) { (*at)++; return p[0]; }
    i = p[0] >= 240 ? 4 : p[0] >= 224 ? 3 : p[0] >= 192 ? 2 : 1;
    if (i == 1 || i > n) { (*at)++; return p[0]; }
    code = (unsigned long)p[0] & (i == 2 ? 31UL : i == 3 ? 15UL : 7UL);
    for (n = 1; n < i; n++) code = (code << 6) | ((unsigned long)p[n] & 63UL);
    *at += i;
    return code;
}

static size_t encode_code(unsigned long c, char *out)
{
    if (c < 0x80) { if (out) out[0] = (char)c; return 1; }
    if (c < 0x800) {
        if (out) { out[0] = (char)(0xC0 | (c >> 6)); out[1] = (char)(0x80 | (c & 63)); }
        return 2;
    }
    if (c < 0x10000) {
        if (out) {
            out[0] = (char)(0xE0 | (c >> 12)); out[1] = (char)(0x80 | ((c >> 6) & 63));
            out[2] = (char)(0x80 | (c & 63));
        }
        return 3;
    }
    if (out) {
        out[0] = (char)(0xF0 | (c >> 18)); out[1] = (char)(0x80 | ((c >> 12) & 63));
        out[2] = (char)(0x80 | ((c >> 6) & 63)); out[3] = (char)(0x80 | (c & 63));
    }
    return 4;
}

/* Letters, marks and numbers continue a word for INITCAP. */
static int word_code(unsigned long c)
{
    int category;
    category = db_unicode_category(c);
    return category <= 10;         /* Lu..Lo, Mn..Me, Nd..No */
}

/* UPPER, LOWER and INITCAP over UTF-8 with Unicode simple case mappings. */
static db_status_t unicode_case(db_stmt_t *s, const db_instruction_t *ins, const db_text_t *input,
                                db_value_t *out)
{
    size_t at, used, pass;
    unsigned long c;
    int joined;
    char *dst;
    dst = NULL;
    used = 0;
    for (pass = 0; pass < 2; pass++) {
        used = 0;
        joined = 0;
        for (at = 0; at < input->size;) {
            c = next_code(input, &at);
            if (ins->op == OP_UPPER || (ins->op == OP_INITCAP && !joined)) c = db_unicode_upper(c);
            else c = db_unicode_lower(c);
            if (ins->op == OP_INITCAP) joined = word_code(c);
            used += encode_code(c, dst ? dst + used : NULL);
        }
        if (!pass) {
            dst = (char *)db_text_alloc(s, used + 1);
            if (!dst) return db_alloc_error(s->db);
        }
    }
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = used;
    return DB_OK;
}

/* TRANSLATE(text, from, to): each character of from becomes the character
 * at the same position of to, or is removed when to is shorter. */
static db_status_t translate_text(db_stmt_t *s, const db_value_t *args, db_value_t *out)
{
    const db_text_t *input, *from, *to;
    size_t at, f, t, start, from_index, to_index, used;
    unsigned long code;
    int found;
    char *dst;
    input = &args[0].u.basic.text;
    from = &args[1].u.basic.text;
    to = &args[2].u.basic.text;
    dst = (char *)db_text_alloc(s, input->size * 4 + 1);
    if (!dst) return db_alloc_error(s->db);
    used = 0;
    for (at = 0; at < input->size;) {
        start = at;
        code = next_code(input, &at);
        found = 0;
        for (f = from_index = 0; !found && f < from->size;) {
            if (next_code(from, &f) == code) found = 1;
            else from_index++;
        }
        if (!found) {
            memcpy(dst + used, input->data + start, at - start);
            used += at - start;
            continue;
        }
        for (t = to_index = 0; t < to->size && to_index < from_index; to_index++) (void)next_code(to, &t);
        if (t < to->size) {
            size_t begin;
            begin = t;
            (void)next_code(to, &t);
            memcpy(dst + used, to->data + begin, t - begin);
            used += t - begin;
        }
    }
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = used;
    return DB_OK;
}

/* ASCII (code of the first character), CHR (UTF-8 of a code point) and
 * WIDTH_BUCKET (equal-width histogram bucket, SQL:2023 T621). */
/* ENCODE(binary, format) and DECODE(text, format), format 'hex' or
 * 'base64' (RFC 4648 with padding; DECODE skips white space). */
db_status_t db_codec_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    static const char hex[] = "0123456789abcdef";
    static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const db_text_t *in, *format;
    char name[8], *dst;
    size_t i, n, used;
    int is_hex, a, b, quantum[4], filled, pad;
    if (args[0].type == DB_NULL || args[1].type == DB_NULL) return DB_OK;
    in = &args[0].u.basic.text;
    format = &args[1].u.basic.text;
    if (format->size >= sizeof(name)) goto unknown;
    for (i = 0; i < format->size; i++) {
        a = (unsigned char)format->data[i];
        name[i] = (char)(a >= 'A' && a <= 'Z' ? a + 'a' - 'A' : a);
    }
    name[format->size] = '\0';
    is_hex = !strcmp(name, "hex");
    if (!is_hex && strcmp(name, "base64")) goto unknown;
    if (ins->op == OP_ENCODE) {
        if (in->size > (DB_NONE - 4) / 2) goto too_large;
        n = is_hex ? 2 * in->size : (in->size + 2) / 3 * 4;
        dst = (char *)db_text_alloc(s, n + 1);
        if (!dst) return db_alloc_error(s->db);
        if (is_hex) {
            for (i = 0; i < in->size; i++) {
                dst[2 * i] = hex[(unsigned char)in->data[i] >> 4];
                dst[2 * i + 1] = hex[(unsigned char)in->data[i] & 15];
            }
        } else {
            for (i = used = 0; i < in->size; i += 3) {
                unsigned long bits;
                bits = (unsigned long)(unsigned char)in->data[i] << 16;
                if (i + 1 < in->size) bits |= (unsigned long)(unsigned char)in->data[i + 1] << 8;
                if (i + 2 < in->size) bits |= (unsigned long)(unsigned char)in->data[i + 2];
                dst[used++] = base64[(bits >> 18) & 63];
                dst[used++] = base64[(bits >> 12) & 63];
                dst[used++] = i + 1 < in->size ? base64[(bits >> 6) & 63] : '=';
                dst[used++] = i + 2 < in->size ? base64[bits & 63] : '=';
            }
        }
        dst[n] = '\0';
        out->type = DB_TEXT;
        out->u.basic.text.data = dst;
        out->u.basic.text.size = n;
        return DB_OK;
    }
    /* Hex holds two digits an octet, base64 four characters three. */
    dst = (char *)db_text_alloc(s, (is_hex ? in->size / 2 : in->size / 4 * 3) + 3);
    if (!dst) return db_alloc_error(s->db);
    used = 0;
    if (is_hex) {
        if (in->size % 2) goto invalid;
        for (i = 0; i < in->size; i += 2) {
            a = hex_digit(in->data[i]);
            b = hex_digit(in->data[i + 1]);
            if (a < 0 || b < 0) goto invalid;
            dst[used++] = (char)(a * 16 + b);
        }
    } else {
        filled = pad = 0;
        for (i = 0; i < in->size; i++) {
            const char *at;
            a = (unsigned char)in->data[i];
            if (a == ' ' || a == '\t' || a == '\n' || a == '\r') continue;
            if (a == '=') {
                if (filled < 2) goto invalid;
                pad++;
                quantum[filled++] = 0;
            } else {
                at = a ? strchr(base64, a) : NULL;
                if (!at || pad) goto invalid;
                quantum[filled++] = (int)(at - base64);
            }
            if (filled == 4) {
                unsigned long bits;
                bits = ((unsigned long)quantum[0] << 18) | ((unsigned long)quantum[1] << 12) |
                       ((unsigned long)quantum[2] << 6) | (unsigned long)quantum[3];
                dst[used++] = (char)((bits >> 16) & 255);
                if (pad < 2) dst[used++] = (char)((bits >> 8) & 255);
                if (pad < 1) dst[used++] = (char)(bits & 255);
                filled = 0;
                if (pad) pad = 3;          /* Nothing may follow the padding. */
            }
        }
        if (filled) goto invalid;
    }
    out->type = DB_BINARY;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = used;
    return DB_OK;
unknown:
    return db_fail(s->db, DB_RANGE, ins->offset, "unknown encoding: use 'hex' or 'base64'");
invalid:
    return db_fail(s->db, DB_RANGE, ins->offset, "invalid encoded binary string");
too_large:
    return db_fail(s->db, DB_LIMIT, ins->offset, "encoded binary string too large");
}

db_status_t db_code_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    size_t at, i;
    unsigned long code;
    char *dst;
    db_value_clear(out);
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    if (ins->op == OP_ASCII) {
        at = 0;
        out->type = DB_INTEGER;
        out->u.basic.integer = args[0].u.basic.text.size ? (long)next_code(&args[0].u.basic.text, &at) : 0;
        return DB_OK;
    }
    if (ins->op == OP_CHR) {
        if (args[0].u.basic.integer <= 0 || args[0].u.basic.integer > 0x10FFFFL ||
            (args[0].u.basic.integer >= 0xD800L && args[0].u.basic.integer <= 0xDFFFL))
            return db_fail(s->db, DB_RANGE, ins->offset, "CHR requires a Unicode code point");
        code = (unsigned long)args[0].u.basic.integer;
        dst = (char *)db_text_alloc(s, 5);
        if (!dst) return db_alloc_error(s->db);
        i = 0;
        if (code < 0x80UL) dst[i++] = (char)code;
        else if (code < 0x800UL) {
            dst[i++] = (char)(0xC0 | (code >> 6));
            dst[i++] = (char)(0x80 | (code & 0x3F));
        } else if (code < 0x10000UL) {
            dst[i++] = (char)(0xE0 | (code >> 12));
            dst[i++] = (char)(0x80 | ((code >> 6) & 0x3F));
            dst[i++] = (char)(0x80 | (code & 0x3F));
        } else {
            dst[i++] = (char)(0xF0 | (code >> 18));
            dst[i++] = (char)(0x80 | ((code >> 12) & 0x3F));
            dst[i++] = (char)(0x80 | ((code >> 6) & 0x3F));
            dst[i++] = (char)(0x80 | (code & 0x3F));
        }
        out->type = DB_TEXT;
        out->u.basic.text.data = dst;
        out->u.basic.text.size = i;
        return DB_OK;
    }
    {
        double x, low, high, width;
        long count, bucket;
        x = db_to_double(&args[0]);
        low = db_to_double(&args[1]);
        high = db_to_double(&args[2]);
        count = args[3].u.basic.integer;
        if (count <= 0) return db_fail(s->db, DB_RANGE, ins->offset, "WIDTH_BUCKET needs a positive count");
        if (low == high) return db_fail(s->db, DB_RANGE, ins->offset, "WIDTH_BUCKET bounds must differ");
        if (count == DB_INTEGER_MAX) return db_fail(s->db, DB_RANGE, ins->offset, "WIDTH_BUCKET count too large");
        width = high - low;
        if (low < high ? x < low : x > low) bucket = 0;
        else if (low < high ? x >= high : x <= high) bucket = count + 1;
        else {
            bucket = (long)((x - low) / width * (double)count) + 1;
            if (bucket > count) bucket = count;
            if (bucket < 1) bucket = 1;
        }
        out->type = DB_INTEGER;
        out->u.basic.integer = bucket;
        return DB_OK;
    }
}

/* ---- PostgreSQL's format() and quoting ---------------------------------- */

/* PostgreSQL's keywords other than its unreserved ones: quote_ident and
 * format's %I quote them (pg_get_keywords(), catcode other than U). */
static const char *const pg_keywords[] = {
    "all", "analyse", "analyze", "and", "any", "array", "as", "asc", "asymmetric", "authorization",
    "between", "bigint", "binary", "bit", "boolean", "both", "case", "cast", "char", "character",
    "check", "coalesce", "collate", "collation", "column", "concurrently", "constraint", "create",
    "cross", "current_catalog", "current_date", "current_role", "current_schema", "current_time",
    "current_timestamp", "current_user", "dec", "decimal", "default", "deferrable", "desc",
    "distinct", "do", "else", "end", "except", "exists", "extract", "false", "fetch", "float",
    "for", "foreign", "freeze", "from", "full", "grant", "greatest", "group", "grouping", "having",
    "ilike", "in", "initially", "inner", "inout", "int", "integer", "intersect", "interval", "into",
    "is", "isnull", "join", "json_array", "json_arrayagg", "json_object", "json_objectagg",
    "lateral", "leading", "least", "left", "like", "limit", "localtime", "localtimestamp",
    "national", "natural", "nchar", "none", "normalize", "not", "notnull", "null", "nullif",
    "numeric", "offset", "on", "only", "or", "order", "out", "outer", "overlaps", "overlay",
    "placing", "position", "precision", "primary", "real", "references", "returning", "right",
    "row", "select", "session_user", "setof", "similar", "smallint", "some", "substring",
    "symmetric", "system_user", "table", "tablesample", "then", "time", "timestamp", "to",
    "trailing", "treat", "trim", "true", "union", "unique", "user", "using", "values", "varchar",
    "variadic", "verbose", "when", "where", "window", "with", "xmlattributes", "xmlconcat",
    "xmlelement", "xmlexists", "xmlforest", "xmlnamespaces", "xmlparse", "xmlpi", "xmlroot",
    "xmlserialize", "xmltable"
};

static int pg_keyword(const char *s, size_t n)
{
    size_t lo, hi, mid;
    int cmp;
    lo = 0;
    hi = sizeof(pg_keywords) / sizeof(pg_keywords[0]);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        cmp = strncmp(pg_keywords[mid], s, n);
        if (!cmp) cmp = pg_keywords[mid][n] ? 1 : 0;
        if (!cmp) return 1;
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

/* An identifier as PostgreSQL's quote_ident writes it: as it is when it
 * is lower case letters, digits and underscores, starts with a letter or
 * an underscore and is no keyword; otherwise in double quotes, each one
 * inside doubled. The size; out may be NULL to measure. */
size_t db_quote_ident(const char *s, size_t n, char *out)
{
    size_t i, used;
    int safe;
    safe = n && ((s[0] >= 'a' && s[0] <= 'z') || s[0] == '_');
    for (i = 0; safe && i < n; i++)
        safe = (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_';
    if (safe && !pg_keyword(s, n)) {
        if (out) memcpy(out, s, n);
        return n;
    }
    used = 0;
    if (out) out[used] = '"';
    used++;
    for (i = 0; i < n; i++) {
        if (s[i] == '"') {
            if (out) out[used] = '"';
            used++;
        }
        if (out) out[used] = s[i];
        used++;
    }
    if (out) out[used] = '"';
    return used + 1;
}

/* A string as PostgreSQL's quote_literal writes it: in single quotes, each
 * one inside doubled, and with backslashes doubled behind an E when there
 * are any. */
size_t db_quote_literal(const char *s, size_t n, char *out)
{
    size_t i, used;
    used = 0;
    if (memchr(s, '\\', n)) {
        if (out) out[used] = 'E';
        used++;
    }
    if (out) out[used] = '\'';
    used++;
    for (i = 0; i < n; i++) {
        if (s[i] == '\'' || s[i] == '\\') {
            if (out) out[used] = s[i];
            used++;
        }
        if (out) out[used] = s[i];
        used++;
    }
    if (out) out[used] = '\'';
    return used + 1;
}

static db_status_t format_error(db_stmt_t *s, const db_instruction_t *ins, const char *message)
{
    return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, message);
}

/* Digits at *p (before end): the number, or -1 without one; too many
 * digits are an error. */
static long format_number(const char **p, const char *end, int *overflow)
{
    long n;
    if (*p >= end || **p < '0' || **p > '9') return -1;
    n = 0;
    while (*p < end && **p >= '0' && **p <= '9') {
        if (n > 100000000L) *overflow = 1;
        else n = n * 10 + (**p - '0');
        (*p)++;
    }
    return n;
}

/* A value's text as format writes it: PostgreSQL's output (t and f for
 * booleans, +HH for a whole-hour displacement). */
static db_text_t format_form(const db_value_t *v, char *buffer)
{
    db_text_t t;
    if (v->type == DB_BOOLEAN) {
        t.data = v->u.basic.integer ? "t" : "f";
        t.size = 1;
        return t;
    }
    t = db_text_form(v, buffer);
    if ((v->type == DB_TIMESTAMP_TZ || v->type == DB_TIME_TZ) && t.size >= 6 && t.data[t.size - 3] == ':' &&
        t.data[t.size - 2] == '0' && t.data[t.size - 1] == '0')
        t.size -= 3;
    return t;
}

/* The characters of UTF-8 text (continuation bytes do not count). */
static size_t format_chars(db_text_t t)
{
    size_t i, n;
    for (i = n = 0; i < t.size; i++) if (((unsigned char)t.data[i] & 0xC0) != 0x80) n++;
    return n;
}

/* PostgreSQL's format(text, ...): %s (the value's text, NULL as nothing),
 * %I (quote_ident; NULL an error) and %L (quote_literal; NULL unquoted),
 * each with an optional argument position n$, a - flag and a width (n,
 * * or *n$, from an argument), and %% for a percent sign. */
static db_status_t format_text(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    char buffer[DB_VALUE_TEXT];
    const char *p, *end, *start;
    char *dst;
    size_t used, count, next, pad, chars, size;
    int pass, overflow, left, type;
    long position, width, width_at;
    db_text_t text, piece;
    if (args[0].type == DB_NULL) return DB_OK;
    count = ins->index;
    dst = NULL;
    used = 0;
    for (pass = 0; pass < 2; pass++) {
        used = 0;
        next = 1;
        p = args[0].u.basic.text.data;
        end = p + args[0].u.basic.text.size;
        while (p < end) {
            const db_value_t *value;
            if (*p != '%') {
                start = p;
                while (p < end && *p != '%') p++;
                piece.data = start;
                piece.size = (size_t)(p - start);
                if (!append(dst, &used, piece)) goto too_large;
                continue;
            }
            if (++p >= end) return format_error(s, ins, "unterminated format() type specifier");
            if (*p == '%') {
                piece.data = "%";
                piece.size = 1;
                if (!append(dst, &used, piece)) goto too_large;
                p++;
                continue;
            }
            overflow = 0;
            left = 0;
            width = -1;
            width_at = -1;
            start = p;
            position = format_number(&p, end, &overflow);
            if (position >= 0 && p < end && *p == '$') {
                if (overflow) return format_error(s, ins, "number is out of range");
                if (!position) return format_error(s, ins, "format specifies argument 0, but arguments are "
                                                           "numbered from 1");
                p++;
            } else {
                p = start;
                position = -1;
            }
            while (p < end && *p == '-') { left = 1; p++; }
            if (p < end && *p == '*') {
                p++;
                start = p;
                width_at = format_number(&p, end, &overflow);
                if (width_at >= 0 && p < end && *p == '$') {
                    if (!width_at) return format_error(s, ins, "format specifies argument 0, but arguments are "
                                                               "numbered from 1");
                    p++;
                } else {
                    p = start;
                    width_at = 0;          /* the next argument */
                }
            } else width = format_number(&p, end, &overflow);
            if (overflow) return format_error(s, ins, "number is out of range");
            if (p >= end) return format_error(s, ins, "unterminated format() type specifier");
            type = *p++;
            if (type != 's' && type != 'I' && type != 'L') {
                char message[64];
                sprintf(message, "unrecognized format() type specifier \"%c\"", type);
                return format_error(s, ins, message);
            }
            if (width_at >= 0) {
                const db_value_t *w;
                if (width_at) next = (size_t)width_at;
                if (next >= count) return format_error(s, ins, "too few arguments for format()");
                w = &args[next++];
                width = 0;
                if (w->type == DB_INTEGER || w->type == DB_BIGINT) width = w->u.basic.integer;
                else if (w->type != DB_NULL) return db_fail(s->db, DB_TYPE, ins->offset,
                                                             "a format() width is an integer");
                if (width < 0) { left = 1; width = width == DB_INTEGER_MIN ? DB_INTEGER_MAX : -width; }
            }
            if (position > 0) next = (size_t)position;
            if (next >= count) return format_error(s, ins, "too few arguments for format()");
            value = &args[next++];
            if (value->type == DB_NULL) {
                if (type == 'I')
                    return db_fail_state(s->db, "22004", DB_RANGE, ins->offset,
                                         "null values cannot be formatted as an SQL identifier");
                text.data = type == 'L' ? "NULL" : "";
                text.size = type == 'L' ? 4 : 0;
                size = text.size;
            } else if (db_is_collection(value->type)) {
                /* An array as PostgreSQL prints it. */
                char *copy;
                size = db_array_pg_text(value->type, &value->u.basic.text, NULL, 0);
                copy = (char *)db_text_alloc(s, size + 1);
                if (!copy) return db_alloc_error(s->db);
                (void)db_array_pg_text(value->type, &value->u.basic.text, copy, size);
                text.data = copy;
                text.size = size;
                size = type == 's' ? text.size : type == 'I' ? db_quote_ident(text.data, text.size, NULL) :
                       db_quote_literal(text.data, text.size, NULL);
            } else {
                db_value_t shown;
                shown = db_zone_reading(s->db, value);
                text = format_form(&shown, buffer);
                size = type == 's' ? text.size : type == 'I' ? db_quote_ident(text.data, text.size, NULL) :
                       db_quote_literal(text.data, text.size, NULL);
            }
            chars = type == 's' || value->type == DB_NULL ? format_chars(text) : size - text.size +
                                                                                 format_chars(text);
            pad = width > 0 && (size_t)width > chars ? (size_t)width - chars : 0;
            if (pad > (size_t)DB_INTEGER_MAX || size >= DB_NONE - used - pad) goto too_large;
            if (dst && !left) memset(dst + used, ' ', pad);
            if (!left) used += pad;
            if (dst) {
                if (value->type == DB_NULL || type == 's') memcpy(dst + used, text.data, size);
                else if (type == 'I') (void)db_quote_ident(text.data, text.size, dst + used);
                else (void)db_quote_literal(text.data, text.size, dst + used);
            }
            used += size;
            if (dst && left) memset(dst + used, ' ', pad);
            if (left) used += pad;
        }
        if (pass == 0) {
            if (!used) break;
            dst = (char *)db_text_alloc(s, used + 1);
            if (!dst) return db_alloc_error(s->db);
        }
    }
    out->type = DB_TEXT;
    out->u.basic.text.data = dst ? dst : "";
    out->u.basic.text.size = used;
    return DB_OK;
too_large:
    return db_fail(s->db, DB_LIMIT, ins->offset, "string result exceeds host size");
}

db_status_t db_string_function(db_stmt_t *s, const db_instruction_t *ins,
                               const db_value_t *args, db_value_t *out)
{
    static const char digits[]="0123456789ABCDEF";
    db_op_t op;
    db_text_t input, needle, part;
    size_t used,i,start,end,j,n,chars;
    char *dst;
    int pass, joined, a,b;
    long copies;
    op=ins->op;
    if (op==OP_FORMAT) return format_text(s,ins,args,out);
    if (op==OP_CONCAT_WS && args->type==DB_NULL) return DB_OK;
    if (op!=OP_CONCAT && op!=OP_CONCAT_WS)
        for (i=0;i<ins->index;i++) if (args[i].type==DB_NULL) return DB_OK;
    if (op==OP_LPAD || op==OP_RPAD || op==OP_OVERLAY) return shape_text(s,ins,args,out);
    if (op==OP_SPLIT_PART) return split_part(s,ins,args,out);
    if (op==OP_TRANSLATE) return translate_text(s,args,out);
    input=args->u.basic.text;
    if (op==OP_UPPER || op==OP_LOWER || op==OP_INITCAP) {
        /* Non-ASCII UTF-8 maps by code point; other bytes keep the ASCII rules. */
        for (i=0; i<input.size && !((unsigned char)input.data[i]&0x80); i++) {}
        if (i<input.size && db_utf8_length(&input,&chars)) return unicode_case(s,ins,&input,out);
        if (op!=OP_INITCAP) {
            /* The same mapping as the general loop below, in one pass. */
            dst=input.size ? (char *)db_text_alloc(s,input.size+1) : NULL;
            if (input.size && !dst) return db_alloc_error(s->db);
            for (i=0;i<input.size;i++) {
                a=(unsigned char)input.data[i];
                if (op==OP_LOWER && a>='A' && a<='Z') a+='a'-'A';
                if (op==OP_UPPER && a>='a' && a<='z') a-='a'-'A';
                dst[i]=(char)a;
            }
            out->type=ins->result_type==DB_BINARY ? DB_BINARY : DB_TEXT;
            out->u.basic.text.data=dst?dst:""; out->u.basic.text.size=input.size;
            return DB_OK;
        }
    }
    dst=NULL;
    used=0;
    for (pass=0;pass<2;pass++) {
        used=0;
        if (op==OP_CONCAT || op==OP_PIPE || op==OP_CONCAT_WS) {
            char buffer[DB_VALUE_TEXT], separator[DB_VALUE_TEXT];
            db_text_t between;
            joined=0;
            between = op==OP_CONCAT_WS ? db_text_form(args, separator) : input;
            for (i=op==OP_CONCAT_WS?1:0;i<ins->index;i++) {
                if (args[i].type==DB_NULL) continue;
                if (joined && op==OP_CONCAT_WS && !append(dst,&used,between)) goto too_large;
                if (db_is_temporal(args[i].type)) {
                    /* As a cast to text writes it (timestamptz_model). */
                    db_text_t form;
                    form.data = buffer;
                    form.size = db_format_reading(s->db, &args[i], buffer);
                    if (!append(dst,&used,form)) goto too_large;
                } else if (args[i].type == DB_BOOLEAN && s->db->settings[DB_SETTING_BOOLEAN_TEXT]) {
                    /* PostgreSQL's: || casts (true), concat writes (t). */
                    db_text_t form;
                    form.data = op == OP_PIPE ? (args[i].u.basic.integer ? "true" : "false") :
                                (args[i].u.basic.integer ? "t" : "f");
                    form.size = strlen(form.data);
                    if (!append(dst,&used,form)) goto too_large;
                } else if (db_is_collection(args[i].type)) {
                    /* An array as PostgreSQL prints it. */
                    db_text_t form;
                    char *copy;
                    form.size = db_array_pg_text(args[i].type, &args[i].u.basic.text, NULL, 0);
                    copy = (char *)db_text_alloc(s, form.size + 1);
                    if (!copy) return db_alloc_error(s->db);
                    (void)db_array_pg_text(args[i].type, &args[i].u.basic.text, copy, form.size);
                    form.data = copy;
                    if (!append(dst,&used,form)) goto too_large;
                } else if (!append_form(dst,&used,&args[i], buffer)) goto too_large;
                joined=1;
            }
        } else if (op==OP_REPLACE) {
            needle=args[1].u.basic.text; start=0;
            do {
                end=locate(input,needle,start);
                part.data=input.size ? input.data+start : ""; part.size=end-start;
                if (!append(dst,&used,part)) goto too_large;
                if (end==input.size) break;
                if (!append(dst,&used,args[2].u.basic.text)) goto too_large;
                start=end+needle.size;
            } while (start<=input.size);
        } else if (op==OP_REPEAT) {
            copies=args[1].u.basic.integer;
            if (copies>0 && input.size) {
                if (input.size>(DB_NONE-1)/(unsigned long)copies) goto too_large;
                used=input.size*(size_t)copies;
                if (dst) {
                    memcpy(dst,input.data,input.size);
                    for (n=input.size;n<used;n+=j) {
                        j=n<used-n?n:used-n;
                        memcpy(dst+n,dst,j);
                    }
                }
            }
        } else if (op==OP_HEX) {
            if (input.size>(DB_NONE-1)/2) goto too_large;
            used=input.size*2;
            if (dst) for (i=0;i<input.size;i++) {
                a=(unsigned char)input.data[i];
                dst[2*i]=digits[a/16]; dst[2*i+1]=digits[a%16];
            }
        } else if (op==OP_UNHEX) {
            if (input.size%2) goto invalid_hex;
            used=input.size/2;
            for (i=0;i<used;i++) {
                a=hex_digit(input.data[2*i]); b=hex_digit(input.data[2*i+1]);
                if (a<0 || b<0) goto invalid_hex;
                if (dst) dst[i]=(char)(a*16+b);
            }
        } else {
            used=input.size;
            if (op==OP_REVERSE) {
                if (!dst && !db_utf8_length(&input,&chars))
                    return db_fail(s->db,DB_TYPE,ins->offset,"REVERSE requires UTF-8");
                if (dst) for (start=0;start<used;start=end) {
                    end=start+1;
                    while (end<used && ((unsigned char)input.data[end]&192)==128) end++;
                    memcpy(dst+used-end,input.data+start,end-start);
                }
            } else if (dst) for (i=0;i<used;i++) {
                a=(unsigned char)input.data[i];
                if (op==OP_INITCAP) {
                    /* Letters after a letter or digit are lowered, others raised. */
                    b=i ? (unsigned char)input.data[i-1] : ' ';
                    joined=(b>='a'&&b<='z')||(b>='A'&&b<='Z')||(b>='0'&&b<='9');
                    if (joined && a>='A' && a<='Z') a+='a'-'A';
                    if (!joined && a>='a' && a<='z') a-='a'-'A';
                }
                if (op==OP_LOWER && a>='A' && a<='Z') a+='a'-'A';
                if (op==OP_UPPER && a>='a' && a<='z') a-='a'-'A';
                dst[i]=(char)a;
            }
        }
        if (!pass) {
            if (!used) break;
            dst=(char *)db_text_alloc(s,used+1);
            if (!dst) return db_alloc_error(s->db);
        }
    }
    /* Binary operands of || and CONCAT make a binary string. */
    out->type=ins->result_type==DB_BINARY ? DB_BINARY : DB_TEXT;
    out->u.basic.text.data=dst?dst:""; out->u.basic.text.size=used;
    return DB_OK;
invalid_hex:
    return db_fail(s->db,DB_RANGE,ins->offset,"invalid hexadecimal text");
too_large:
    return db_fail(s->db,DB_LIMIT,ins->offset,"string result exceeds host size");
}

/* ---- Unicode normalization (UAX #15) --------------------------------- */

#define HANGUL_S 0xAC00UL
#define HANGUL_L 0x1100UL
#define HANGUL_V 0x1161UL
#define HANGUL_T 0x11A7UL
#define HANGUL_COUNT 11172UL
#define HANGUL_N 588UL                 /* V count 21 times T count 28 */

static int combining_class(unsigned long c)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = db_ccc_runs;
    while (hi - lo > 1) {
        mid = lo + (hi - lo) / 2;
        if (db_ccc_start[mid] <= c) lo = mid;
        else hi = mid;
    }
    return db_ccc_value[lo];
}

static int find_char(const unsigned long *chars, size_t count, unsigned long c, size_t *at)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (chars[mid] < c) lo = mid + 1;
        else hi = mid;
    }
    *at = lo;
    return lo < count && chars[lo] == c;
}

/* The full decomposition of c into out (NULL: only count it). */
static size_t decompose_char(unsigned long c, int compat, unsigned long *out)
{
    db_text_t text;
    size_t i, at, n;
    if (c >= HANGUL_S && c < HANGUL_S + HANGUL_COUNT) {
        c -= HANGUL_S;
        if (out) {
            out[0] = HANGUL_L + c / HANGUL_N;
            out[1] = HANGUL_V + c % HANGUL_N / 28;
            if (c % 28) out[2] = HANGUL_T + c % 28;
        }
        return c % 28 ? 3 : 2;
    }
    if (compat && find_char(db_compat_char, db_compat_count, c, &i)) {
        text.data = (const char *)db_compat_pool + db_compat_offset[i];
        text.size = (size_t)(db_compat_offset[i + 1] - db_compat_offset[i]);
    } else if (find_char(db_canonical_char, db_canonical_count, c, &i)) {
        text.data = (const char *)db_canonical_pool + db_canonical_offset[i];
        text.size = (size_t)(db_canonical_offset[i + 1] - db_canonical_offset[i]);
    } else {
        if (out) out[0] = c;
        return 1;
    }
    for (at = n = 0; at < text.size; n++) {
        c = next_code(&text, &at);
        if (out) out[n] = c;
    }
    return n;
}

/* The primary composite of a starter and a following character, or 0. */
static unsigned long compose_pair(unsigned long first, unsigned long second)
{
    size_t lo, hi, mid;
    const db_composite_t *e;
    if (first >= HANGUL_L && first < HANGUL_L + 19 && second >= HANGUL_V && second < HANGUL_V + 21)
        return HANGUL_S + ((first - HANGUL_L) * 21 + second - HANGUL_V) * 28;
    if (first >= HANGUL_S && first < HANGUL_S + HANGUL_COUNT && (first - HANGUL_S) % 28 == 0 &&
        second > HANGUL_T && second < HANGUL_T + 28)
        return first + second - HANGUL_T;
    lo = 0;
    hi = db_composite_count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        e = &db_composites[mid];
        if (e->first < first || (e->first == first && e->second < second)) lo = mid + 1;
        else hi = mid;
    }
    e = &db_composites[lo];
    return lo < db_composite_count && e->first == first && e->second == second ? e->composite : 0;
}

/* NORMALIZE(text [, form]) and text IS [form] NORMALIZED: decompose,
 * order combining marks by class, and compose for NFC and NFKC. */
db_status_t db_normalize(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *arg, db_value_t *out)
{
    const db_text_t *input;
    unsigned long *codes, c, composite, starter;
    size_t at, n, count, i, j, kept, starter_at, used;
    int form, compat, last, cc;
    char *dst;
    form = (int)ins->value.u.basic.integer;
    compat = form >= 2;
    input = &arg->u.basic.text;
    db_value_clear(out);
    if (arg->type == DB_NULL) return DB_OK;
    if (!db_utf8_length(input, &count))
        return db_fail(s->db, DB_TYPE, ins->offset, "NORMALIZE needs valid UTF-8 text");
    for (at = n = 0; at < input->size;) n += decompose_char(next_code(input, &at), compat, NULL);
    codes = (unsigned long *)db_alloc(s->db, (n + 1) * sizeof(*codes));
    if (!codes) return db_alloc_error(s->db);
    for (at = n = 0; at < input->size;) n += decompose_char(next_code(input, &at), compat, codes + n);
    /* Canonical order: a stable sort of each run of non-starters. */
    for (i = 1; i < n; i++) {
        c = codes[i];
        cc = combining_class(c);
        for (j = i; cc && j > 0 && combining_class(codes[j - 1]) > cc; j--) codes[j] = codes[j - 1];
        codes[j] = c;
    }
    if (form == 0 || form == 2) {
        /* Compose each character with the last starter it is not blocked from. */
        kept = n ? 1 : 0;
        starter_at = 0;
        starter = n ? codes[0] : 0;
        last = 0;                      /* No primary composite starts with a non-starter. */
        for (i = 1; i < n; i++) {
            c = codes[i];
            cc = combining_class(c);
            composite = compose_pair(starter, c);
            if (composite && (last < cc || last == 0)) {
                codes[starter_at] = starter = composite;
                continue;
            }
            if (!cc) {
                starter_at = kept;
                starter = c;
            }
            last = cc;
            codes[kept++] = c;
        }
        n = kept;
    }
    for (i = used = 0; i < n; i++) used += encode_code(codes[i], NULL);
    if (ins->op == OP_IS_NORMALIZED) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = used == input->size;
        for (i = at = 0; out->u.basic.integer && i < n; i++)
            if (next_code(input, &at) != codes[i]) out->u.basic.integer = 0;
        db_free(s->db, codes);
        return DB_OK;
    }
    dst = (char *)db_text_alloc(s, used + 1);
    if (!dst) { db_free(s->db, codes); return db_alloc_error(s->db); }
    for (i = used = 0; i < n; i++) used += encode_code(codes[i], dst + used);
    db_free(s->db, codes);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = used;
    return DB_OK;
}

/* Collations (SQL:2023 F690). Text is read one code point at a time, its
 * canonical decomposition expanded, case folded for NOCASE, combining
 * marks dropped for NOACCENT. UNICODE compares that letter by letter,
 * then with the marks, then by case (lowercase first), then by code
 * point, so only identical strings are equal. */
#define READ_FOLD 1
#define READ_STRIP 2
#define READ_CASE 4                     /* Each letter's case: 1 uppercase, 0 otherwise. */

typedef struct collate_reader {
    db_text_t text;
    size_t at, count, next;
    unsigned long pending[32];          /* The current character's decomposition. */
    int mode;
} collate_reader_t;

static void reader_open(collate_reader_t *r, const db_text_t *text, int mode)
{
    r->text = *text;
    r->at = r->count = r->next = 0;
    r->mode = mode;
}

static int reader_next(collate_reader_t *r, unsigned long *out)
{
    unsigned long c;
    for (;;) {
        if (r->next < r->count) {
            c = r->pending[r->next++];
            if ((r->mode & READ_STRIP) && combining_class(c)) continue;
            if (r->mode & READ_CASE) *out = db_unicode_lower(c) != c;
            else *out = r->mode & READ_FOLD ? db_unicode_lower(c) : c;
            return 1;
        }
        if (r->at >= r->text.size) return 0;
        c = next_code(&r->text, &r->at);
        if (c < 0x80) {
            /* ASCII has no decomposition and no marks. */
            if (r->mode & READ_CASE) *out = c >= 'A' && c <= 'Z';
            else *out = (r->mode & READ_FOLD) && c >= 'A' && c <= 'Z' ? c + 32 : c;
            return 1;
        }
        r->count = decompose_char(c, 0, r->pending);
        r->next = 0;
    }
}

static int compare_read(const db_text_t *a, const db_text_t *b, int mode)
{
    collate_reader_t x, y;
    unsigned long p, q;
    int more_a, more_b;
    reader_open(&x, a, mode);
    reader_open(&y, b, mode);
    for (;;) {
        more_a = reader_next(&x, &p);
        more_b = reader_next(&y, &q);
        if (!more_a || !more_b) return more_a - more_b;
        if (p != q) return p < q ? -1 : 1;
    }
}

static int compare_bytes(const db_text_t *a, const db_text_t *b)
{
    size_t n;
    int c;
    n = a->size < b->size ? a->size : b->size;
    c = n ? memcmp(a->data, b->data, n) : 0;
    if (c) return c < 0 ? -1 : 1;
    return (a->size > b->size) - (a->size < b->size);
}

/* The text a collation reads: CHAR values and RTRIM without trailing spaces. */
static db_text_t collated_text(int collation, const db_value_t *v)
{
    db_text_t t;
    t = v->u.basic.text;
    if (v->u.basic.integer || collation == DB_COLLATE_RTRIM)
        while (t.size && t.data[t.size - 1] == ' ') t.size--;
    return t;
}

int db_collate_pick(int left, int right)
{
    if (left & DB_COLLATE_EXPLICIT) return left & 0x7F;
    if (right & DB_COLLATE_EXPLICIT) return right & 0x7F;
    return (left ? left : right) & 0x7F;
}

int db_collate_compare(int collation, const db_value_t *a, const db_value_t *b)
{
    db_text_t x, y;
    int c;
    collation &= 0x7F;
    if (collation > DB_COLLATE_RANGE)
        return db_range_compare(DB_PG_INT4RANGE + collation - DB_COLLATE_RANGE - 1, a, b);
    x = collated_text(collation, a);
    y = collated_text(collation, b);
    switch (collation) {
    case DB_COLLATE_NOCASE: return compare_read(&x, &y, READ_FOLD);
    case DB_COLLATE_NOACCENT: return compare_read(&x, &y, READ_FOLD | READ_STRIP);
    case DB_COLLATE_UNICODE:
        c = compare_read(&x, &y, READ_FOLD | READ_STRIP);
        if (!c) c = compare_read(&x, &y, READ_FOLD);
        if (!c) c = compare_read(&x, &y, READ_CASE);
        return c ? c : compare_bytes(&x, &y);
    default: return compare_bytes(&x, &y);
    }
}

unsigned long db_collate_hash(int collation, const db_value_t *v)
{
    collate_reader_t r;
    db_text_t t;
    unsigned long hash, c;
    collation &= 0x7F;
    if (collation > DB_COLLATE_RANGE) return db_range_hash(DB_PG_INT4RANGE + collation - DB_COLLATE_RANGE - 1, v);
    t = collated_text(collation, v);
    if (collation != DB_COLLATE_NOCASE && collation != DB_COLLATE_NOACCENT)
        return ds_hash_fnv1a32(t.data, t.size);
    reader_open(&r, &t, collation == DB_COLLATE_NOCASE ? READ_FOLD : READ_FOLD | READ_STRIP);
    hash = 2166136261UL;
    while (reader_next(&r, &c)) {
        hash = ((hash ^ (c & 0xFFUL)) * 16777619UL) & 0xFFFFFFFFUL;
        hash = ((hash ^ (c >> 8)) * 16777619UL) & 0xFFFFFFFFUL;
    }
    return hash;
}

int db_collate_folds(int collation)
{
    collation &= 0x7F;
    return collation == DB_COLLATE_NOCASE || collation == DB_COLLATE_NOACCENT;
}

/* UTF-8 for contrib.c: a scalar value at *at (advancing it), and one
 * written to out (NULL: only counted). */
unsigned long db_utf8_next(const db_text_t *text, size_t *at)
{
    return next_code(text, at);
}

size_t db_utf8_put(unsigned long c, char *out)
{
    return encode_code(c, out);
}

/* unaccent's letters that no canonical decomposition takes apart, as
 * PostgreSQL's unaccent.rules gives them (ligatures, strokes, symbols
 * and quotes too). */
static const struct { unsigned long c; const char *to; } unaccent_extra[] = {
    {0x00A9, "(C)"}, {0x00AB, "<<"}, {0x00AD, "-"}, {0x00AE, "(R)"}, {0x00B1, "+/-"}, {0x00BB, ">>"},
    {0x00BC, " 1/4"}, {0x00BD, " 1/2"}, {0x00BE, " 3/4"}, {0x00C6, "AE"}, {0x00D0, "D"}, {0x00D7, "x"},
    {0x00D8, "O"}, {0x00DE, "TH"}, {0x00DF, "ss"}, {0x00E6, "ae"}, {0x00F0, "d"}, {0x00F7, "/"},
    {0x00F8, "o"}, {0x00FE, "th"}, {0x0110, "D"}, {0x0111, "d"}, {0x0126, "H"}, {0x0127, "h"},
    {0x0131, "i"}, {0x0132, "IJ"}, {0x0133, "ij"}, {0x0138, "q"}, {0x013F, "L"}, {0x0140, "l"},
    {0x0141, "L"}, {0x0142, "l"}, {0x0149, "'n"}, {0x014A, "N"}, {0x014B, "n"}, {0x0152, "OE"},
    {0x0153, "oe"}, {0x0166, "T"}, {0x0167, "t"}, {0x017F, "s"}, {0x0180, "b"}, {0x0181, "B"},
    {0x0182, "B"}, {0x0183, "b"}, {0x0187, "C"}, {0x0188, "c"}, {0x0189, "D"}, {0x018A, "D"},
    {0x018B, "D"}, {0x018C, "d"}, {0x0190, "E"}, {0x0191, "F"}, {0x0192, "f"}, {0x0193, "G"},
    {0x0195, "hv"}, {0x0196, "I"}, {0x0197, "I"}, {0x0198, "K"}, {0x0199, "k"}, {0x019A, "l"},
    {0x019D, "N"}, {0x019E, "n"}, {0x01A2, "OI"}, {0x01A3, "oi"}, {0x01A4, "P"}, {0x01A5, "p"},
    {0x01AB, "t"}, {0x01AC, "T"}, {0x01AD, "t"}, {0x01AE, "T"}, {0x01B2, "V"}, {0x01B3, "Y"},
    {0x01B4, "y"}, {0x01B5, "Z"}, {0x01B6, "z"}, {0x01C4, "DZ"}, {0x01C5, "Dz"}, {0x01C6, "dz"},
    {0x01C7, "LJ"}, {0x01C8, "Lj"}, {0x01C9, "lj"}, {0x01CA, "NJ"}, {0x01CB, "Nj"}, {0x01CC, "nj"},
    {0x01E4, "G"}, {0x01E5, "g"}, {0x01F1, "DZ"}, {0x01F2, "Dz"}, {0x01F3, "dz"}, {0x0221, "d"},
    {0x0224, "Z"}, {0x0225, "z"}, {0x0234, "l"}, {0x0235, "n"}, {0x0236, "t"}, {0x0237, "j"},
    {0x0238, "db"}, {0x0239, "qp"}, {0x023A, "A"}, {0x023B, "C"}, {0x023C, "c"}, {0x023D, "L"},
    {0x023E, "T"}, {0x023F, "s"}, {0x0240, "z"}, {0x0243, "B"}, {0x0244, "U"}, {0x0246, "E"},
    {0x0247, "e"}, {0x0248, "J"}, {0x0249, "j"}, {0x024C, "R"}, {0x024D, "r"}, {0x024E, "Y"},
    {0x024F, "y"}, {0x02B9, "'"}, {0x02BA, "\""}, {0x02BB, "'"}, {0x02BC, "'"}, {0x02BD, "'"},
    {0x02C8, "'"}, {0x02CB, "`"}, {0x02CD, "_"}, {0x02D0, ":"}, {0x02DC, "~"}, {0x1E9E, "SS"},
    {0x2002, " "}, {0x2003, " "}, {0x2004, " "}, {0x2005, " "}, {0x2006, " "}, {0x2008, " "},
    {0x2009, " "}, {0x200A, " "}, {0x2010, "-"}, {0x2011, "-"}, {0x2012, "-"}, {0x2013, "-"},
    {0x2014, "-"}, {0x2015, "-"}, {0x2018, "'"}, {0x2019, "'"}, {0x201A, ","}, {0x201B, "'"},
    {0x201C, "\""}, {0x201D, "\""}, {0x201E, ",,"}, {0x201F, "\""}, {0x2024, "."}, {0x2025, ".."},
    {0x2026, "..."}, {0x2039, "<"}, {0x203A, ">"}, {0x2044, "/"}, {0x20A0, "CE"}, {0x20A2, "Cr"},
    {0x20A3, "Fr."}, {0x20A4, "L."}, {0x20A7, "Pts"}, {0x20B9, "Rs"}, {0x2100, "a/c"}, {0x2101, "a/s"},
    {0x2103, "\xC2\xB0" "C"}, {0x2105, "c/o"}, {0x2106, "c/u"}, {0x2109, "\xC2\xB0" "F"}, {0x2116, "No"},
    {0x2117, "(P)"}, {0x2120, "SM"}, {0x2121, "TEL"}, {0x2122, "TM"}, {0x2212, "-"}, {0x2215, "/"},
    {0x2216, "\\"}, {0x2217, "*"}, {0x2223, "|"}, {0x2236, ":"}, {0x223C, "~"}, {0x2264, "<="},
    {0x2265, ">="}, {0xFB00, "ff"}, {0xFB01, "fi"}, {0xFB02, "fl"}, {0xFB03, "ffi"}, {0xFB04, "ffl"},
    {0xFB05, "st"}, {0xFB06, "st"}
};

static const char *unaccented(unsigned long c)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = sizeof(unaccent_extra) / sizeof(unaccent_extra[0]);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (unaccent_extra[mid].c < c) lo = mid + 1;
        else hi = mid;
    }
    return lo < sizeof(unaccent_extra) / sizeof(unaccent_extra[0]) && unaccent_extra[lo].c == c ?
           unaccent_extra[lo].to : NULL;
}

/* unaccent(text): each letter without its accents (canonically
 * decomposed, its combining marks dropped, then composed back), and the
 * letters, ligatures and symbols unaccented lists as theirs. */
db_status_t db_unaccent_text(db_stmt_t *s, const db_text_t *in, db_text_t *out)
{
    unsigned long parts[32], c;
    const char *to;
    size_t used, at, n, k;
    char *data;
    int pass;
    data = NULL;
    used = 0;
    for (pass = 0; pass < 2; pass++) {
        used = 0;
        for (at = 0; at < in->size;) {
            c = next_code(in, &at);
            if (c < 0x80) {
                if (data) data[used] = (char)c;
                used++;
                continue;
            }
            to = unaccented(c);
            if (to) {
                if (data) memcpy(data + used, to, strlen(to));
                used += strlen(to);
                continue;
            }
            n = decompose_char(c, 0, NULL);
            if (n > sizeof(parts) / sizeof(parts[0])) n = 0;
            if (n) (void)decompose_char(c, 0, parts);
            /* A letter with marks: the letter alone; a mark alone stays. */
            if (n > 1 && !combining_class(parts[0])) {
                for (k = 1; k < n && combining_class(parts[k]); k++) continue;
                if (k == n) n = 1;
                else n = 0;
            } else n = 0;
            used += encode_code(n ? parts[0] : c, data ? data + used : NULL);
        }
        if (pass) break;
        data = (char *)db_text_alloc(s, used + 1);
        if (!data) return db_alloc_error(s->db);
    }
    data[used] = '\0';
    out->data = data;
    out->size = used;
    return DB_OK;
}

/* LIKE under NOCASE reads each character lowercased; under NOACCENT also
 * decomposed without its marks, so one character stays one character. */
db_status_t db_collate_fold(db_stmt_t *s, int collation, const db_text_t *in, db_text_t *out)
{
    collate_reader_t r;
    unsigned long c;
    size_t used, at;
    char *data;
    int pass;
    collation &= 0x7F;
    data = NULL;
    used = 0;
    for (pass = 0; pass < 2; pass++) {
        used = 0;
        if (collation == DB_COLLATE_NOACCENT) {
            reader_open(&r, in, READ_FOLD | READ_STRIP);
            while (reader_next(&r, &c)) used += encode_code(c, data ? data + used : NULL);
        } else {
            for (at = 0; at < in->size;) {
                c = db_unicode_lower(next_code(in, &at));
                used += encode_code(c, data ? data + used : NULL);
            }
        }
        if (pass) break;
        data = (char *)db_text_alloc(s, used + 1);
        if (!data) return db_alloc_error(s->db);
    }
    data[used] = '\0';
    out->data = data;
    out->size = used;
    return DB_OK;
}
