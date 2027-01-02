#pragma once
#include "base.h"

typedef union {
    u8 b[16];
    u16 h[8];
    u32 s[4];
    u64 d[2];
    i8 sb[16];
    i16 sh[8];
    i32 ss[4];
    i64 sd[2];
    float f[4];
    double g[2];
    __m128i m;
} V;

enum { FN = 8, FZ = 4, FC = 2, FV = 1 };

typedef struct Cpu {
    u64 x[32];
    u64 pc;
    u32 nzcv, fpcr, fpsr, stop;
    u64 tpidr, tpidrro;
    u64 ex_addr, ex_val[2], fault, arg0, arg1;
    u32 flags0, irq;
    bool interrupted;
    V v[32];
    V k[60];
    void *host_sp, *host_limit, *host_at;
    u64 link, address_mask;
    u32 mxcsr, host_mxcsr, epoch;
} Cpu;

enum { STOP_NONE, STOP_SVC, STOP_BRK, STOP_UNDEF };

u32 cpu_step(Cpu *c);
bool simd_step(Cpu *c, u32 i);
u64 bitmask_imm(u32 n, u32 immr, u32 imms, u32 width);
extern u64 tick_scale;
u64 mach_time(void);
u64 mach_ticks(void);
u64 boot_time(void);

static inline u64 ticks_ns(u64 t) { return t > ~0ull / 125 - 1 ? ~0ull : (t * 125 + 2) / 3 + 1; }
static inline u64 ns_ticks(u64 ns) { return ns > ~0ull / 3 ? ~0ull : ns * 3 / 125; }

static inline u64 zr(const Cpu *c, u32 r) { return r == 31 ? 0 : c->x[r]; }
static inline void set_zr(Cpu *c, u32 r, u64 v) { if (r != 31) c->x[r] = v; }
static inline i64 sext(u64 v, u32 bits) { return (i64)(v << (64 - bits)) >> (64 - bits); }

static inline void set_fpcr(Cpu *c, u32 v)
{
    c->fpcr = v;
    c->mxcsr = 0x1F00 | (v >> 22 & 1) << 14 | (v >> 23 & 1) << 13 | (v >> 24 & 1) * 0x8040;
}

static inline bool cond_holds(u32 f, u32 cond)
{
    bool r;
    switch (cond >> 1) {
    case 0: r = f & FZ; break;
    case 1: r = f & FC; break;
    case 2: r = f & FN; break;
    case 3: r = f & FV; break;
    case 4: r = (f & FC) && !(f & FZ); break;
    case 5: r = !(f & FN) == !(f & FV); break;
    case 6: r = !(f & FZ) && !(f & FN) == !(f & FV); break;
    default: return true;
    }
    return r ^ (cond & 1);
}
