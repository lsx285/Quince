#include <arm_neon.h>
#include <stdio.h>
#include <time.h>

enum { N = 2000000 };

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static uint64_t exclusive(void)
{
    static uint64_t v;
    for (int i = 0; i < N; i++) {
        uint64_t old;
        uint32_t lost;
        __asm__ volatile("1: ldxr %0, [%2]\n add %0, %0, #1\n stxr %w1, %0, [%2]\n cbnz %w1, 1b" : "=&r"(old), "=&r"(lost) : "r"(&v) : "memory");
    }
    return v;
}

static uint64_t pairs(void)
{
    static _Alignas(16) uint64_t v[2];
    register uint64_t a __asm__("x0") = 0, b __asm__("x1") = 0, c __asm__("x2"), d __asm__("x3");
    for (int i = 0; i < N; i++) {
        c = a + 1, d = b + 2;
        __asm__ volatile("caspal x0, x1, x2, x3, [%4]" : "+r"(a), "+r"(b) : "r"(c), "r"(d), "r"(v) : "memory");
        a = c, b = d;
    }
    return v[0] + v[1];
}

static uint64_t ticks(void)
{
    uint64_t sum = 0, t;
    for (int i = 0; i < N; i++) {
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
        sum ^= t;
    }
    return sum;
}

static uint64_t halves(void)
{
    static float16_t in[64];
    float32x4_t sum = vdupq_n_f32(0);
    for (int i = 0; i < N; i++) {
        float16x8_t h = vld1q_f16(in + i % 7 * 8);
        sum = vaddq_f32(sum, vaddq_f32(vcvt_f32_f16(vget_low_f16(h)), vcvt_high_f32_f16(h)));
        vst1_f16(in + i % 7 * 8, vcvt_f16_f32(sum));
    }
    return (uint64_t)vaddvq_f32(sum);
}

static uint64_t narrow(void)
{
    static int16_t in[64];
    static uint8_t out[128];
    for (int i = 0; i < N; i++) {
        int16x8_t a = vqrdmulhq_s16(vld1q_s16(in + i % 7 * 8), vdupq_n_s16(0x1234));
        uint8x16_t n = vqmovun_high_s16(vqmovun_s16(a), a);
        vst1q_u8(out + i % 7 * 16, vqaddq_u8(n, vld1q_u8(out + i % 7 * 16)));
    }
    return out[0];
}

int main(void)
{
    static const struct { const char *name; uint64_t (*run)(void); } k[] = {{"ldxr/stxr", exclusive}, {"casp", pairs}, {"cntvct", ticks}, {"fcvtl/fcvtn", halves}, {"sqrdmulh/sqxtun/uqadd", narrow}};
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
        uint64_t best = ~0ull;
        volatile uint64_t sink;
        for (int r = 0; r < 6; r++) {
            uint64_t t = now();
            sink = k[i].run();
            t = now() - t;
            if (t < best) best = t;
        }
        (void)sink;
        printf("%-22s %.2f ns\n", k[i].name, (double)best / N);
    }
}
