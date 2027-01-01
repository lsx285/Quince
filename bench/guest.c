#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef uint32_t u32;
typedef uint64_t u64;

static __attribute__((noinline)) u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

static u64 calls(void) { return fib(35); }

static u64 sieve(void)
{
    enum { N = 4000000 };
    static unsigned char s[N];
    u64 n = 0;
    for (int r = 0; r < 4; r++) {
        memset(s, 1, N);
        for (u32 i = 2; i * i < N; i++)
            if (s[i])
                for (u32 k = i * i; k < N; k += i) s[k] = 0;
        for (u32 i = 2; i < N; i++) n += s[i];
    }
    return n;
}

static u64 hash(void)
{
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < 60000000; i++) h = (h ^ (i & 255)) * 1099511628211ull, h ^= h >> 29;
    return h;
}

static int by_value(const void *a, const void *b) { return (*(const u32 *)a > *(const u32 *)b) - (*(const u32 *)a < *(const u32 *)b); }

static u64 sorting(void)
{
    enum { N = 600000 };
    static u32 v[N];
    u32 x = 1;
    for (u32 i = 0; i < N; i++) x = x * 1664525 + 1013904223, v[i] = x;
    qsort(v, N, 4, by_value);
    return v[N / 2];
}

typedef struct Node {
    struct Node *l, *r;
    u32 key;
} Node;

static u64 trees(void)
{
    Node *root = 0;
    u32 x = 7;
    u64 depth = 0;
    for (u32 i = 0; i < 300000; i++) {
        x = x * 1664525 + 1013904223;
        Node **at = &root;
        while (*at) at = x < (*at)->key ? &(*at)->l : &(*at)->r, depth++;
        *at = calloc(1, sizeof **at);
        (*at)->key = x;
    }
    return depth;
}

static u64 matrix(void)
{
    enum { N = 220 };
    static double a[N][N], b[N][N], c[N][N];
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) a[i][j] = i + j, b[i][j] = i - j;
    for (int r = 0; r < 3; r++)
        for (int i = 0; i < N; i++)
            for (int j = 0; j < N; j++) {
                double t = 0;
                for (int k = 0; k < N; k++) t += a[i][k] * b[k][j];
                c[i][j] += t;
            }
    return (u64)c[7][9];
}

static u64 bodies(void)
{
    double p[5][3] = {{0, 0, 0}, {4.8, -1.1, -0.1}, {8.3, 4.1, -0.4}, {12.8, -15.1, -0.2}, {15.3, -25.9, 0.1}}, v[5][3] = {{0}}, m[5] = {39, 0.03, 0.01, 0.001, 0.002};
    for (int s = 0; s < 400000; s++) {
        for (int i = 0; i < 5; i++)
            for (int j = i + 1; j < 5; j++) {
                double d[3], q = 0;
                for (int k = 0; k < 3; k++) d[k] = p[i][k] - p[j][k], q += d[k] * d[k];
                double g = 0.001 / (q * sqrt(q));
                for (int k = 0; k < 3; k++) v[i][k] -= d[k] * m[j] * g, v[j][k] += d[k] * m[i] * g;
            }
        for (int i = 0; i < 5; i++)
            for (int k = 0; k < 3; k++) p[i][k] += 0.001 * v[i][k];
    }
    return (u64)(p[1][0] * 1000);
}

static u64 text(void)
{
    static char b[1 << 16];
    u64 n = 0;
    for (u32 r = 0; r < 300; r++) {
        char *p = b;
        for (u32 i = 0; i < 400; i++) p += snprintf(p, 64, "line %u value %x\n", i, i * r);
        for (char *q = b; (q = strchr(q, '\n')); q++) n += strlen(q) & 7;
    }
    return n;
}

int main(void)
{
    static const struct { const char *name; u64 (*f)(void); } t[] = {{"calls", calls}, {"sieve", sieve}, {"hash", hash}, {"sort", sorting}, {"trees", trees}, {"matrix", matrix}, {"bodies", bodies}, {"text", text}};
    for (u32 i = 0; i < sizeof t / sizeof *t; i++) {
        double best = 1e9;
        u64 r = 0;
        for (int k = 0; k < 3; k++) {
            struct timespec a, b;
            timespec_get(&a, TIME_UTC);
            r = t[i].f();
            timespec_get(&b, TIME_UTC);
            double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
            if (ms < best) best = ms;
        }
        printf("%-8s %9.2f ms  %llx\n", t[i].name, best, (unsigned long long)r);
    }
}
