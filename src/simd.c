/* Loops over arrays of numbers: vector distances and column sums.
 *
 * Each loop keeps four lanes: element i goes to lane i % 4, the elements
 * past the last whole four to lane 0, and the lanes are added as
 * (l0 + l1) + (l2 + l3) at the end. Four independent sums keep a core's
 * adders busy where one sum waits on each addition before the next. A
 * build with make SIMD=1 (DSADB_SIMD) does the four lanes at once with
 * GCC's vector extensions, which the compiler maps to SSE, AVX or NEON;
 * it adds and multiplies lane by lane in the same order, without fused
 * multiply-adds (ISO C's -ffp-contract=off), so it gives the same bits as
 * the portable loop, which stays the reference (tests/test_simd.c). */
#include "internal.h"
#include <math.h>

#include "simd.h"

#if LANES_AT_ONCE
typedef double dlanes_t __attribute__((vector_size(4 * sizeof(double))));
typedef union dlanes {
    dlanes_t v;
    double d[4];
} dlanes_u;
#endif

int db_simd_build(void)
{
    return LANES_AT_ONCE;
}

static double at(const unsigned char *p)
{
    double d;
    memcpy(&d, p, sizeof(d));
    return d;
}

/* ---- the portable loops: the reference ------------------------------- */

double db_simd_l2sq_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    double s0, s1, s2, s3, d;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        d = at(a + i * stride) - at(b + i * stride);
        s0 += d * d;
        d = at(a + (i + 1) * stride) - at(b + (i + 1) * stride);
        s1 += d * d;
        d = at(a + (i + 2) * stride) - at(b + (i + 2) * stride);
        s2 += d * d;
        d = at(a + (i + 3) * stride) - at(b + (i + 3) * stride);
        s3 += d * d;
    }
    for (; i < n; i++) {
        d = at(a + i * stride) - at(b + i * stride);
        s0 += d * d;
    }
    return (s0 + s1) + (s2 + s3);
}

double db_simd_dot_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    double s0, s1, s2, s3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        s0 += at(a + i * stride) * at(b + i * stride);
        s1 += at(a + (i + 1) * stride) * at(b + (i + 1) * stride);
        s2 += at(a + (i + 2) * stride) * at(b + (i + 2) * stride);
        s3 += at(a + (i + 3) * stride) * at(b + (i + 3) * stride);
    }
    for (; i < n; i++) s0 += at(a + i * stride) * at(b + i * stride);
    return (s0 + s1) + (s2 + s3);
}

/* |x - y|, without a branch to mispredict: fabs only clears the sign,
 * and a sum that starts at +0 is the same whether a zero added is +0 or
 * -0. */
static double absolute(double d)
{
    return fabs(d);
}

double db_simd_l1_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    double s0, s1, s2, s3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        s0 += absolute(at(a + i * stride) - at(b + i * stride));
        s1 += absolute(at(a + (i + 1) * stride) - at(b + (i + 1) * stride));
        s2 += absolute(at(a + (i + 2) * stride) - at(b + (i + 2) * stride));
        s3 += absolute(at(a + (i + 3) * stride) - at(b + (i + 3) * stride));
    }
    for (; i < n; i++) s0 += absolute(at(a + i * stride) - at(b + i * stride));
    return (s0 + s1) + (s2 + s3);
}

void db_simd_cosine_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n,
                             double *dot, double *na, double *nb)
{
    double p0, p1, p2, p3, x0, x1, x2, x3, y0, y1, y2, y3, u, w;
    size_t i;
    p0 = p1 = p2 = p3 = x0 = x1 = x2 = x3 = y0 = y1 = y2 = y3 = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        u = at(a + i * stride);
        w = at(b + i * stride);
        p0 += u * w;
        x0 += u * u;
        y0 += w * w;
        u = at(a + (i + 1) * stride);
        w = at(b + (i + 1) * stride);
        p1 += u * w;
        x1 += u * u;
        y1 += w * w;
        u = at(a + (i + 2) * stride);
        w = at(b + (i + 2) * stride);
        p2 += u * w;
        x2 += u * u;
        y2 += w * w;
        u = at(a + (i + 3) * stride);
        w = at(b + (i + 3) * stride);
        p3 += u * w;
        x3 += u * u;
        y3 += w * w;
    }
    for (; i < n; i++) {
        u = at(a + i * stride);
        w = at(b + i * stride);
        p0 += u * w;
        x0 += u * u;
        y0 += w * w;
    }
    *dot = (p0 + p1) + (p2 + p3);
    *na = (x0 + x1) + (x2 + x3);
    *nb = (y0 + y1) + (y2 + y3);
}

float db_simd_l2sq_float_portable(const float *a, const float *b, size_t n)
{
    return simd_l2sq_float_portable(a, b, n);
}

float db_simd_dot_float_portable(const float *a, const float *b, size_t n)
{
    return simd_dot_float_portable(a, b, n);
}

float db_simd_l1_float_portable(const float *a, const float *b, size_t n)
{
    return simd_l1_float_portable(a, b, n);
}

float db_simd_l2sq_float(const float *a, const float *b, size_t n)
{
    return simd_l2sq_float(a, b, n);
}

float db_simd_dot_float(const float *a, const float *b, size_t n)
{
    return simd_dot_float(a, b, n);
}

float db_simd_l1_float(const float *a, const float *b, size_t n)
{
    return simd_l1_float(a, b, n);
}

/* The sum of the values whose mask and valid bytes are both set, none of
 * them further from zero than `bound`, and whether there was one. With
 * bound * n within a long, no partial sum overflows, so the lanes need no
 * checks between additions. */
