#include "internal.h"

/* A sizing pass precedes allocation for variable-size byte operations. */
static int append(char *dst, size_t *used, db_text_t part)
{
    if (part.size >= DB_NONE - *used) return 0;
    if (dst && part.size) memcpy(dst+*used,part.data,part.size);
    *used += part.size;
    return 1;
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
    if (!db_utf8_length(&input,&chars) || !db_utf8_length(&part,&part_chars))
        return db_fail(s->db,DB_TYPE,ins->offset,"invalid UTF-8");
    out->type=DB_TEXT;
    if (ins->op==OP_OVERLAY) {
        pos=args[2].u.basic.integer;
        if (pos<1 || (ins->index==4 && args[3].u.basic.integer<0))
            return db_fail(s->db,DB_RANGE,ins->offset,"invalid OVERLAY bounds");
        start=(size_t)(pos-1);
        if (start>chars) start=chars;
        needed=ins->index==4 ? (size_t)args[3].u.basic.integer : part_chars;
        end=start+(needed<chars-start?needed:chars-start);
        left=boundary(input,start); right=boundary(input,end);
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
    if (op==OP_CONCAT_WS && args->type==DB_NULL) return DB_OK;
    if (op!=OP_CONCAT && op!=OP_CONCAT_WS)
        for (i=0;i<ins->index;i++) if (args[i].type==DB_NULL) return DB_OK;
    if (op==OP_LPAD || op==OP_RPAD || op==OP_OVERLAY) return shape_text(s,ins,args,out);
    if (op==OP_SPLIT_PART) return split_part(s,ins,args,out);
    input=args->u.basic.text;
    dst=NULL;
    used=0;
    for (pass=0;pass<2;pass++) {
        used=0;
        if (op==OP_CONCAT || op==OP_PIPE || op==OP_CONCAT_WS) {
            joined=0;
            for (i=op==OP_CONCAT_WS?1:0;i<ins->index;i++) {
                if (args[i].type==DB_NULL) continue;
                if (joined && op==OP_CONCAT_WS && !append(dst,&used,input)) goto too_large;
                if (!append(dst,&used,args[i].u.basic.text)) goto too_large;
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
    out->type=DB_TEXT; out->u.basic.text.data=dst?dst:""; out->u.basic.text.size=used;
    return DB_OK;
invalid_hex:
    return db_fail(s->db,DB_RANGE,ins->offset,"invalid hexadecimal text");
too_large:
    return db_fail(s->db,DB_LIMIT,ins->offset,"string result exceeds host size");
}
