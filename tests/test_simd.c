/* simd.c's loops against their portable references, bit for bit: vector
 * distances over doubles side by side and packed after tag bytes, the
 * float loops HNSW searches run, and masked column sums, at every length
 * up to 70 and with values of every scale (subnormal, huge, signed zeros,
 * exact ties). A make SIMD=1 build runs the lanes at once; both builds
 * must print the same digest, which tests the portable loops too.
 *
 *     build/test-simd */
#include "internal.h"
#include <float.h>
#include <math.h>
#include <stdio.h>

static unsigned long state = 88172645UL;

static unsigned long next(void)
{
    state ^= (state << 13) & 0xFFFFFFFFUL;
    state ^= state >> 17;
    state ^= (state << 5) & 0xFFFFFFFFUL;
    return state & 0xFFFFFFFFUL;
}

static double some_double(void)
{
    unsigned long kind;
    double x;
    kind = next() % 16;
    x = ((double)next() / 4294967296.0 - 0.5) * 8.0;
    if (kind == 0) return 0.0;
    if (kind == 1) return -0.0;
    if (kind == 2) return x * DBL_MIN;
    if (kind == 3) return x * 1e300;
    if (kind == 4) return (double)(long)(x * 4.0);
    if (kind == 5) return x * 1e-150;
    return x;
}

static unsigned long digest = 2166136261UL;
static int failures = 0;
static long checks = 0;

static void fold(const void *p, size_t n)
{
    const unsigned char *b;
    size_t i;
    b = (const unsigned char *)p;
    for (i = 0; i < n; i++) digest = ((digest ^ b[i]) * 16777619UL) & 0xFFFFFFFFUL;
}

static void same_double(double a, double b, const char *what, size_t n)
{
    checks++;
    fold(&a, sizeof(a));
    if (memcmp(&a, &b, sizeof(a)) && !(a != a && b != b)) {
        if (failures++ < 10) printf("%s, %lu elements: %.17g against %.17g\n", what, (unsigned long)n, a, b);
    }
}

static void same_float(float a, float b, const char *what, size_t n)
{
    checks++;
    fold(&a, sizeof(a));
    if (memcmp(&a, &b, sizeof(a)) && !(a != a && b != b)) {
        if (failures++ < 10) printf("%s, %lu elements: %.9g against %.9g\n", what, (unsigned long)n, a, b);
    }
}

int main(void)
{
    double a[70], b[70], d1, d2, n1, n2, m1, m2;
    unsigned char pa[70 * 9 + 1], pb[70 * 9 + 1], valid[70], mask[70];
    float fa[70], fb[70];
    long values[70], bound;
    size_t n, i;
    int round, any1, any2;
    for (round = 0; round < 400; round++) {
        for (n = 0; n <= 70; n++) {
            for (i = 0; i < n; i++) {
                a[i] = some_double();
                b[i] = next() % 5 ? some_double() : a[i];
                fa[i] = (float)(a[i] / (fabs(a[i]) > 1e30 ? 1e290 : 1.0));
                fb[i] = (float)(b[i] / (fabs(b[i]) > 1e30 ? 1e290 : 1.0));
                if (fabs(fa[i]) > 1e30f || fabs(fb[i]) > 1e30f) fa[i] = fb[i] = 1.0f;
                pa[i * 9] = pb[i * 9] = 7;
                memcpy(pa + i * 9 + 1, &a[i], 8);
                memcpy(pb + i * 9 + 1, &b[i], 8);
            }
            same_double(db_simd_l2sq((const unsigned char *)a, (const unsigned char *)b, 8, n),
                        db_simd_l2sq_portable((const unsigned char *)a, (const unsigned char *)b, 8, n), "l2", n);
            same_double(db_simd_dot((const unsigned char *)a, (const unsigned char *)b, 8, n),
                        db_simd_dot_portable((const unsigned char *)a, (const unsigned char *)b, 8, n), "dot", n);
            same_double(db_simd_l1((const unsigned char *)a, (const unsigned char *)b, 8, n),
                        db_simd_l1_portable((const unsigned char *)a, (const unsigned char *)b, 8, n), "l1", n);
            db_simd_cosine((const unsigned char *)a, (const unsigned char *)b, 8, n, &d1, &n1, &m1);
            db_simd_cosine_portable((const unsigned char *)a, (const unsigned char *)b, 8, n, &d2, &n2, &m2);
            same_double(d1, d2, "cosine products", n);
            same_double(n1, n2, "cosine first norm", n);
            same_double(m1, m2, "cosine second norm", n);
            /* Packed: the same numbers, so the same sums. */
            same_double(db_simd_l2sq(pa + 1, pb + 1, 9, n),
                        db_simd_l2sq_portable((const unsigned char *)a, (const unsigned char *)b, 8, n),
                        "packed l2", n);
            same_double(db_simd_dot(pa + 1, pb + 1, 9, n),
                        db_simd_dot_portable((const unsigned char *)a, (const unsigned char *)b, 8, n),
                        "packed dot", n);
            same_double(db_simd_l1(pa + 1, pb + 1, 9, n),
                        db_simd_l1_portable((const unsigned char *)a, (const unsigned char *)b, 8, n),
                        "packed l1", n);
            same_float(db_simd_l2sq_float(fa, fb, n), db_simd_l2sq_float_portable(fa, fb, n), "float l2", n);
            same_float(db_simd_dot_float(fa, fb, n), db_simd_dot_float_portable(fa, fb, n), "float dot", n);
            same_float(db_simd_l1_float(fa, fb, n), db_simd_l1_float_portable(fa, fb, n), "float l1", n);
            bound = round % 2 ? 1000L : 1L << 40;
            for (i = 0; i < n; i++) {
                values[i] = (long)(next() % (unsigned long)(2 * bound)) - bound;
                valid[i] = (unsigned char)(next() % 4 != 0);
                mask[i] = (unsigned char)(next() % 3 != 0);
            }
            {
                long s1, s2, model;
                checks++;
                s1 = db_simd_sum(values, valid, mask, n, &any1);
                s2 = db_simd_sum_portable(values, valid, mask, n, &any2);
                model = 0;
                for (i = 0; i < n; i++) if (mask[i] && valid[i]) model += values[i];
                fold(&s1, sizeof(s1));
                if (s1 != s2 || s1 != model || any1 != any2) {
                    if (failures++ < 10) printf("sum, %lu elements: %ld, %ld, %ld\n", (unsigned long)n, s1, s2, model);
                }
            }
        }
    }
    printf("simd (%s build): %ld checks, digest %08lx\n", db_simd_build() ? "SIMD" : "portable", checks, digest);
    return failures ? 1 : 0;
}