long db_simd_sum_portable(const long *values, const unsigned char *valid, const unsigned char *mask, size_t n,
                          int *any)
{
    long s0, s1, s2, s3;
    unsigned int seen;
    size_t i;
    s0 = s1 = s2 = s3 = 0;
    seen = 0;
    for (i = 0; i + 4 <= n; i += 4) {
        unsigned int k0, k1, k2, k3;
        k0 = (unsigned int)(mask[i] & valid[i] & 1);
        k1 = (unsigned int)(mask[i + 1] & valid[i + 1] & 1);
        k2 = (unsigned int)(mask[i + 2] & valid[i + 2] & 1);
        k3 = (unsigned int)(mask[i + 3] & valid[i + 3] & 1);
        s0 += values[i] & -(long)k0;
        s1 += values[i + 1] & -(long)k1;
        s2 += values[i + 2] & -(long)k2;
        s3 += values[i + 3] & -(long)k3;
        seen |= k0 | k1 | k2 | k3;
    }
    for (; i < n; i++) {
        unsigned int k;
        k = (unsigned int)(mask[i] & valid[i] & 1);
        s0 += values[i] & -(long)k;
        seen |= k;
    }
    *any = seen != 0;
    return (s0 + s1) + (s2 + s3);
}

/* ---- four lanes at once ------------------------------------------------ */

#if LANES_AT_ONCE

static void load4(dlanes_u *x, const unsigned char *p, size_t stride)
{
    x->d[0] = at(p);
    x->d[1] = at(p + stride);
    x->d[2] = at(p + 2 * stride);
    x->d[3] = at(p + 3 * stride);
}

double db_simd_l2sq(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    dlanes_u s, x, y;
    double d, tail;
    size_t i;
    s.d[0] = s.d[1] = s.d[2] = s.d[3] = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        load4(&x, a + i * stride, stride);
        load4(&y, b + i * stride, stride);
        x.v = x.v - y.v;
        s.v = s.v + x.v * x.v;
    }
    tail = s.d[0];
    for (; i < n; i++) {
        d = at(a + i * stride) - at(b + i * stride);
        tail += d * d;
    }
    return (tail + s.d[1]) + (s.d[2] + s.d[3]);
}

double db_simd_dot(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    dlanes_u s, x, y;
    double tail;
    size_t i;
    s.d[0] = s.d[1] = s.d[2] = s.d[3] = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        load4(&x, a + i * stride, stride);
        load4(&y, b + i * stride, stride);
        s.v = s.v + x.v * y.v;
    }
    tail = s.d[0];
    for (; i < n; i++) tail += at(a + i * stride) * at(b + i * stride);
    return (tail + s.d[1]) + (s.d[2] + s.d[3]);
}

double db_simd_l1(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    dlanes_u s, x, y, z;
    double d, tail;
    size_t i;
    s.d[0] = s.d[1] = s.d[2] = s.d[3] = 0.0;
    for (i = 0; i + 4 <= n; i += 4) {
        load4(&x, a + i * stride, stride);
        load4(&y, b + i * stride, stride);
        x.v = x.v - y.v;
        z.d[0] = fabs(x.d[0]);
        z.d[1] = fabs(x.d[1]);
        z.d[2] = fabs(x.d[2]);
        z.d[3] = fabs(x.d[3]);
        s.v = s.v + z.v;
    }
    tail = s.d[0];
    for (; i < n; i++) {
        d = at(a + i * stride) - at(b + i * stride);
        tail += absolute(d);
    }
    return (tail + s.d[1]) + (s.d[2] + s.d[3]);
}

void db_simd_cosine(const unsigned char *a, const unsigned char *b, size_t stride, size_t n, double *dot,
                    double *na, double *nb)
{
    dlanes_u p, x2, y2, x, y;
    double tp, tx, ty, u, w;
    size_t i;
    p.d[0] = p.d[1] = p.d[2] = p.d[3] = 0.0;
    x2 = y2 = p;
    for (i = 0; i + 4 <= n; i += 4) {
        load4(&x, a + i * stride, stride);
        load4(&y, b + i * stride, stride);
        p.v = p.v + x.v * y.v;
        x2.v = x2.v + x.v * x.v;
        y2.v = y2.v + y.v * y.v;
    }
    tp = p.d[0];
    tx = x2.d[0];
    ty = y2.d[0];
    for (; i < n; i++) {
        u = at(a + i * stride);
        w = at(b + i * stride);
        tp += u * w;
        tx += u * u;
        ty += w * w;
    }
    *dot = (tp + p.d[1]) + (p.d[2] + p.d[3]);
    *na = (tx + x2.d[1]) + (x2.d[2] + x2.d[3]);
    *nb = (ty + y2.d[1]) + (y2.d[2] + y2.d[3]);
}

long db_simd_sum(const long *values, const unsigned char *valid, const unsigned char *mask, size_t n, int *any)
{
    return db_simd_sum_portable(values, valid, mask, n, any);
}

#else

double db_simd_l2sq(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    return db_simd_l2sq_portable(a, b, stride, n);
}

double db_simd_dot(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    return db_simd_dot_portable(a, b, stride, n);
}

double db_simd_l1(const unsigned char *a, const unsigned char *b, size_t stride, size_t n)
{
    return db_simd_l1_portable(a, b, stride, n);
}

void db_simd_cosine(const unsigned char *a, const unsigned char *b, size_t stride, size_t n, double *dot,
                    double *na, double *nb)
{
    db_simd_cosine_portable(a, b, stride, n, dot, na, nb);
}

long db_simd_sum(const long *values, const unsigned char *valid, const unsigned char *mask, size_t n, int *any)
{
    return db_simd_sum_portable(values, valid, mask, n, any);
}

#endif
