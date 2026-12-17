/* U01 independent C89 enumeration. Small fixture only. */
#include <stdio.h>
#include <stdlib.h>
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
typedef struct {
    int pid, tenant, supplier;
    char region;
    int token, x, y, vx, vy, price, vb, ve, sb, se;
} Offer;
typedef struct { int src, dst, allowed; } Edge;
typedef struct { int s, v, price, k, hide; } Trial;
static const Trial trials[] = {
    {10,5,500,2,0},{12,5,500,2,0},{10,5,500,2,2},{10,5,500,2,0},
    {10,7,500,20,0},{10,5,50,20,0},{10,5,500,20,0}
};
static const Edge edges[] = {
    {1,2,1},{1,2,1},{2,3,1},{1,4,1},{4,3,1},{1,5,1},{5,6,1},
    {3,7,1},{1,8,0},{2,2,1}
};
static const Offer offers[] = {
    {1,1,2,'N',1,5,4,3,0,100,0,9,0,11},
    {1,1,2,'N',1,5,4,0,0,105,0,9,11,99},
    {2,1,3,'S',1,0,0,1,0,200,0,7,0,99},
    {3,1,4,'N',1,10,10,0,2,300,0,9,0,99},
    {4,1,2,'N',1,1,1,2,0,400,0,9,0,99},
    {5,2,2,'S',1,1,1,0,0,190,0,9,0,99},
    {6,1,6,'S',1,1,1,0,0,191,0,9,0,99},
    {7,1,7,'S',1,1,1,0,0,192,0,9,0,99},
    {8,1,8,'S',1,1,1,0,0,193,0,9,0,99},
    {9,1,2,'S',0,1,1,0,0,194,0,9,0,99},
    {10,1,2,'S',1,-1,1,0,0,195,0,9,0,99}, /* -1 encodes missing x */
    {11,1,2,'S',1,11,1,0,0,196,0,9,0,99},
    {12,1,2,'S',1,1,1,0,0,501,0,9,0,99},
    {13,1,2,'S',1,1,1,0,0,197,7,9,0,99}
};
static int reaches(int src, int dst, int hops)
{
    int i;
    if (hops == 0 || src == 5 || dst == 5) return 0;
    for (i=0; i<COUNT(edges); ++i) {
        const Edge *e = &edges[i];
        if (e->src != src || !e->allowed || e->dst == 5) continue;
        if (e->dst == dst || reaches(e->dst,dst,hops-1)) return 1;
    }
    return 0;
}
static int distance2(const Offer *o) { return o->vx*o->vx + o->vy*o->vy; }
static int earlier(const Offer *a, const Offer *b)
{
    if (distance2(a) != distance2(b)) return distance2(a) < distance2(b);
    return a->pid < b->pid;
}
int main(void)
{
    int t, i, j, n, sum, count;
    const Offer *list[COUNT(offers)], *o;
    const Trial *q;
    puts("scenario\tpos\tpid\td2\tcents\tregion\tregion_n\tregion_cents");
    for (t=0; t<COUNT(trials); ++t) {
        q = &trials[t];
        n = 0;
        for (i=0; i<COUNT(offers); ++i) {
            o = &offers[i];
            if (o->tenant != 1 || o->pid == q->hide || !o->token ||
                o->price > q->price || o->x < 0 || o->x > 10 || o->y < 0 ||
                o->y > 10 || q->v < o->vb || q->v >= o->ve || q->s < o->sb ||
                q->s >= o->se || !reaches(1,o->supplier,2)) continue;
            for (j=n; j>0 && earlier(o,list[j-1]); --j) list[j] = list[j-1];
            list[j] = o;
            ++n;
        }
        for (i=0; i<n && i<q->k; ++i) {
            sum = count = 0;
            o = list[i];
            for (j=0; j<n; ++j) if (list[j]->region == o->region) {
                ++count;
                sum += list[j]->price;
            }
            printf("%d\t%d\t%d\t%d\t%d\t%c\t%d\t%d\n", t+1,i+1,o->pid,
                distance2(o),o->price,o->region,count,sum);
        }
    }
    return ferror(stdout) ? EXIT_FAILURE : EXIT_SUCCESS;
}
