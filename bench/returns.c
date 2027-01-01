#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef unsigned char u8;
typedef unsigned u32;
typedef unsigned long long u64;

enum { TABLE, PAIRED, CHECKED, MODES };
static const char *const names[] = {"table jump", "call/ret", "call/ret + limit"};

static u8 *out;
static u8 *base;
static void b(int n, ...)
{
    va_list a;
    va_start(a, n);
    while (n--) *out++ = (u8)va_arg(a, int);
    va_end(a);
}
static void d(u32 v) { memcpy(out, &v, 4), out += 4; }
static void q(u64 v) { memcpy(out, &v, 8), out += 8; }

static u32 *table;
static u32 next_guest = 0x1000;

static void guest_call(int mode, u8 *target, u8 **fix)
{
    u32 ret = next_guest += 4;
    if (mode == CHECKED) b(4, 0x49, 0x3B, 0x67, 0x10), b(2, 0x0F, 0x82), d(0x10000);
    b(3, 0x49, 0xC7, 0x07), d(ret);
    if (mode == TABLE) b(1, 0xE9);
    else b(1, 0x68), d(ret), b(1, 0xE8);
    *fix = out;
    d((u32)(target - out - 4));
    if (mode != TABLE) b(4, 0x48, 0x8D, 0x64, 0x24), b(1, 8);
    table[ret] = (u32)((out - base) / 8);
    if (mode == TABLE) {
        u64 at = (u64)(out - base);
        while (at & 7) b(1, 0x90), at++;
        table[ret] = (u32)(at / 8);
    }
}

static void guest_ret(int mode)
{
    b(3, 0x49, 0x8B, 0x07);
    if (mode != TABLE) b(5, 0x48, 0x3B, 0x44, 0x24, 8), b(2, 0x75, 1), b(1, 0xC3);
    b(2, 0x48, 0xBA), q((u64)table);
    b(4, 0x48, 0x63, 0x0C, 0x82);
    b(2, 0x48, 0xBA), q((u64)base);
    b(4, 0x48, 0x8D, 0x0C, 0xCA);
    b(2, 0xFF, 0xE1);
}

static u64 (*build(int mode, int random))(u64 n, u64 *state)
{
    u8 *f, *fix, *enter = out;
    b(1, 0x53), b(1, 0x55), b(1, 0x56), b(1, 0x57), b(2, 0x41, 0x56), b(2, 0x41, 0x57);
    b(3, 0x49, 0x89, 0xD7), b(3, 0x48, 0x89, 0xCB);
    b(3, 0x4D, 0x8D, 0xB7), d(0x100000);
    u8 *patch;
    guest_call(mode, out, &patch);
    b(3, 0x48, 0x89, 0xD8), b(2, 0x41, 0x5F), b(2, 0x41, 0x5E), b(1, 0x5F), b(1, 0x5E), b(1, 0x5D), b(1, 0x5B), b(1, 0xC3);
    while ((u64)out & 31) b(1, 0x90);
    f = out;
    *(u32 *)patch = (u32)(f - patch - 4);
    b(4, 0x49, 0x83, 0xEE, 32);
    b(3, 0x49, 0x8B, 0x07), b(3, 0x49, 0x89, 0x06), b(4, 0x49, 0x89, 0x6E, 8), b(4, 0x49, 0x89, 0x76, 16);
    b(3, 0x48, 0x89, 0xDD), b(4, 0x48, 0x83, 0xFB, 2), b(2, 0x0F, 0x8C);
    u8 *done = out;
    d(0);
    if (random) {
        b(4, 0x49, 0x69, 0x47, 8), d(1103515245), b(2, 0x48, 5), d(12345), b(4, 0x49, 0x89, 0x47, 8);
        b(4, 0x48, 0xC1, 0xE8, 16), b(2, 0xA8, 1), b(2, 0x0F, 0x84);
        u8 *other = out;
        d(0);
        b(4, 0x48, 0x8D, 0x5D, 0xFF), guest_call(mode, f, &fix);
        b(3, 0x48, 0x89, 0xDE), b(4, 0x48, 0x8D, 0x5D, 0xFE), guest_call(mode, f, &fix);
        b(1, 0xE9);
        u8 *join = out;
        d(0);
        *(u32 *)other = (u32)(out - other - 4);
        b(4, 0x48, 0x8D, 0x5D, 0xFE), guest_call(mode, f, &fix);
        b(3, 0x48, 0x89, 0xDE), b(4, 0x48, 0x8D, 0x5D, 0xFF), guest_call(mode, f, &fix);
        *(u32 *)join = (u32)(out - join - 4);
    } else {
        b(4, 0x48, 0x8D, 0x5D, 0xFF), guest_call(mode, f, &fix);
        b(3, 0x48, 0x89, 0xDE), b(4, 0x48, 0x8D, 0x5D, 0xFE), guest_call(mode, f, &fix);
    }
    b(3, 0x48, 1, 0xF3);
    *(u32 *)done = (u32)(out - done - 4);
    b(3, 0x49, 0x8B, 0x06), b(3, 0x49, 0x89, 0x07), b(4, 0x49, 0x8B, 0x6E, 8), b(4, 0x49, 0x8B, 0x76, 16), b(4, 0x49, 0x83, 0xC6, 32);
    guest_ret(mode);
    while ((u64)out & 31) b(1, 0x90);
    return (void *)enter;
}

static int order(const void *a, const void *b) { return (*(double *)a > *(double *)b) - (*(double *)a < *(double *)b); }

int main(void)
{
    enum { LAYOUTS = 12, ROUNDS = 25 };
    base = out = VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    table = calloc(1 << 20, 4);
    u64 *state = calloc(1, 0x200000);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (int random = 0; random < 2; random++) {
        u64 (*f[MODES][LAYOUTS])(u64, u64 *);
        for (int l = 0; l < LAYOUTS; l++)
            for (int m = 0; m < MODES; m++) {
                for (int pad = l * 24 + 16; pad--;) b(1, 0x90);
                f[m][l] = build(m, random);
            }
        for (int core = 0; core < 2; core++) {
            SetThreadAffinityMask(GetCurrentThread(), core ? 4 : 1);
            for (ULONGLONG end = GetTickCount64() + 300; GetTickCount64() < end;) state[1] = 42, f[0][0](20, state);
            double best[MODES][LAYOUTS];
            for (int m = 0; m < MODES; m++)
                for (int l = 0; l < LAYOUTS; l++) best[m][l] = 1e18;
            for (int k = 0; k < ROUNDS; k++)
                for (int l = 0; l < LAYOUTS; l++)
                    for (int m = 0; m < MODES; m++) {
                        unsigned a;
                        state[1] = 42;
                        u64 t = __rdtscp(&a);
                        f[m][l](22, state);
                        double v = (double)(__rdtscp(&a) - t) / 57313;
                        if (v < best[m][l]) best[m][l] = v;
                    }
            for (int m = 0; m < MODES; m++) {
                qsort(best[m], LAYOUTS, sizeof(double), order);
                printf("%s %-12s %-17s median %6.2f  (%.2f to %.2f) tsc ticks per call\n", core ? "Skymont  " : "Lion Cove", random ? "random sites" : "fixed sites", names[m], best[m][LAYOUTS / 2], best[m][0], best[m][LAYOUTS - 1]);
            }
        }
    }
}
