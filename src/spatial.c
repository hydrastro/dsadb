/* Spatial values (SQL/MM Part 3, OGC Simple Features; PostGIS's and
 * MySQL's names): two-dimensional geometries kept as their well-known
 * text, with PostGIS's "SRID=n;" in front when they have a reference
 * system: POINT, LINESTRING, POLYGON, their MULTI forms and
 * GEOMETRYCOLLECTION, any of them EMPTY. Functions read the text each
 * time; constructors and functions that make geometries write it
 * canonically (PostGIS's ST_AsText: no spaces after commas, MULTIPOINT's
 * points in parentheses, coordinates in the fewest digits that read back
 * exactly).
 *
 * Measures are planar (ST_DistanceSphere and MySQL's ST_Distance_Sphere
 * excepted). The predicates follow the DE-9IM definitions for points,
 * lines and polygons: a polygon's boundary is its rings, a line's its two
 * ends unless it closes, and ST_Contains (b in a, a point of b's interior
 * in a's interior), ST_Covers (b in a), ST_Intersects, ST_Disjoint,
 * ST_Within, ST_CoveredBy, ST_Equals, ST_Touches and ST_DWithin decide
 * with exact orientation tests where floating point would be unsure. */
#include "internal.h"

#include <dsa/algorithms/geometry.h>
#include <dsa/structures/rtree.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DSADB_OMIT_SPATIAL
/* This build leaves spatial functions out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

static db_status_t omitted(db_t *db)
{
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "spatial support is not in this build (OMIT=spatial)");
}

int db_spatial_argument(db_op_t op, size_t i) { (void)op; (void)i; return 0; }
int db_spatial_candidates(db_stmt_t *s, const db_spatial_window_t *window, db_spatial_result_t *result)
{
    (void)s; (void)window; (void)result;
    return 0;
}
int db_spatial_covers_all(const db_stmt_t *s, const db_spatial_window_t *window) { (void)s; (void)window; return 0; }
double db_spatial_share(const db_stmt_t *s, const db_spatial_window_t *window) { (void)s; (void)window; return -1.0; }
int db_spatial_decode(db_stmt_t *s, const db_value_t *window, db_spatial_window_t *out)
{
    (void)s; (void)window; (void)out;
    return 0;
}
void db_spatial_drop(db_index_t *ix) { (void)ix; }
int db_spatial_expand(db_spatial_window_t *window, const db_value_t *radius) { (void)window; (void)radius; return 0; }
db_status_t db_spatial_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    (void)ins; (void)args; (void)out;
    return omitted(s->db);
}
void db_spatial_note(db_index_t *ix, size_t pos) { (void)ix; (void)pos; }
void db_spatial_release(db_stmt_t *s) { (void)s; }
db_status_t db_spatial_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    (void)ins; (void)args; (void)out;
    return omitted(s->db);
}
int db_spatial_valid(const db_index_t *ix) { (void)ix; return 1; }
int db_spatial_warm(const db_stmt_t *s) { (void)s; return 0; }
int db_spatial_built(const db_stmt_t *s) { (void)s; return 0; }

#else

enum { G_POINT = 1, G_LINE, G_POLYGON, G_MULTIPOINT, G_MULTILINE, G_MULTIPOLYGON, G_COLLECTION };

typedef struct ring {
    size_t first, count;           /* Its points: xy[2 * first ...]. */
} ring_t;

typedef struct part {
    int kind;                      /* G_POINT, G_LINE or G_POLYGON. */
    size_t ring, rings;            /* Its rings: a point's and a line's one, a polygon's outer first. */
    size_t member;                 /* A collection's member it belongs to. */
} part_t;

typedef struct geom {
    db_t *db;
    int type, failed, borrowed;
    long srid;
    double *xy;
    ring_t *rings;
    part_t *parts;
    int *members;                  /* A collection's members' types. */
    size_t points, ring_count, part_count, member_count;
    size_t point_cap, ring_cap, part_cap, member_cap;
} geom_t;

static const char *const type_names[] = {
    "", "POINT", "LINESTRING", "POLYGON", "MULTIPOINT", "MULTILINESTRING", "MULTIPOLYGON", "GEOMETRYCOLLECTION"
};

static void geom_init(db_t *db, geom_t *g)
{
    memset(g, 0, sizeof(*g));
    g->db = db;
}

static void geom_free(geom_t *g)
{
    if (g->borrowed) return;
    db_free(g->db, g->xy);
    db_free(g->db, g->rings);
    db_free(g->db, g->parts);
    db_free(g->db, g->members);
    g->xy = NULL;
    g->rings = NULL;
    g->parts = NULL;
    g->members = NULL;
}

/* Room for one more of size bytes in *items (count used, *cap held). */
static int room(geom_t *g, void **items, size_t count, size_t *cap, size_t size)
{
    void *grown;
    size_t capacity;
    if (count < *cap) return 1;
    capacity = *cap ? 2 * *cap : 8;
    grown = db_alloc(g->db, capacity * size);
    if (!grown) { g->failed = 1; return 0; }
    if (count) memcpy(grown, *items, count * size);
    db_free(g->db, *items);
    *items = grown;
    *cap = capacity;
    return 1;
}

static int add_point(geom_t *g, double x, double y)
{
    if (!room(g, (void **)&g->xy, g->points, &g->point_cap, 2 * sizeof(double))) return 0;
    g->xy[2 * g->points] = x;
    g->xy[2 * g->points + 1] = y;
    g->points++;
    return 1;
}

static int add_ring(geom_t *g, size_t first)
{
    if (!room(g, (void **)&g->rings, g->ring_count, &g->ring_cap, sizeof(ring_t))) return 0;
    g->rings[g->ring_count].first = first;
    g->rings[g->ring_count].count = g->points - first;
    g->ring_count++;
    return 1;
}

static int add_part(geom_t *g, int kind, size_t ring)
{
    if (!room(g, (void **)&g->parts, g->part_count, &g->part_cap, sizeof(part_t))) return 0;
    g->parts[g->part_count].kind = kind;
    g->parts[g->part_count].ring = ring;
    g->parts[g->part_count].rings = g->ring_count - ring;
    g->parts[g->part_count].member = g->member_count ? g->member_count - 1 : 0;
    g->part_count++;
    return 1;
}

static int add_member(geom_t *g, int type)
{
    if (!room(g, (void **)&g->members, g->member_count, &g->member_cap, sizeof(int))) return 0;
    g->members[g->member_count++] = type;
    return 1;
}

#define X(g, i) ((g)->xy[2 * (i)])
#define Y(g, i) ((g)->xy[2 * (i) + 1])

/* ---- well-known text ---------------------------------------------------- */

typedef struct reader {
    const char *text;
    size_t size, at;
    const char *error;
} reader_t;

static void skip_space(reader_t *r)
{
    while (r->at < r->size && (r->text[r->at] == ' ' || r->text[r->at] == '\t' || r->text[r->at] == '\n' ||
                               r->text[r->at] == '\r'))
        r->at++;
}

static int take_char(reader_t *r, char c)
{
    skip_space(r);
    if (r->at < r->size && r->text[r->at] == c) { r->at++; return 1; }
    return 0;
}

static int need_char(reader_t *r, char c)
{
    if (take_char(r, c)) return 1;
    if (!r->error) r->error = c == '(' ? "expected ( in well-known text" : c == ')' ?
                              "expected ) in well-known text" : "expected , in well-known text";
    return 0;
}

static int take_word(reader_t *r, const char *word)
{
    size_t n, i;
    skip_space(r);
    n = strlen(word);
    if (r->at + n > r->size) return 0;
    for (i = 0; i < n; i++) {
        char c;
        c = r->text[r->at + i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c != word[i]) return 0;
    }
    if (r->at + n < r->size) {
        char c;
        c = r->text[r->at + n];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') return 0;
    }
    r->at += n;
    return 1;
}

