/* The float loops HNSW searches run (hnsw.c), here so that they inline
 * where they are called; simd.c exports them for tests/test_simd.c. Four
 * lanes, as simd.c's double loops: element i in lane i % 4, the tail in
 * lane 0, (l0 + l1) + (l2 + l3); with DSADB_SIMD (make SIMD=1) the lanes
 * go at once through GCC's vector extensions, with the same bits. */
#ifndef DSADB_SIMD_H
#define DSADB_SIMD_H

#include <math.h>
#include <string.h>

#if defined(DSADB_SIMD) && defined(__GNUC__)
#define LANES_AT_ONCE 1
#else
#define LANES_AT_ONCE 0
#endif

#ifdef __GNUC__
#define SIMD_KEPT __attribute__((unused))
#else
#define SIMD_KEPT
#endif

SIMD_KEPT static float simd_l2sq_float_portable(const float *a, const float *b, size_t n)
{
    float s0, s1, s2, s3, d0, d1, d2, d3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        d0 = a[i] - b[i];
        d1 = a[i + 1] - b[i + 1];
        d2 = a[i + 2] - b[i + 2];
        d3 = a[i + 3] - b[i + 3];
        s0 += d0 * d0;
        s1 += d1 * d1;
        s2 += d2 * d2;
        s3 += d3 * d3;
    }
    for (; i < n; i++) {
        d0 = a[i] - b[i];
        s0 += d0 * d0;
    }
    return (s0 + s1) + (s2 + s3);
}

SIMD_KEPT static float simd_dot_float_portable(const float *a, const float *b, size_t n)
{
    float s0, s1, s2, s3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        s0 += a[i] * b[i];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    for (; i < n; i++) s0 += a[i] * b[i];
    return (s0 + s1) + (s2 + s3);
}

/* fabs only clears the sign: no branch, and a sum from +0 is the same
 * whether a zero added is +0 or -0. */
SIMD_KEPT static float simd_l1_float_portable(const float *a, const float *b, size_t n)
{
    float s0, s1, s2, s3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        s0 += (float)fabs(a[i] - b[i]);
        s1 += (float)fabs(a[i + 1] - b[i + 1]);
        s2 += (float)fabs(a[i + 2] - b[i + 2]);
        s3 += (float)fabs(a[i + 3] - b[i + 3]);
    }
    for (; i < n; i++) s0 += (float)fabs(a[i] - b[i]);
    return (s0 + s1) + (s2 + s3);
}

/* A float query against a node kept in 8 bits: element i is s * c[i]. */
SIMD_KEPT static float simd_l2sq_q8(const float *q, const signed char *c, float s, size_t n)
{
    float s0, s1, s2, s3, d0, d1, d2, d3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        d0 = q[i] - s * (float)c[i];
        d1 = q[i + 1] - s * (float)c[i + 1];
        d2 = q[i + 2] - s * (float)c[i + 2];
        d3 = q[i + 3] - s * (float)c[i + 3];
        s0 += d0 * d0;
        s1 += d1 * d1;
        s2 += d2 * d2;
        s3 += d3 * d3;
    }
    for (; i < n; i++) {
        d0 = q[i] - s * (float)c[i];
        s0 += d0 * d0;
    }
    return (s0 + s1) + (s2 + s3);
}

SIMD_KEPT static float simd_dot_q8(const float *q, const signed char *c, float s, size_t n)
{
    float s0, s1, s2, s3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        s0 += q[i] * (float)c[i];
        s1 += q[i + 1] * (float)c[i + 1];
        s2 += q[i + 2] * (float)c[i + 2];
        s3 += q[i + 3] * (float)c[i + 3];
    }
    for (; i < n; i++) s0 += q[i] * (float)c[i];
    return s * ((s0 + s1) + (s2 + s3));
}

SIMD_KEPT static float simd_l1_q8(const float *q, const signed char *c, float s, size_t n)
{
    float s0, s1, s2, s3;
    size_t i;
    s0 = s1 = s2 = s3 = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        s0 += (float)fabs(q[i] - s * (float)c[i]);
        s1 += (float)fabs(q[i + 1] - s * (float)c[i + 1]);
        s2 += (float)fabs(q[i + 2] - s * (float)c[i + 2]);
        s3 += (float)fabs(q[i + 3] - s * (float)c[i + 3]);
    }
    for (; i < n; i++) s0 += (float)fabs(q[i] - s * (float)c[i]);
    return (s0 + s1) + (s2 + s3);
}

#if LANES_AT_ONCE
typedef float flanes_t __attribute__((vector_size(4 * sizeof(float))));
typedef union flanes {
    flanes_t v;
    float f[4];
} flanes_u;

SIMD_KEPT static float simd_l2sq_float(const float *a, const float *b, size_t n)
{
    flanes_u s, x, y;
    float d, tail;
    size_t i;
    s.f[0] = s.f[1] = s.f[2] = s.f[3] = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        memcpy(x.f, a + i, sizeof(x.f));
        memcpy(y.f, b + i, sizeof(y.f));
        x.v = x.v - y.v;
        s.v = s.v + x.v * x.v;
    }
    tail = s.f[0];
    for (; i < n; i++) {
        d = a[i] - b[i];
        tail += d * d;
    }
    return (tail + s.f[1]) + (s.f[2] + s.f[3]);
}

SIMD_KEPT static float simd_dot_float(const float *a, const float *b, size_t n)
{
    flanes_u s, x, y;
    float tail;
    size_t i;
    s.f[0] = s.f[1] = s.f[2] = s.f[3] = 0.0f;
    for (i = 0; i + 4 <= n; i += 4) {
        memcpy(x.f, a + i, sizeof(x.f));
        memcpy(y.f, b + i, sizeof(y.f));
        s.v = s.v + x.v * y.v;
    }
    tail = s.f[0];
    for (; i < n; i++) tail += a[i] * b[i];
    return (tail + s.f[1]) + (s.f[2] + s.f[3]);
}

#define simd_l1_float simd_l1_float_portable
#else
#define simd_l2sq_float simd_l2sq_float_portable
#define simd_dot_float simd_dot_float_portable
#define simd_l1_float simd_l1_float_portable
#endif

#endif