static int read_number(reader_t *r, double *out)
{
    char buffer[64];
    char *end;
    size_t n;
    skip_space(r);
    n = 0;
    while (r->at < r->size && n < sizeof(buffer) - 1) {
        char c;
        c = r->text[r->at];
        if (!((c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E')) break;
        buffer[n++] = c;
        r->at++;
    }
    buffer[n] = '\0';
    if (!n) {
        if (!r->error) r->error = "expected a number in well-known text";
        return 0;
    }
    *out = strtod(buffer, &end);
    if (*end || *out != *out || *out > 1.7976931348623157e308 || *out < -1.7976931348623157e308) {
        if (!r->error) r->error = "invalid number in well-known text";
        return 0;
    }
    return 1;
}

static int read_coord(reader_t *r, geom_t *g)
{
    double x, y;
    if (!read_number(r, &x) || !read_number(r, &y)) return 0;
    skip_space(r);
    if (r->at < r->size && ((r->text[r->at] >= '0' && r->text[r->at] <= '9') || r->text[r->at] == '-' ||
                            r->text[r->at] == '.')) {
        r->error = "only two-dimensional geometries are supported";
        return 0;
    }
    if (!add_point(g, x, y)) { r->error = "out of memory"; return 0; }
    return 1;
}

/* ( x y, x y, ... ): a line's or a ring's points. */
static int read_points(reader_t *r, geom_t *g, int ring)
{
    size_t first, n;
    first = g->points;
    if (!need_char(r, '(')) return 0;
    do {
        if (!read_coord(r, g)) return 0;
    } while (take_char(r, ','));
    if (!need_char(r, ')')) return 0;
    n = g->points - first;
    if (!ring && n < 2) { r->error = "a LINESTRING has at least two points"; return 0; }
    if (ring && (n < 4 || X(g, first) != X(g, g->points - 1) || Y(g, first) != Y(g, g->points - 1))) {
        r->error = "a POLYGON's rings are closed and have at least four points";
        return 0;
    }
    if (!add_ring(g, first)) { r->error = "out of memory"; return 0; }
    return 1;
}

static int read_polygon_body(reader_t *r, geom_t *g)
{
    size_t ring;
    ring = g->ring_count;
    if (!need_char(r, '(')) return 0;
    do {
        if (!read_points(r, g, 1)) return 0;
    } while (take_char(r, ','));
    if (!need_char(r, ')')) return 0;
    if (!add_part(g, G_POLYGON, ring)) { r->error = "out of memory"; return 0; }
    return 1;
}

static int read_tagged(reader_t *r, geom_t *g, int nested);

static int read_body(reader_t *r, geom_t *g, int type, int nested)
{
    size_t ring;
    if (take_word(r, "Z") || take_word(r, "M") || take_word(r, "ZM")) {
        r->error = "only two-dimensional geometries are supported";
        return 0;
    }
    if (take_word(r, "EMPTY")) return 1;
    switch (type) {
    case G_POINT:
        ring = g->ring_count;
        if (!need_char(r, '(') || !read_coord(r, g) || !need_char(r, ')')) return 0;
        if (!add_ring(g, g->points - 1) || !add_part(g, G_POINT, ring)) { r->error = "out of memory"; return 0; }
        return 1;
    case G_LINE:
        ring = g->ring_count;
        if (!read_points(r, g, 0)) return 0;
        if (!add_part(g, G_LINE, ring)) { r->error = "out of memory"; return 0; }
        return 1;
    case G_POLYGON:
        return read_polygon_body(r, g);
    case G_MULTIPOINT:
        if (!need_char(r, '(')) return 0;
        do {
            int parenthesized;
            if (take_word(r, "EMPTY")) continue;
            parenthesized = take_char(r, '(');
            ring = g->ring_count;
            if (!read_coord(r, g)) return 0;
            if (parenthesized && !need_char(r, ')')) return 0;
            if (!add_ring(g, g->points - 1) || !add_part(g, G_POINT, ring)) {
                r->error = "out of memory";
                return 0;
            }
        } while (take_char(r, ','));
        return need_char(r, ')');
    case G_MULTILINE:
        if (!need_char(r, '(')) return 0;
        do {
            if (take_word(r, "EMPTY")) continue;
            ring = g->ring_count;
            if (!read_points(r, g, 0)) return 0;
            if (!add_part(g, G_LINE, ring)) { r->error = "out of memory"; return 0; }
        } while (take_char(r, ','));
        return need_char(r, ')');
    case G_MULTIPOLYGON:
        if (!need_char(r, '(')) return 0;
        do {
            if (take_word(r, "EMPTY")) continue;
            if (!read_polygon_body(r, g)) return 0;
        } while (take_char(r, ','));
        return need_char(r, ')');
    default:
        if (nested) { r->error = "a GEOMETRYCOLLECTION inside another is not supported"; return 0; }
        if (!need_char(r, '(')) return 0;
        do {
            if (!read_tagged(r, g, 1)) return 0;
        } while (take_char(r, ','));
        return need_char(r, ')');
    }
}

static int read_tagged(reader_t *r, geom_t *g, int nested)
{
    int type;
    for (type = G_COLLECTION; type >= G_POINT; type--) if (take_word(r, type_names[type])) break;
    if (type < G_POINT) {
        if (!r->error) r->error = "invalid well-known text";
        return 0;
    }
    if (nested) {
        if (!add_member(g, type)) { r->error = "out of memory"; return 0; }
    } else g->type = type;
    return read_body(r, g, type, nested);
}

/* A geometry's text, with or without PostGIS's SRID=n; in front. */
static db_status_t parse(db_t *db, const db_text_t *text, geom_t *g)
{
    reader_t r;
    char message[160];
    geom_init(db, g);
    memset(&r, 0, sizeof(r));
    r.text = text->data;
    r.size = text->size;
    if (take_word(&r, "SRID")) {
        double srid;
        if (!take_char(&r, '=') || !read_number(&r, &srid) || !take_char(&r, ';') || srid != floor(srid) ||
            srid < 0 || srid > 999999999) {
            if (!r.error) r.error = "invalid SRID in extended well-known text";
        } else g->srid = (long)srid;
    }
    if (!r.error) read_tagged(&r, g, 0);
    skip_space(&r);
    if (!r.error && r.at != r.size) r.error = "unexpected text after the geometry";
    if (g->failed) {
        geom_free(g);
        return db_alloc_error(db);
    }
    if (r.error) {
        geom_free(g);
        sprintf(message, "%s at character %lu", r.error, (unsigned long)r.at + 1);
        return db_fail_state(db, "22023", DB_TYPE, 0, message);
    }
    return DB_OK;
}

typedef struct writer {
    db_t *db;
    char *data;
    size_t size, capacity;
    int failed;
} writer_t;

static void put(writer_t *w, const char *text, size_t n)
{
    if (w->failed) return;
    if (w->size + n + 1 > w->capacity) {
        size_t capacity;
        char *grown;
        capacity = w->capacity ? 2 * w->capacity : 64;
        while (capacity < w->size + n + 1) capacity *= 2;
        grown = (char *)db_alloc(w->db, capacity);
        if (!grown) { w->failed = 1; return; }
        if (w->size) memcpy(grown, w->data, w->size);
        db_free(w->db, w->data);
        w->data = grown;
        w->capacity = capacity;
    }
    memcpy(w->data + w->size, text, n);
    w->size += n;
    w->data[w->size] = '\0';
}

static void puts_(writer_t *w, const char *text)
{
    put(w, text, strlen(text));
}

static void put_number(writer_t *w, double v)
{
    char buffer[40];
    if (v == 0.0) v = 0.0;           /* No "-0". */
    put(w, buffer, db_format_double(v, buffer));
}

static void put_coords(writer_t *w, const geom_t *g, const ring_t *r)
{
    size_t i;
    puts_(w, "(");
    for (i = 0; i < r->count; i++) {
        if (i) puts_(w, ",");
        put_number(w, X(g, r->first + i));
        puts_(w, " ");
        put_number(w, Y(g, r->first + i));
    }
    puts_(w, ")");
}

static void put_part(writer_t *w, const geom_t *g, const part_t *p)
{
    size_t k;
    if (p->kind != G_POLYGON) {
        put_coords(w, g, &g->rings[p->ring]);
        return;
    }
    puts_(w, "(");
    for (k = 0; k < p->rings; k++) {
        if (k) puts_(w, ",");
        put_coords(w, g, &g->rings[p->ring + k]);
    }
    puts_(w, ")");
}

/* The parts first .. last - 1 as a geometry of type. */
static void put_typed(writer_t *w, const geom_t *g, int type, size_t first, size_t last)
{
    size_t i;
    puts_(w, type_names[type]);
    if (first == last) {
        puts_(w, " EMPTY");
        return;
    }
    if (type == G_POINT || type == G_LINE || type == G_POLYGON) {
        put_part(w, g, &g->parts[first]);
        return;
    }
    puts_(w, "(");
    for (i = first; i < last; i++) {
        if (i > first) puts_(w, ",");
        put_part(w, g, &g->parts[i]);
    }
    puts_(w, ")");
}

static void put_geometry(writer_t *w, const geom_t *g, int srid)
{
    size_t m, first, last;
    if (srid && g->srid) {
        char prefix[32];
        sprintf(prefix, "SRID=%ld;", g->srid);
        puts_(w, prefix);
    }
    if (g->type != G_COLLECTION) {
        put_typed(w, g, g->type, 0, g->part_count);
        return;
    }
    puts_(w, "GEOMETRYCOLLECTION");
    if (!g->member_count) {
        puts_(w, " EMPTY");
        return;
    }
    puts_(w, "(");
    first = 0;
    for (m = 0; m < g->member_count; m++) {
        for (last = first; last < g->part_count && g->parts[last].member == m; last++) {}
        if (m) puts_(w, ",");
        put_typed(w, g, g->members[m], first, last);
        first = last;
    }
    puts_(w, ")");
}

static db_status_t text_result(db_stmt_t *s, writer_t *w, db_value_t *out)
{
    char *text;
    if (w->failed) {
        db_free(w->db, w->data);
        return db_alloc_error(s->db);
    }
    text = (char *)db_text_alloc(s, w->size + 1);
    if (!text) {
        db_free(w->db, w->data);
        return db_alloc_error(s->db);
    }
    if (w->size) memcpy(text, w->data, w->size);
    text[w->size] = '\0';
    db_free(w->db, w->data);
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = text;
    out->u.basic.text.size = w->size;
    return DB_OK;
}

static db_status_t geometry_result(db_stmt_t *s, const geom_t *g, db_value_t *out)
{
    writer_t w;
    memset(&w, 0, sizeof(w));
    w.db = s->db;
    put_geometry(&w, g, 1);
    return text_result(s, &w, out);
}

/* ---- planar primitives -------------------------------------------------- */

/* The sign of the turn a, b, c: exact (DSA's robust orientation). */
static int orient(double ax, double ay, double bx, double by, double cx, double cy)
{
    ds_point2_t a, b, c;
    double o;
    a.x = ax; a.y = ay; b.x = bx; b.y = by; c.x = cx; c.y = cy;
    o = ds_geo_orient(a, b, c);
    return o > 0 ? 1 : o < 0 ? -1 : 0;
}

/* c on the closed segment a b. */
static int on_segment(double ax, double ay, double bx, double by, double cx, double cy)
{
    if (orient(ax, ay, bx, by, cx, cy)) return 0;
    return cx >= (ax < bx ? ax : bx) && cx <= (ax < bx ? bx : ax) && cy >= (ay < by ? ay : by) &&
           cy <= (ay < by ? by : ay);
}

/* The closed segments a b and c d meet. */
static int segments_meet(double ax, double ay, double bx, double by, double cx, double cy, double dx, double dy)
{
    int o1, o2, o3, o4;
    o1 = orient(ax, ay, bx, by, cx, cy);
    o2 = orient(ax, ay, bx, by, dx, dy);
    o3 = orient(cx, cy, dx, dy, ax, ay);
    o4 = orient(cx, cy, dx, dy, bx, by);
    if (o1 * o2 < 0 && o3 * o4 < 0) return 1;
    return on_segment(ax, ay, bx, by, cx, cy) || on_segment(ax, ay, bx, by, dx, dy) ||
           on_segment(cx, cy, dx, dy, ax, ay) || on_segment(cx, cy, dx, dy, bx, by);
}

static double point_segment_distance(double px, double py, double ax, double ay, double bx, double by)
{
    double dx, dy, t, len;
    dx = bx - ax;
    dy = by - ay;
    len = dx * dx + dy * dy;
    if (len == 0.0) return hypot(px - ax, py - ay);
    t = ((px - ax) * dx + (py - ay) * dy) / len;
    if (t < 0) t = 0;
    else if (t > 1) t = 1;
    return hypot(px - (ax + t * dx), py - (ay + t * dy));
}

static double segment_distance(double ax, double ay, double bx, double by, double cx, double cy, double dx, double dy)
{
    double best, d;
    if (segments_meet(ax, ay, bx, by, cx, cy, dx, dy)) return 0.0;
    best = point_segment_distance(ax, ay, cx, cy, dx, dy);
    d = point_segment_distance(bx, by, cx, cy, dx, dy);
    if (d < best) best = d;
    d = point_segment_distance(cx, cy, ax, ay, bx, by);
    if (d < best) best = d;
    d = point_segment_distance(dx, dy, ax, ay, bx, by);
    if (d < best) best = d;
    return best;
}

/* Where a point lies in a ring: 1 inside, 0 on it, -1 outside (even-odd
 * crossings, exact for points on the ring). */
static int ring_locate(const geom_t *g, const ring_t *r, double px, double py)
{
    size_t i;
    int inside;
    double ax, ay, bx, by;
    inside = 0;
    for (i = 0; i + 1 < r->count; i++) {
        ax = X(g, r->first + i);
        ay = Y(g, r->first + i);
        bx = X(g, r->first + i + 1);
        by = Y(g, r->first + i + 1);
        if (on_segment(ax, ay, bx, by, px, py)) return 0;
        if ((ay > py) != (by > py)) {
            int o;
            o = orient(ax, ay, bx, by, px, py);
            if (by > ay ? o > 0 : o < 0) inside = !inside;
        }
    }
    return inside ? 1 : -1;
}

/* A point in a polygon part: 1 interior, 0 boundary, -1 exterior. */
static int polygon_locate(const geom_t *g, const part_t *p, double px, double py)
{
    size_t k;
    int where;
    where = ring_locate(g, &g->rings[p->ring], px, py);
    if (where <= 0) return where;
    for (k = 1; k < p->rings; k++) {
        where = ring_locate(g, &g->rings[p->ring + k], px, py);
        if (where == 0) return 0;
        if (where > 0) return -1;
    }
    return 1;
}

/* A point and a line part: 1 interior, 0 boundary (an end of an open
 * line), -1 off it. */
static int line_locate(const geom_t *g, const part_t *p, double px, double py)
{
    const ring_t *r;
    size_t i;
    int closed;
    r = &g->rings[p->ring];
    closed = X(g, r->first) == X(g, r->first + r->count - 1) && Y(g, r->first) == Y(g, r->first + r->count - 1);
    if (!closed && ((px == X(g, r->first) && py == Y(g, r->first)) ||
                    (px == X(g, r->first + r->count - 1) && py == Y(g, r->first + r->count - 1))))
        return 0;
    for (i = 0; i + 1 < r->count; i++)
        if (on_segment(X(g, r->first + i), Y(g, r->first + i), X(g, r->first + i + 1), Y(g, r->first + i + 1),
                       px, py))
            return 1;
    return -1;
}

/* Where a point lies in a geometry: 1 interior, 0 boundary, -1 exterior.
 * Several parts: interior of any, else boundary of any (a line's ends
 * count once each: an end two lines share is interior, mod-2 rule). */
static int locate(const geom_t *g, double px, double py)
{
    size_t i;
    int boundary, ends;
    boundary = ends = 0;
    for (i = 0; i < g->part_count; i++) {
        const part_t *p;
        int where;
        p = &g->parts[i];
        if (p->kind == G_POINT) where = X(g, g->rings[p->ring].first) == px && Y(g, g->rings[p->ring].first) == py ?
                                        1 : -1;
        else if (p->kind == G_LINE) where = line_locate(g, p, px, py);
        else where = polygon_locate(g, p, px, py);
        if (where > 0) return 1;
        if (where == 0) {
            if (p->kind == G_LINE) ends++;
            else boundary = 1;
        }
    }
    if (boundary) return 0;
    if (ends) return ends % 2 ? 0 : 1;
    return -1;
}

static int dimension(const geom_t *g)
{
    size_t i;
    int d;
    d = -1;
    for (i = 0; i < g->part_count; i++) {
        int k;
        k = g->parts[i].kind == G_POINT ? 0 : g->parts[i].kind == G_LINE ? 1 : 2;
        if (k > d) d = k;
    }
    return d;
}

/* ---- relations -------------------------------------------------------- */

/* How b's points lie in a. Each segment of b is cut where it meets a's
 * edges; b's vertices, the cut points and a point inside each piece are
 * placed in a's interior, boundary or exterior, and each is itself in
 * b's interior (a point; a line's inner vertices and the inside of its
 * segments) or b's boundary (an open line's two ends; a polygon's rings). */
enum { IN_INTERIOR, IN_BOUNDARY };
enum { AT_INTERIOR, AT_BOUNDARY, AT_EXTERIOR };

typedef struct sample {
    int m[2][3];                   /* m[where in b][where in a]: some point of b is there. */
} sample_t;

static void note(sample_t *s, int in_b, int where)
{
    s->m[in_b][where > 0 ? AT_INTERIOR : where == 0 ? AT_BOUNDARY : AT_EXTERIOR] = 1;
}

static int compare_doubles(const void *a, const void *b)
{
    double x, y;
    x = *(const double *)a;
    y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Where b's segment a b meets a's edges: the meeting points placed (a
 * proper crossing of a line of a is in a's interior, of a polygon's ring
 * on its boundary; a vertex of a on the segment is where a puts it), as
 * in_b says such points are in b, and the parameters along a b that cut
 * the segment there. */
static size_t cut_points(const geom_t *a, double ax, double ay, double bx, double by, double *t, size_t cap,
                         sample_t *s, int in_b)
{
    size_t i, k, n;
    n = 0;
    for (i = 0; i < a->part_count; i++) {
        const part_t *p;
        p = &a->parts[i];
        if (p->kind == G_POINT) continue;
        for (k = 0; k < p->rings; k++) {
            const ring_t *r;
            size_t j;
            r = &a->rings[p->ring + k];
            for (j = 0; j + 1 < r->count; j++) {
                double cx, cy, dx, dy, denominator, u;
                int o1, o2, o3, o4;
                cx = X(a, r->first + j);
                cy = Y(a, r->first + j);
                dx = X(a, r->first + j + 1);
                dy = Y(a, r->first + j + 1);
                if (!segments_meet(ax, ay, bx, by, cx, cy, dx, dy)) continue;
                o1 = orient(ax, ay, bx, by, cx, cy);
                o2 = orient(ax, ay, bx, by, dx, dy);
                o3 = orient(cx, cy, dx, dy, ax, ay);
                o4 = orient(cx, cy, dx, dy, bx, by);
                if (o1 * o2 < 0 && o3 * o4 < 0) note(s, in_b, p->kind == G_LINE ? 1 : 0);
                else {
                    /* a's vertices on the segment, at its ends or inside it. */
                    if (on_segment(ax, ay, bx, by, cx, cy) && !(cx == ax && cy == ay) && !(cx == bx && cy == by))
                        note(s, in_b, locate(a, cx, cy));
                    if (on_segment(ax, ay, bx, by, dx, dy) && !(dx == ax && dy == ay) && !(dx == bx && dy == by))
                        note(s, in_b, locate(a, dx, dy));
                }
                denominator = (bx - ax) * (dy - cy) - (by - ay) * (dx - cx);
                if (n + 2 > cap) continue;
                if (denominator != 0.0) {
                    u = ((cx - ax) * (dy - cy) - (cy - ay) * (dx - cx)) / denominator;
                    if (u > 0 && u < 1) t[n++] = u;
                } else {
                    /* Collinear: the overlap's ends. */
                    double len;
                    len = (bx - ax) * (bx - ax) + (by - ay) * (by - ay);
                    if (len > 0) {
                        u = ((cx - ax) * (bx - ax) + (cy - ay) * (by - ay)) / len;
                        if (u > 0 && u < 1) t[n++] = u;
                        u = ((dx - ax) * (bx - ax) + (dy - ay) * (by - ay)) / len;
                        if (u > 0 && u < 1) t[n++] = u;
                    }
                }
            }
        }
    }
    return n;
}

#define CUTS 256

/* A piece t0 .. t1 of b's segment a b that lies along an edge of a: 1
 * for a line's (a's interior), 0 for a ring's (a's boundary), -2 for
 * none. Decided exactly: the edges are collinear and a's edge spans the
 * piece, where a midpoint computed in floating point could miss it. */
static int along_edge(const geom_t *a, double ax, double ay, double bx, double by, double t0, double t1)
{
    size_t i, k, j;
    double len;
    len = (bx - ax) * (bx - ax) + (by - ay) * (by - ay);
    if (len == 0) return -2;
    for (i = 0; i < a->part_count; i++) {
        const part_t *p;
        p = &a->parts[i];
        if (p->kind == G_POINT) continue;
        for (k = 0; k < p->rings; k++) {
            const ring_t *r;
            r = &a->rings[p->ring + k];
            for (j = 0; j + 1 < r->count; j++) {
                double cx, cy, dx, dy, uc, ud;
                cx = X(a, r->first + j);
                cy = Y(a, r->first + j);
                dx = X(a, r->first + j + 1);
                dy = Y(a, r->first + j + 1);
                if (orient(ax, ay, bx, by, cx, cy) || orient(ax, ay, bx, by, dx, dy)) continue;
                uc = ((cx - ax) * (bx - ax) + (cy - ay) * (by - ay)) / len;
                ud = ((dx - ax) * (bx - ax) + (dy - ay) * (by - ay)) / len;
                if ((uc < ud ? uc : ud) <= t0 && t1 <= (uc < ud ? ud : uc)) return p->kind == G_LINE ? 1 : 0;
            }
        }
    }
    return -2;
}

static void sample_in(const geom_t *a, const geom_t *b, sample_t *s)
{
    size_t i, k, j, n, c;
    double t[CUTS + 2];
    memset(s, 0, sizeof(*s));
    for (i = 0; i < b->part_count; i++) {
        const part_t *p;
        int edge_in_b;
        p = &b->parts[i];
        if (p->kind == G_POINT) {
            note(s, IN_INTERIOR, locate(a, X(b, b->rings[p->ring].first), Y(b, b->rings[p->ring].first)));
            continue;
        }
        edge_in_b = p->kind == G_LINE ? IN_INTERIOR : IN_BOUNDARY;
        for (k = 0; k < p->rings; k++) {
            const ring_t *r;
            int closed;
            r = &b->rings[p->ring + k];
            closed = X(b, r->first) == X(b, r->first + r->count - 1) && Y(b, r->first) == Y(b, r->first + r->count - 1);
            for (j = 0; j < r->count; j++) {
                int in_b;
                in_b = p->kind == G_POLYGON || (!closed && (j == 0 || j + 1 == r->count)) ? IN_BOUNDARY : IN_INTERIOR;
                note(s, in_b, locate(a, X(b, r->first + j), Y(b, r->first + j)));
            }
            for (j = 0; j + 1 < r->count; j++) {
                double ax, ay, bx, by;
                ax = X(b, r->first + j);
                ay = Y(b, r->first + j);
                bx = X(b, r->first + j + 1);
                by = Y(b, r->first + j + 1);
                n = cut_points(a, ax, ay, bx, by, t + 1, CUTS, s, edge_in_b);
                t[0] = 0;
                t[n + 1] = 1;
                if (n > 1) qsort(t + 1, n, sizeof(double), compare_doubles);
                for (c = 0; c <= n; c++) {
                    double u;
                    int along;
                    if (t[c + 1] <= t[c]) continue;
                    along = along_edge(a, ax, ay, bx, by, t[c], t[c + 1]);
                    if (along != -2) {
                        note(s, edge_in_b, along);
                        continue;
                    }
                    u = (t[c] + t[c + 1]) / 2;
                    note(s, edge_in_b, locate(a, ax + u * (bx - ax), ay + u * (by - ay)));
                }
            }
        }
    }
}

/* Equal polygons have no point of either strictly inside the other: a
 * point just inside one of b's edges decides. */
static int areas_overlap_at_edges(const geom_t *a, const geom_t *b)
{
    size_t i;
    for (i = 0; i < b->part_count; i++) {
        const ring_t *r;
        double mx, my, nx, ny, len, step;
        if (b->parts[i].kind != G_POLYGON) continue;
        r = &b->rings[b->parts[i].ring];
        mx = (X(b, r->first) + X(b, r->first + 1)) / 2;
        my = (Y(b, r->first) + Y(b, r->first + 1)) / 2;
        nx = -(Y(b, r->first + 1) - Y(b, r->first));
        ny = X(b, r->first + 1) - X(b, r->first);
        len = hypot(nx, ny);
        if (len == 0) continue;
        step = 1e-9 * (1 + fabs(mx) + fabs(my));
        nx = nx / len * step;
        ny = ny / len * step;
        if (polygon_locate(b, &b->parts[i], mx + nx, my + ny) > 0 && locate(a, mx + nx, my + ny) > 0) return 1;
        if (polygon_locate(b, &b->parts[i], mx - nx, my - ny) > 0 && locate(a, mx - nx, my - ny) > 0) return 1;
    }
    return 0;
}

/* The two interiors meet: an interior point of either in the other's
 * interior; or a boundary point of either in a polygon's interior (an
 * open area round it holds the other's interior points beside its
 * boundary); or equal polygons. */
static int interiors_meet(const geom_t *a, const geom_t *b, const sample_t *ab, const sample_t *ba)
{
    if (ab->m[IN_INTERIOR][AT_INTERIOR] || ba->m[IN_INTERIOR][AT_INTERIOR]) return 1;
    if (dimension(a) == 2 && ab->m[IN_BOUNDARY][AT_INTERIOR]) return 1;
    if (dimension(b) == 2 && ba->m[IN_BOUNDARY][AT_INTERIOR]) return 1;
    return dimension(a) == 2 && dimension(b) == 2 && areas_overlap_at_edges(a, b);
}

typedef struct relation {
    sample_t ab, ba;               /* b's points in a, a's points in b. */
} relation_t;

static void relate(const geom_t *a, const geom_t *b, relation_t *r)
{
    sample_in(a, b, &r->ab);
    sample_in(b, a, &r->ba);
}

static int met(const sample_t *s)
{
    return s->m[0][AT_INTERIOR] || s->m[0][AT_BOUNDARY] || s->m[1][AT_INTERIOR] || s->m[1][AT_BOUNDARY];
}

static int intersects(const geom_t *a, const geom_t *b)
{
    relation_t r;
    if (!a->part_count || !b->part_count) return 0;
    relate(a, b, &r);
    return met(&r.ab) || met(&r.ba);
}

/* b lies in a (a covers b). */
static int covers(const geom_t *a, const geom_t *b)
{
    sample_t s;
    if (!a->part_count || !b->part_count) return 0;
    sample_in(a, b, &s);
    return !s.m[IN_INTERIOR][AT_EXTERIOR] && !s.m[IN_BOUNDARY][AT_EXTERIOR];
}

static int contains(const geom_t *a, const geom_t *b)
{
    relation_t r;
    if (!a->part_count || !b->part_count) return 0;
    relate(a, b, &r);
    if (r.ab.m[IN_INTERIOR][AT_EXTERIOR] || r.ab.m[IN_BOUNDARY][AT_EXTERIOR]) return 0;
    return interiors_meet(a, b, &r.ab, &r.ba);
}

static int touches(const geom_t *a, const geom_t *b)
{
    relation_t r;
    if (!a->part_count || !b->part_count) return 0;
    relate(a, b, &r);
    return (met(&r.ab) || met(&r.ba)) && !interiors_meet(a, b, &r.ab, &r.ba);
}

static double distance(const geom_t *a, const geom_t *b)
{
    size_t i, j, k, l, m, n;
    double best, d;
    if (intersects(a, b)) return 0.0;
    best = HUGE_VAL;
    for (i = 0; i < a->part_count; i++)
        for (k = 0; k < a->parts[i].rings; k++) {
            const ring_t *r;
            r = &a->rings[a->parts[i].ring + k];
            for (j = 0; j < b->part_count; j++)
                for (l = 0; l < b->parts[j].rings; l++) {
                    const ring_t *q;
                    q = &b->rings[b->parts[j].ring + l];
                    for (m = 0; m < (r->count > 1 ? r->count - 1 : 1); m++)
                        for (n = 0; n < (q->count > 1 ? q->count - 1 : 1); n++) {
                            size_t m2, n2;
                            m2 = r->count > 1 ? m + 1 : m;
                            n2 = q->count > 1 ? n + 1 : n;
                            d = segment_distance(X(a, r->first + m), Y(a, r->first + m), X(a, r->first + m2),
                                                 Y(a, r->first + m2), X(b, q->first + n), Y(b, q->first + n),
                                                 X(b, q->first + n2), Y(b, q->first + n2));
                            if (d < best) best = d;
                        }
                }
        }
    return best;
}

/* ---- measures ----------------------------------------------------------- */

static double ring_area(const geom_t *g, const ring_t *r)
{
    size_t i;
    double sum, x0, y0;
    sum = 0;
    if (r->count < 3) return 0;
    x0 = X(g, r->first);
    y0 = Y(g, r->first);
    for (i = 1; i + 1 < r->count; i++)
        sum += (X(g, r->first + i) - x0) * (Y(g, r->first + i + 1) - y0) -
               (X(g, r->first + i + 1) - x0) * (Y(g, r->first + i) - y0);
    return sum / 2;
}

static double area(const geom_t *g)
{
    size_t i, k;
    double sum;
    sum = 0;
    for (i = 0; i < g->part_count; i++) {
        if (g->parts[i].kind != G_POLYGON) continue;
        sum += fabs(ring_area(g, &g->rings[g->parts[i].ring]));
        for (k = 1; k < g->parts[i].rings; k++) sum -= fabs(ring_area(g, &g->rings[g->parts[i].ring + k]));
    }
    return sum;
}

static double ring_length(const geom_t *g, const ring_t *r)
{
    size_t i;
    double sum;
    sum = 0;
    for (i = 0; i + 1 < r->count; i++)
        sum += hypot(X(g, r->first + i + 1) - X(g, r->first + i), Y(g, r->first + i + 1) - Y(g, r->first + i));
    return sum;
}

/* kind's parts: G_LINE for ST_Length, G_POLYGON for ST_Perimeter. */
static double length_of(const geom_t *g, int kind)
{
    size_t i, k;
    double sum;
    sum = 0;
    for (i = 0; i < g->part_count; i++) {
        if (g->parts[i].kind != kind) continue;
        for (k = 0; k < g->parts[i].rings; k++) sum += ring_length(g, &g->rings[g->parts[i].ring + k]);
    }
    return sum;
}

/* The centroid of the highest-dimension parts: area-, length- or
 * count-weighted. 0 for an empty geometry. */
static int centroid(const geom_t *g, double *cx, double *cy)
{
    size_t i, k, j;
    int d;
    double wx, wy, w;
    d = dimension(g);
    if (d < 0) return 0;
    wx = wy = w = 0;
    for (i = 0; i < g->part_count; i++) {
        const part_t *p;
        p = &g->parts[i];
        if ((p->kind == G_POINT ? 0 : p->kind == G_LINE ? 1 : 2) != d) continue;
        for (k = 0; k < p->rings; k++) {
            const ring_t *r;
            r = &g->rings[p->ring + k];
            if (d == 0) {
                wx += X(g, r->first);
                wy += Y(g, r->first);
                w += 1;
            } else if (d == 1) {
                for (j = 0; j + 1 < r->count; j++) {
                    double len;
                    len = hypot(X(g, r->first + j + 1) - X(g, r->first + j), Y(g, r->first + j + 1) - Y(g, r->first + j));
                    wx += len * (X(g, r->first + j) + X(g, r->first + j + 1)) / 2;
                    wy += len * (Y(g, r->first + j) + Y(g, r->first + j + 1)) / 2;
                    w += len;
                }
            } else {
                /* Triangles from the ring's first point, weighted by their
                 * signed areas: the outer ring's area counts, a hole's is
                 * taken away, whichever way the rings turn. */
                double sign, x0, y0;
                sign = ring_area(g, r) >= 0 ? 1 : -1;
                if (k > 0) sign = -sign;
                x0 = X(g, r->first);
                y0 = Y(g, r->first);
                for (j = 1; j + 1 < r->count; j++) {
                    double a2, x1, y1, x2, y2;
                    x1 = X(g, r->first + j);
                    y1 = Y(g, r->first + j);
                    x2 = X(g, r->first + j + 1);
                    y2 = Y(g, r->first + j + 1);
                    a2 = sign * ((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0));
                    wx += a2 * (x0 + x1 + x2) / 3;
                    wy += a2 * (y0 + y1 + y2) / 3;
                    w += a2;
                }
            }
        }
    }
    if (w == 0) {
        /* Degenerate: the points' mean. */
        size_t count;
        count = 0;
        wx = wy = 0;
        for (i = 0; i < g->points; i++) {
            wx += X(g, i);
            wy += Y(g, i);
            count++;
        }
        if (!count) return 0;
        *cx = wx / (double)count;
        *cy = wy / (double)count;
        return 1;
    }
    *cx = wx / w;
    *cy = wy / w;
    return 1;
}

static int bounds(const geom_t *g, double *box)
{
    size_t i;
    if (!g->points) return 0;
    box[0] = box[2] = X(g, 0);
    box[1] = box[3] = Y(g, 0);
    for (i = 1; i < g->points; i++) {
        if (X(g, i) < box[0]) box[0] = X(g, i);
        if (X(g, i) > box[2]) box[2] = X(g, i);
        if (Y(g, i) < box[1]) box[1] = Y(g, i);
        if (Y(g, i) > box[3]) box[3] = Y(g, i);
    }
    return 1;
}

/* An optional, rebuildable point index. The engine's own parser sees
 * both the stored values and the actual window produced by the VM. The
 * R-tree uses closed boxes, so even boundary points reach the SQL test.
 * Evicted rows use a transient holder. Only complete generations qualify. */

typedef struct changed_point {
    size_t pos;
    double x, y;
    int present, dirty;
} changed_point_t;

struct db_index_space {
    db_t *db;
    ds_rtree_t tree;
    double extent[4];
    unsigned long serial;
    long srid;
    size_t count, capacity;
    int pending;
    changed_point_t *changed;
};

void db_spatial_drop(db_index_t *ix)
{
    struct db_index_space *x;
    x = ix->space;
    if (!x) return;
    ix->space = NULL;
    if (ds_rtree_size(&x->tree) && x->extent[0] <= x->extent[2] && x->extent[1] <= x->extent[3]) {
        memcpy(ix->space_extent, x->extent, sizeof(ix->space_extent));
        ix->space_srid = x->srid;
        ix->space_known = 1;
    }
    ds_rtree_destroy(&x->tree);
    db_free(x->db, x->changed);
    db_free(x->db, x);
}

int db_spatial_valid(const db_index_t *ix)
{
    const struct db_index_space *x;
    size_t i;
    x = ix->space;
    if (!x) return 1;
    if (x->count > x->capacity || (x->capacity && !x->changed)) return 0;
    for (i = 1; i < x->count; ++i)
        if (x->changed[i-1].pos >= x->changed[i].pos) return 0;
    return ds_rtree_valid(&x->tree);
}

/* Avoid overflow in area and enlargement inside the tree. Wider
 * coordinate domains remain available to the scalar implementation. */
static int bounded_box(const double *box)
{
    size_t i;
    for (i = 0; i < 4; i++) if (!(fabs(box[i]) <= 1e100)) return 0;
    return 1;
}

static size_t change_position(const struct db_index_space *x, size_t pos)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = x->count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (x->changed[mid].pos < pos) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Index maintenance cannot fail, including during undo and switching
 * snapshots. Record affected slots without allocating or parsing. After
 * many distinct changes rebuild lazily on the next eligible read. */
void db_spatial_note(db_index_t *ix, size_t pos)
{
    struct db_index_space *x;
    size_t i;
    x = ix->space;
    if (!x) return;
    i = change_position(x, pos);
    if (i == x->count || x->changed[i].pos != pos) {
        if (x->count == x->capacity) {
            db_spatial_drop(ix);
            return;
        }
        if (i < x->count)
            memmove(x->changed + i + 1, x->changed + i, (x->count - i) * sizeof(*x->changed));
        x->changed[i].pos = pos;
        x->count++;
    }
    x->changed[i].dirty = x->pending = 1;
}

/* Absent slots and NULL points have no entry. Reject the entire probe
 * if even one stored value cannot be safely indexed. */
static int point_box(db_stmt_t *s, struct db_index_space *x, size_t pos, double *box, int *present)
{
    const db_value_t *cell;
    geom_t g;
    db_row_holder_t held;
    int ok;
    *present = 0;
    if (DB_INTERRUPTED(s->db)) return 0;
    if (pos >= ds_vec_size(&s->table->rows)) return 1;
    memset(&held, 0, sizeof(held));
    cell = db_row_peek(s->db, s->table, db_slot(s->table, pos), &held);
    if (!cell) return 1;
    cell += s->spatial_index->columns[0];
    if (cell->type == DB_NULL || s->db->row_fault != DB_OK) {
        db_row_holder_release(s->db, &held);
        return s->db->row_fault == DB_OK;
    }
    ok = cell->type == DB_TEXT && parse(s->db, &cell->u.basic.text, &g) == DB_OK;
    db_row_holder_release(s->db, &held);
    if (!ok) return 0;
    if (x->srid < 0) x->srid = g.srid;
    *present = g.type == G_POINT && g.srid == x->srid && bounds(&g, box) && bounded_box(box);
    geom_free(&g);
    return *present;
}

/* Reserve on a read, never in the write or undo hooks. Sessions can
 * choose different limits. A resize preserves pending replacements or
 * leaves the whole old view intact if the reservation fails. */
static int reserve_changes(struct db_index_space *x, size_t limit)
{
    changed_point_t *changed;
    if (limit == x->capacity) return 1;
    if (limit < x->count) return 0;
    changed = NULL;
    if (limit) {
        changed = (changed_point_t *)db_calloc(x->db, limit, sizeof(*changed));
        if (!changed) return 0;
        if (x->count) memcpy(changed, x->changed, x->count * sizeof(*changed));
    }
    db_free(x->db, x->changed);
    x->changed = changed;
    x->capacity = limit;
    return 1;
}

static int build_points(db_stmt_t *s, size_t limit)
{
    struct db_index_space *x;
    db_index_t *ix;
    db_table_t *t;
    size_t pos;
    ix = s->spatial_index;
    t = s->table;
    x = (struct db_index_space *)db_calloc(s->db, 1, sizeof(*x));
    if (!x) return 0;
    x->db = s->db;
    x->serial = t->write_serial;
    x->srid = -1;
    if (ds_rtree_init(&x->tree, 2, 16, DS_RTREE_GUTTMAN, &s->db->context) != DS_OK) {
        db_free(s->db, x);
        return 0;
    }
    if (!reserve_changes(x, limit)) goto fallback;
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        double box[4];
        int present;
        if (!point_box(s, x, pos, box, &present)) goto fallback;
        if (!present) continue;
        if (ds_rtree_insert(&x->tree, box, pos) != DS_OK) goto fallback;
        if (ds_rtree_size(&x->tree) == 1) memcpy(x->extent, box, sizeof(box));
        else {
            if (box[0] < x->extent[0]) x->extent[0] = box[0];
            if (box[1] < x->extent[1]) x->extent[1] = box[1];
            if (box[2] > x->extent[2]) x->extent[2] = box[2];
            if (box[3] > x->extent[3]) x->extent[3] = box[3];
        }
    }
    s->search_stats.spatial_builds++;
    ix->space = x;
    return 1;
fallback:
    ds_rtree_destroy(&x->tree);
    db_free(s->db, x->changed);
    db_free(s->db, x);
    return 0;
}

typedef struct spatial_hits {
    struct db_index_space *space;
    db_t *db;
    db_spatial_result_t *result;
} spatial_hits_t;

static int spatial_record(db_spatial_result_t *result, size_t pos)
{
    if (result->bounded) {
        /* Seeing one more hit rejects the entire bounded probe. */
        if (result->count == result->limit) return 0;
        result->bounded[result->count++] = pos;
        return 1;
    }
    ++result->count;
    if (!result->mask) return ds_vec_push(&result->slots, &pos) == DS_OK;
    if (pos >= result->base && pos - result->base < result->mask->num_bits)
        ds_bitset_set(result->mask, pos - result->base);
    return 1;
}

static bool spatial_hit(const double *box, size_t pos, void *user)
{
    spatial_hits_t *hits;
    size_t i;
    (void)box;
    hits = (spatial_hits_t *)user;
    if (DB_INTERRUPTED(hits->db)) return false;
    if (hits->space->count) {
        i = change_position(hits->space, pos);
        if (i < hits->space->count && hits->space->changed[i].pos == pos) return true;
    }
    return spatial_record(hits->result, pos);
}

/* Trying the point index first must not build, resize or refresh it.
 * Bound the cost of checking changes before walking the base tree. */
int db_spatial_warm(const db_stmt_t *s)
{
    const struct db_index_space *x;
    x = s->spatial_index->space;
    return x && !x->pending && x->serial == s->table->write_serial && x->count <= 64 &&
           x->capacity == (size_t)s->db->settings[DB_SETTING_SPATIAL_DELTA_LIMIT];
}

/* db_spatial_candidates' test for a tree it keeps. */
int db_spatial_built(const db_stmt_t *s)
{
    const struct db_index_space *x;
    x = s->spatial_index->space;
    return x && x->count <= (size_t)s->db->settings[DB_SETTING_SPATIAL_DELTA_LIMIT] &&
           (x->pending || x->serial == s->table->write_serial);
}

/* Called only on a warm view. A single NULL or replacement invalidates
 * the proof. Coverage of the closed box never decides the SQL predicate. */
int db_spatial_covers_all(const db_stmt_t *s, const db_spatial_window_t *window)
{
    const struct db_index_space *x;
    const double *box;
    x = s->spatial_index->space;
    box = window->box;
    return !x->count && x->srid == window->srid &&
           ds_rtree_size(&x->tree) == ds_vec_size(&s->table->rows) - s->table->holes &&
           box[0] <= x->extent[0] && box[1] <= x->extent[1] &&
           box[2] >= x->extent[2] && box[3] >= x->extent[3];
}

double db_spatial_share(const db_stmt_t *s, const db_spatial_window_t *window)
{
    const struct db_index_space *x;
    const db_index_t *ix;
    const double *box, *extent;
    double width, height, w, h;
    long srid;
    ix = s->spatial_index;
    x = ix->space;
    box = window->box;
    if (x && ds_rtree_size(&x->tree)) {
        extent = x->extent;
        srid = x->srid;
    } else if (ix->space_known) {
        /* Dropped after many changes: its extent then is a fair guess. */
        extent = ix->space_extent;
        srid = ix->space_srid;
    } else return -1.0;
    if (srid != window->srid) return -1.0;
    width = extent[2] - extent[0];
    height = extent[3] - extent[1];
    if (!(width > 0.0) || !(height > 0.0)) return -1.0;
    w = (box[2] < extent[2] ? box[2] : extent[2]) - (box[0] > extent[0] ? box[0] : extent[0]);
    h = (box[3] < extent[3] ? box[3] : extent[3]) - (box[1] > extent[1] ? box[1] : extent[1]);
    if (!(w > 0.0) || !(h > 0.0)) return 0.0;
    return (w / width) * (h / height);
}

/* Keep at most one small search shape per execution. The VM buffer
 * holding its text can disappear at the next evaluation. No table
 * value, candidate slot or predicate verdict is kept here. */
struct db_spatial_cache {
    geom_t shape;
    size_t size;
    char text[321];
};

void db_spatial_release(db_stmt_t *s)
{
    geom_free(&s->spatial_cache->shape);
    db_free(s->db, s->spatial_cache);
    s->spatial_cache = NULL;
}

int db_spatial_decode(db_stmt_t *s, const db_value_t *window, db_spatial_window_t *out)
{
    geom_t g;
    struct db_spatial_cache *cache;
    db_status_t saved;
    int ok;
    if (window->type != DB_TEXT || parse(s->db, &window->u.basic.text, &g) != DB_OK) return 0;
    ok = bounds(&g, out->box) && bounded_box(out->box);
    out->srid = g.srid;
    if (ok && !s->spatial_cache && window->u.basic.text.size < sizeof(cache->text) &&
        g.points <= 8 && g.part_count == 1 && g.ring_count == 1 && !g.members) {
        saved = s->db->allocation_error;
        cache = (struct db_spatial_cache *)db_alloc(s->db, sizeof(*cache));
        if (cache) {
            cache->size = window->u.basic.text.size;
            memcpy(cache->text, window->u.basic.text.data, cache->size);
            cache->text[cache->size] = 0;
            cache->shape = g;
            s->spatial_cache = cache;
            return 1;
        }
        s->db->allocation_error = saved;
    }
    geom_free(&g);
    return ok;
}

/* Only read-only predicates can borrow the decoded search operand.
 * Compare by value so row-dependent operands and other geometries in
 * the same statement always use their own coordinates. */
static db_status_t search_geometry(db_stmt_t *s, const db_text_t *text, int predicate, geom_t *out)
{
    const struct db_spatial_cache *c;
    c = s->spatial_cache;
    if (c && predicate && c->size == text->size &&
        (text->data == c->text || !memcmp(text->data, c->text, c->size))) {
        *out = c->shape;
        out->borrowed = 1;
        return DB_OK;
    }
    return parse(s->db, text, out);
}

/* Reusing the exact constructor output also avoids formatting a fresh
 * WKT string for each recheck. Both coordinates and SRID must agree. */
static int same_constructor(db_stmt_t *s, db_op_t op, long srid, double x, double y,
                            double x1, double y1, db_value_t *out)
{
    const struct db_spatial_cache *c;
    const geom_t *g;
    c = s->spatial_cache;
    if (!c || s->spatial_window->op != op) return 0;
    g = &c->shape;
    if (g->srid != srid || X(g, 0) != x || Y(g, 0) != y) return 0;
    if (op == OP_ST_MAKEENVELOPE && (g->points != 5 || X(g, 2) != x1 || Y(g, 2) != y1)) return 0;
    out->type = DB_TEXT;
    out->u.basic.text.data = c->text;
    out->u.basic.text.size = c->size;
    return 1;
}

/* The R-tree tests a closed box, even for a strict distance bound.
 * Subtracting a large radius from a nearby coordinate can cancel almost
 * all its digits. Pad relative to both original endpoints and the radius
 * to cover rounding in the scalar subtraction and segment projection.
 * Extra edge hits are harmless because WHERE always checks the distance. */
int db_spatial_expand(db_spatial_window_t *window, const db_value_t *radius)
{
    double r, pad, *box;
    size_t axis;
    if (!db_is_numeric(radius->type)) return 0;
    r = db_to_double(radius);
    if (!(r >= 0.0 && r <= 1e100)) return 0;
    box = window->box;
    for (axis = 0; axis < 2; axis++) {
        pad = (fabs(box[axis]) + fabs(box[axis + 2]) + r) * (32.0 * DBL_EPSILON) + DBL_MIN;
        box[axis] = (box[axis] - r) - pad;
        box[axis + 2] = (box[axis + 2] + r) + pad;
    }
    return bounded_box(box);
}

int db_spatial_candidates(db_stmt_t *s, const db_spatial_window_t *window, db_spatial_result_t *result)
{
    const double *box;
    db_index_t *ix;
    spatial_hits_t hits;
    struct db_index_space *x;
    size_t i, limit;
    ix = s->spatial_index;
    box = window->box;
    limit = (size_t)s->db->settings[DB_SETTING_SPATIAL_DELTA_LIMIT];
    if (ix->space && (ix->space->count > limit ||
        (!ix->space->pending && ix->space->serial != s->table->write_serial)))
        db_spatial_drop(ix);
    if (ix->space) {
        if (!reserve_changes(ix->space, limit)) return 0;
    } else if (!build_points(s, limit)) return 0;
    x = ix->space;
    /* Each changed slot replaces its base entry, even on a deletion or
     * a move out of the window. A partial set is never used. */
    for (i = 0; i < x->count; i++) {
        changed_point_t *p;
        double point[4];
        p = x->changed + i;
        if (!p->dirty && DB_INTERRUPTED(s->db)) return 0;
        if (p->dirty) {
            if (!point_box(s, x, p->pos, point, &p->present)) {
                db_spatial_drop(ix);
                return 0;
            }
            if (p->present) {
                p->x = point[0];
                p->y = point[1];
            }
            p->dirty = 0;
        }
        if (p->present && box[0] <= p->x && p->x <= box[2] && box[1] <= p->y && p->y <= box[3] &&
            !spatial_record(result, p->pos)) return 0;
    }
    x->pending = 0;
    x->serial = s->table->write_serial;
    if (x->srid >= 0 && x->srid != window->srid) return 0;
    hits.db = s->db;
    hits.result = result;
    hits.space = x;
    if (ds_rtree_query(&x->tree, box, spatial_hit, &hits) != DS_OK) return 0;
    s->search_stats.spatial_delta = x->count;
    return 1;
}

/* The envelope as PostGIS gives it: a point, a line along an axis, or
 * the rectangle. */
static int envelope(const geom_t *g, geom_t *out)
{
    double box[4];
    size_t ring;
    geom_init(g->db, out);
    out->srid = g->srid;
    if (!bounds(g, box)) {
        out->type = G_POLYGON;
        return 1;
    }
    ring = 0;
    if (box[0] == box[2] && box[1] == box[3]) {
        out->type = G_POINT;
        return add_point(out, box[0], box[1]) && add_ring(out, 0) && add_part(out, G_POINT, ring);
    }
    if (box[0] == box[2] || box[1] == box[3]) {
        out->type = G_LINE;
        return add_point(out, box[0], box[1]) && add_point(out, box[2], box[3]) && add_ring(out, 0) &&
               add_part(out, G_LINE, ring);
    }
    out->type = G_POLYGON;
    return add_point(out, box[0], box[1]) && add_point(out, box[0], box[3]) && add_point(out, box[2], box[3]) &&
           add_point(out, box[2], box[1]) && add_point(out, box[0], box[1]) && add_ring(out, 0) &&
           add_part(out, G_POLYGON, ring);
}

/* Great-circle distance between two points' longitude and latitude. */
static double sphere_distance(double x1, double y1, double x2, double y2, double radius)
{
    double p1, p2, dp, dl, a;
    p1 = y1 * 3.14159265358979323846 / 180;
    p2 = y2 * 3.14159265358979323846 / 180;
    dp = p2 - p1;
    dl = (x2 - x1) * 3.14159265358979323846 / 180;
    a = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
    if (a > 1) a = 1;
    return 2 * radius * asin(sqrt(a));
}

/* ---- the functions ------------------------------------------------------ */

static int is_text(int t)
{
    return t == DB_TEXT || t == DB_NULL || t == DB_UNKNOWN;
}

static int is_number(int t)
{
    return db_is_numeric(t) || t == DB_NULL || t == DB_UNKNOWN;
}

/* Shared by type checking and the parameter description sent to a
 * client. Coordinates and distances may be fractional. */
int db_spatial_argument(db_op_t op, size_t i)
{
    if (op == OP_ST_POINT) return i < 2 ? DB_DOUBLE : DB_INTEGER;
    if (op == OP_ST_MAKEENVELOPE) return i < 4 ? DB_DOUBLE : DB_INTEGER;
    if (i == 2 && (op == OP_ST_DWITHIN || op == OP_ST_DISTANCE_SPHERE)) return DB_DOUBLE;
    if (i == 1 && (op == OP_ST_POINTN || op == OP_ST_GEOMETRYN || op == OP_ST_INTERIORRINGN ||
                   op == OP_ST_SETSRID || op == OP_ST_SRID ||
                   (op >= OP_ST_GEOMFROMTEXT && op <= OP_ST_GEOMCOLLFROMTEXT))) return DB_INTEGER;
    return DB_TEXT;
}

/* Argument i of the call: its type as the planner knows it. */
#define ARG_TYPE(args, i) ((int)(args)[i].u.basic.integer)

db_status_t db_spatial_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    size_t i, n;
    db_op_t op;
    op = ins->op;
    n = ins->index;
    for (i = 0; i < n; i++) {
        int numeric;
        numeric = db_spatial_argument(op, i) != DB_TEXT;
        if (numeric ? !is_number(ARG_TYPE(args, i)) : !is_text(ARG_TYPE(args, i)))
            return db_fail(s->db, DB_TYPE, ins->offset, numeric ? "a spatial function's number is numeric" :
                           "a geometry is its well-known text, a character string");
    }
    switch (op) {
    case OP_ST_X: case OP_ST_Y: case OP_ST_AREA: case OP_ST_LENGTH: case OP_ST_PERIMETER: case OP_ST_DISTANCE:
    case OP_ST_DISTANCESPHERE: case OP_ST_DISTANCE_SPHERE: case OP_ST_XMIN: case OP_ST_XMAX: case OP_ST_YMIN:
    case OP_ST_YMAX:
        *out = DB_DOUBLE;
        break;
    case OP_ST_SRID:
        *out = n == 2 ? DB_TEXT : DB_INTEGER;
        break;
    case OP_ST_NUMPOINTS: case OP_ST_NPOINTS: case OP_ST_NUMGEOMETRIES: case OP_ST_NUMINTERIORRINGS:
    case OP_ST_DIMENSION:
        *out = DB_INTEGER;
        break;
    case OP_ST_ISEMPTY: case OP_ST_ISCLOSED: case OP_ST_INTERSECTS: case OP_ST_DISJOINT: case OP_ST_CONTAINS:
    case OP_ST_WITHIN: case OP_ST_COVERS: case OP_ST_COVEREDBY: case OP_ST_EQUALS: case OP_ST_TOUCHES:
    case OP_ST_DWITHIN: case OP_MBR_CONTAINS: case OP_MBR_WITHIN: case OP_MBR_INTERSECTS: case OP_MBR_DISJOINT:
    case OP_MBR_EQUALS:
        *out = DB_BOOLEAN;
        break;
    default:
        *out = DB_TEXT;
        break;
    }
    return DB_OK;
}

static db_status_t double_result(db_stmt_t *s, double v, db_value_t *out)
{
    return db_double_value(s->db, v, 0, out);
}

static void boolean_result(int v, db_value_t *out)
{
    db_value_clear(out);
    out->type = DB_BOOLEAN;
    out->u.basic.integer = v != 0;
}

static void integer_result(long v, db_value_t *out)
{
    db_value_clear(out);
    out->type = DB_INTEGER;
    out->u.basic.integer = v;
}

static db_status_t text_constant(db_stmt_t *s, const char *text, db_value_t *out)
{
    writer_t w;
    memset(&w, 0, sizeof(w));
    w.db = s->db;
    puts_(&w, text);
    return text_result(s, &w, out);
}

/* A geometry of the parts first .. last - 1 of g, as type. */
static db_status_t part_result(db_stmt_t *s, const geom_t *g, int type, size_t first, size_t last,
                               db_value_t *out)
{
    writer_t w;
    char prefix[32];
    memset(&w, 0, sizeof(w));
    w.db = s->db;
    if (g->srid) {
        sprintf(prefix, "SRID=%ld;", g->srid);
        puts_(&w, prefix);
    }
    put_typed(&w, g, type, first, last);
    return text_result(s, &w, out);
}

static db_status_t point_result(db_stmt_t *s, double x, double y, long srid, db_value_t *out)
{
    geom_t g;
    db_status_t status;
    geom_init(s->db, &g);
    g.type = G_POINT;
    g.srid = srid;
    if (!add_point(&g, x, y) || !add_ring(&g, 0) || !add_part(&g, G_POINT, 0)) {
        geom_free(&g);
        return db_alloc_error(s->db);
    }
    status = geometry_result(s, &g, out);
    geom_free(&g);
    return status;
}

static int srid_argument(db_stmt_t *s, const db_value_t *v, long *out)
{
    double d;
    d = db_to_double(v);
    if (d != floor(d) || d < 0 || d > 999999999) {
        db_fail_state(s->db, "22023", DB_RANGE, 0, "an SRID is a whole number from 0 to 999999999");
        return 0;
    }
    *out = (long)d;
    return 1;
}

static int type_of_constructor(db_op_t op)
{
    switch (op) {
    case OP_ST_POINTFROMTEXT: return G_POINT;
    case OP_ST_LINEFROMTEXT: return G_LINE;
    case OP_ST_POLYFROMTEXT: return G_POLYGON;
    case OP_ST_MPOINTFROMTEXT: return G_MULTIPOINT;
    case OP_ST_MLINEFROMTEXT: return G_MULTILINE;
    case OP_ST_MPOLYFROMTEXT: return G_MULTIPOLYGON;
    case OP_ST_GEOMCOLLFROMTEXT: return G_COLLECTION;
    default: return 0;
    }
}

/* Two geometries in one reference system. */
static db_status_t same_srid(db_stmt_t *s, const geom_t *a, const geom_t *b)
{
    if (a->srid != b->srid)
        return db_fail_state(s->db, "22023", DB_TYPE, 0, "the geometries have different SRIDs");
    return DB_OK;
}

static int boxes(const geom_t *a, const geom_t *b, double *x, double *y)
{
    return bounds(a, x) && bounds(b, y);
}

db_status_t db_spatial_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    geom_t a, b;
    db_status_t status;
    db_op_t op;
    size_t i, n;
    int two, predicate;
    op = ins->op;
    n = ins->index;
    db_value_clear(out);
    for (i = 0; i < n; i++) if (args[i].type == DB_NULL) return DB_OK;
    if (op == OP_ST_POINT) {
        double x, y;
        long srid;
        srid = 0;
        if (n == 3 && !srid_argument(s, &args[2], &srid)) return s->db->error.code;
        x = db_to_double(&args[0]);
        y = db_to_double(&args[1]);
        if (same_constructor(s, op, srid, x, y, 0.0, 0.0, out)) return DB_OK;
        return point_result(s, x, y, srid, out);
    }
    if (op == OP_ST_MAKEENVELOPE) {
        geom_t e;
        double x0, y0, x1, y1;
        long srid;
        srid = 0;
        if (n == 5 && !srid_argument(s, &args[4], &srid)) return s->db->error.code;
        x0 = db_to_double(&args[0]);
        y0 = db_to_double(&args[1]);
        x1 = db_to_double(&args[2]);
        y1 = db_to_double(&args[3]);
        if (same_constructor(s, op, srid, x0, y0, x1, y1, out)) return DB_OK;
        geom_init(s->db, &e);
        e.type = G_POLYGON;
        e.srid = srid;
        if (!add_point(&e, x0, y0) || !add_point(&e, x0, y1) || !add_point(&e, x1, y1) || !add_point(&e, x1, y0) ||
            !add_point(&e, x0, y0) || !add_ring(&e, 0) || !add_part(&e, G_POLYGON, 0)) {
            geom_free(&e);
            return db_alloc_error(s->db);
        }
        status = geometry_result(s, &e, out);
        geom_free(&e);
        return status;
    }
    predicate = op == OP_ST_DISTANCE || (op >= OP_ST_INTERSECTS && op <= OP_MBR_EQUALS);
    status = search_geometry(s, &args[0].u.basic.text, predicate, &a);
    if (status != DB_OK) return status;
    two = n >= 2 && (op == OP_ST_DISTANCE || op == OP_ST_DISTANCESPHERE || op == OP_ST_DISTANCE_SPHERE ||
                     op == OP_ST_MAKELINE || (op >= OP_ST_INTERSECTS && op <= OP_MBR_EQUALS));
    if (two) {
        status = search_geometry(s, &args[1].u.basic.text, predicate, &b);
        if (status != DB_OK) { geom_free(&a); return status; }
        if (op != OP_ST_DISTANCE_SPHERE && op != OP_ST_DISTANCESPHERE) status = same_srid(s, &a, &b);
        if (status != DB_OK) { geom_free(&a); geom_free(&b); return status; }
    } else geom_init(s->db, &b);
    switch (op) {
    case OP_ST_GEOMFROMTEXT: case OP_ST_POINTFROMTEXT: case OP_ST_LINEFROMTEXT: case OP_ST_POLYFROMTEXT:
    case OP_ST_MPOINTFROMTEXT: case OP_ST_MLINEFROMTEXT: case OP_ST_MPOLYFROMTEXT: case OP_ST_GEOMCOLLFROMTEXT:
        if (type_of_constructor(op) && type_of_constructor(op) != a.type) {
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "the well-known text is of another geometry type");
            break;
        }
        if (n == 2 && !srid_argument(s, &args[1], &a.srid)) { status = s->db->error.code; break; }
        status = geometry_result(s, &a, out);
        break;
    case OP_ST_SETSRID: case OP_ST_SRID:
        if (op == OP_ST_SRID && n == 1) { integer_result(a.srid, out); break; }
        if (!srid_argument(s, &args[1], &a.srid)) { status = s->db->error.code; break; }
        status = geometry_result(s, &a, out);
        break;
    case OP_ST_ASTEXT: case OP_ST_ASEWKT: {
        writer_t w;
        memset(&w, 0, sizeof(w));
        w.db = s->db;
        put_geometry(&w, &a, op == OP_ST_ASEWKT);
        status = text_result(s, &w, out);
        break;
    }
    case OP_ST_X: case OP_ST_Y:
        if (a.type != G_POINT)
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "ST_X and ST_Y take a POINT");
        else if (a.part_count) status = double_result(s, op == OP_ST_X ? X(&a, 0) : Y(&a, 0), out);
        break;
    case OP_ST_XMIN: case OP_ST_XMAX: case OP_ST_YMIN: case OP_ST_YMAX: {
        double box[4];
        if (bounds(&a, box))
            status = double_result(s, box[op == OP_ST_XMIN ? 0 : op == OP_ST_YMIN ? 1 : op == OP_ST_XMAX ? 2 : 3], out);
        break;
    }
    case OP_ST_GEOMETRYTYPE: case OP_GEOMETRYTYPE: {
        char name[40];
        static const char *const mm[] = {"", "ST_Point", "ST_LineString", "ST_Polygon", "ST_MultiPoint",
                                         "ST_MultiLineString", "ST_MultiPolygon", "ST_GeometryCollection"};
        strcpy(name, op == OP_ST_GEOMETRYTYPE ? mm[a.type] : type_names[a.type]);
        status = text_constant(s, name, out);
        break;
    }
    case OP_ST_NUMPOINTS:
        if (a.type == G_LINE && a.part_count) integer_result((long)a.rings[0].count, out);
        else if (a.type != G_LINE)
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "ST_NumPoints takes a LINESTRING");
        else integer_result(0, out);
        break;
    case OP_ST_NPOINTS:
        integer_result((long)a.points, out);
        break;
    case OP_ST_POINTN: case OP_ST_STARTPOINT: case OP_ST_ENDPOINT: {
        long k;
        const ring_t *r;
        if (a.type != G_LINE) {
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "the function takes a LINESTRING");
            break;
        }
        if (!a.part_count) break;
        r = &a.rings[0];
        k = op == OP_ST_STARTPOINT ? 1 : op == OP_ST_ENDPOINT ? (long)r->count : (long)db_to_double(&args[1]);
        /* PostGIS counts from the end with a negative index. */
        if (k < 0) k = (long)r->count + k + 1;
        if (k >= 1 && k <= (long)r->count)
            status = point_result(s, X(&a, r->first + (size_t)k - 1), Y(&a, r->first + (size_t)k - 1), a.srid, out);
        break;
    }
    case OP_ST_NUMGEOMETRIES:
        integer_result(a.type == G_COLLECTION ? (long)a.member_count :
                       a.type >= G_MULTIPOINT ? (long)a.part_count : a.part_count ? 1 : 0, out);
        break;
    case OP_ST_GEOMETRYN: {
        long k;
        k = (long)db_to_double(&args[1]);
        if (a.type == G_COLLECTION) {
            size_t first, last;
            if (k < 1 || k > (long)a.member_count) break;
            for (first = 0; first < a.part_count && a.parts[first].member != (size_t)k - 1; first++) {}
            for (last = first; last < a.part_count && a.parts[last].member == (size_t)k - 1; last++) {}
            status = part_result(s, &a, a.members[k - 1], first, last, out);
        } else if (a.type >= G_MULTIPOINT) {
            if (k >= 1 && k <= (long)a.part_count)
                status = part_result(s, &a, a.parts[k - 1].kind, (size_t)k - 1, (size_t)k, out);
        } else if (k == 1 && a.part_count) status = geometry_result(s, &a, out);
        break;
    }
    case OP_ST_EXTERIORRING: case OP_ST_INTERIORRINGN: case OP_ST_NUMINTERIORRINGS: {
        long k;
        if (a.type != G_POLYGON) {
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "the function takes a POLYGON");
            break;
        }
        if (op == OP_ST_NUMINTERIORRINGS) {
            integer_result(a.part_count ? (long)a.parts[0].rings - 1 : 0, out);
            break;
        }
        if (!a.part_count) break;
        k = op == OP_ST_EXTERIORRING ? 0 : (long)db_to_double(&args[1]);
        if (k >= 0 && k < (long)a.parts[0].rings) {
            /* The ring as a LINESTRING. */
            geom_t line;
            const ring_t *r;
            size_t j;
            r = &a.rings[a.parts[0].ring + (size_t)k];
            geom_init(s->db, &line);
            line.type = G_LINE;
            line.srid = a.srid;
            for (j = 0; j < r->count; j++) if (!add_point(&line, X(&a, r->first + j), Y(&a, r->first + j))) break;
            if (j < r->count || !add_ring(&line, 0) || !add_part(&line, G_LINE, 0)) status = db_alloc_error(s->db);
            else status = geometry_result(s, &line, out);
            geom_free(&line);
        }
        break;
    }
    case OP_ST_ISEMPTY:
        boolean_result(a.part_count == 0, out);
        break;
    case OP_ST_ISCLOSED: {
        int closed;
        closed = 1;
        for (i = 0; i < a.part_count; i++) {
            const ring_t *r;
            if (a.parts[i].kind != G_LINE) continue;
            r = &a.rings[a.parts[i].ring];
            if (X(&a, r->first) != X(&a, r->first + r->count - 1) || Y(&a, r->first) != Y(&a, r->first + r->count - 1))
                closed = 0;
        }
        boolean_result(closed, out);
        break;
    }
    case OP_ST_DIMENSION:
        if (a.part_count) integer_result(dimension(&a), out);
        else integer_result(a.type == G_POINT || a.type == G_MULTIPOINT ? 0 : a.type == G_LINE ||
                            a.type == G_MULTILINE ? 1 : a.type == G_COLLECTION ? 0 : 2, out);
        break;
    case OP_ST_ENVELOPE: {
        geom_t e;
        if (!envelope(&a, &e)) status = db_alloc_error(s->db);
        else status = geometry_result(s, &e, out);
        geom_free(&e);
        break;
    }
    case OP_ST_AREA:
        status = double_result(s, area(&a), out);
        break;
    case OP_ST_LENGTH:
        status = double_result(s, length_of(&a, G_LINE), out);
        break;
    case OP_ST_PERIMETER:
        status = double_result(s, length_of(&a, G_POLYGON), out);
        break;
    case OP_ST_CENTROID: {
        double x, y;
        if (centroid(&a, &x, &y)) status = point_result(s, x, y, a.srid, out);
        else {
            geom_t e;
            geom_init(s->db, &e);
            e.type = G_POINT;
            e.srid = a.srid;
            status = geometry_result(s, &e, out);
        }
        break;
    }
    case OP_ST_MAKELINE:
        if (a.type != G_POINT || b.type != G_POINT || !a.part_count || !b.part_count) {
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "ST_MakeLine takes two points");
            break;
        }
        {
            geom_t line;
            geom_init(s->db, &line);
            line.type = G_LINE;
            line.srid = a.srid;
            if (!add_point(&line, X(&a, 0), Y(&a, 0)) || !add_point(&line, X(&b, 0), Y(&b, 0)) ||
                !add_ring(&line, 0) || !add_part(&line, G_LINE, 0))
                status = db_alloc_error(s->db);
            else status = geometry_result(s, &line, out);
            geom_free(&line);
        }
        break;
    case OP_ST_DISTANCE:
        if (a.part_count && b.part_count) status = double_result(s, distance(&a, &b), out);
        break;
    case OP_ST_DISTANCESPHERE: case OP_ST_DISTANCE_SPHERE: {
        double radius;
        if (a.type != G_POINT || b.type != G_POINT || !a.part_count || !b.part_count) {
            status = db_fail_state(s->db, "22023", DB_TYPE, 0, "a spherical distance is between two points");
            break;
        }
        /* PostGIS's mean radius; MySQL's own, or the one given. */
        radius = op == OP_ST_DISTANCESPHERE ? 6371008.7714 : n == 3 ? db_to_double(&args[2]) : 6370986.0;
        if (radius <= 0) {
            status = db_fail_state(s->db, "22003", DB_RANGE, 0, "the radius is positive");
            break;
        }
        status = double_result(s, sphere_distance(X(&a, 0), Y(&a, 0), X(&b, 0), Y(&b, 0), radius), out);
        break;
    }
    case OP_ST_INTERSECTS:
        boolean_result(intersects(&a, &b), out);
        break;
    case OP_ST_DISJOINT:
        boolean_result(!intersects(&a, &b), out);
        break;
    case OP_ST_CONTAINS:
        boolean_result(contains(&a, &b), out);
        break;
    case OP_ST_WITHIN:
        boolean_result(contains(&b, &a), out);
        break;
    case OP_ST_COVERS:
        boolean_result(covers(&a, &b), out);
        break;
    case OP_ST_COVEREDBY:
        boolean_result(covers(&b, &a), out);
        break;
    case OP_ST_EQUALS:
        boolean_result((!a.part_count && !b.part_count) || (covers(&a, &b) && covers(&b, &a)), out);
        break;
    case OP_ST_TOUCHES:
        boolean_result(touches(&a, &b), out);
        break;
    case OP_ST_DWITHIN:
        if (a.part_count && b.part_count) boolean_result(distance(&a, &b) <= db_to_double(&args[2]), out);
        else boolean_result(0, out);
        break;
    default: {
        /* MySQL's MBR predicates: the bounding rectangles. */
        double x[4], y[4];
        if (!boxes(&a, &b, x, y)) {
            boolean_result(op == OP_MBR_DISJOINT, out);
            break;
        }
        switch (op) {
        case OP_MBR_CONTAINS:
            boolean_result(x[0] <= y[0] && x[1] <= y[1] && x[2] >= y[2] && x[3] >= y[3], out);
            break;
        case OP_MBR_WITHIN:
            boolean_result(y[0] <= x[0] && y[1] <= x[1] && y[2] >= x[2] && y[3] >= x[3], out);
            break;
        case OP_MBR_EQUALS:
            boolean_result(x[0] == y[0] && x[1] == y[1] && x[2] == y[2] && x[3] == y[3], out);
            break;
        default: {
            int meet;
            meet = x[0] <= y[2] && y[0] <= x[2] && x[1] <= y[3] && y[1] <= x[3];
            boolean_result(op == OP_MBR_INTERSECTS ? meet : !meet, out);
            break;
        }
        }
        break;
    }
    }
    geom_free(&a);
    geom_free(&b);
    return status;
}
#endif /* DSADB_OMIT_SPATIAL */
