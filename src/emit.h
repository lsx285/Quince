#pragma once
#include "jit.h"

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };
enum { ADD, OR, ADC, SBB, AND, SUB, XOR, CMP };
enum { ROL, ROR, SHL = 4, SHR, SAR = 7 };
enum { B8 = 1 << 24 };

typedef struct {
    i8 base, index;
    u8 scale;
    i32 disp;
} M;

#define R(r) ((M){-1, (i8)(r), 0, 0})
#define AT(b, d) ((M){(i8)(b), -1, 0, (i32)(d)})
#define ATX(b, x, s, d) ((M){(i8)(b), (i8)(x), (s), (i32)(d)})
#define ST(f) AT(R15, (i32)offsetof(Cpu, f) - 128)

static u8 *p;
static bool hit;
static u32 fl;

static inline void e8(u32 v) { *p++ = (u8)v; }
static inline void e32(u32 v) { memcpy(p, &v, 4), p += 4; }
static inline void e64(u64 v) { memcpy(p, &v, 8), p += 8; }

static inline void clobber(void) { hit |= fl != 0; }

static inline void operand(u32 reg, M m)
{
    u32 r = (reg & 7) << 3;
    if (m.base < 0) {
        e8(0xC0 | r | (m.index & 7));
        return;
    }
    u32 b = m.base & 7, mod = !m.disp && b != 5 ? 0 : m.disp == (i8)m.disp ? 0x40 : 0x80;
    if (m.index >= 0) e8(mod | r | 4), e8(m.scale << 6 | (m.index & 7) << 3 | b);
    else if (b == 4) e8(mod | r | 4), e8(0x24);
    else e8(mod | r | b);
    if (mod == 0x40) e8((u32)m.disp);
    else if (mod) e32((u32)m.disp);
}

static inline void ins(u32 pfx, bool w, u32 op, u32 reg, M m)
{
    if (pfx) e8(pfx);
    u32 rex = (u32)w << 3 | (reg >> 3) << 2 | (m.base >= 0 ? (m.index >= 0 ? (u32)m.index >> 3 << 1 : 0) | (u32)m.base >> 3 : (u32)m.index >> 3);
    if (rex || (op & B8 && (reg > 3 || (m.base < 0 && m.index > 3)))) e8(0x40 | rex);
    if (op & 0xFF0000) e8(op >> 16);
    if (op & 0xFFFF00) e8(op >> 8);
    e8(op);
    operand(reg, m);
}

static inline void vex(u32 pp, u32 map, bool w, u32 l, u32 op, u32 reg, u32 v, M m)
{
    u32 x = m.base >= 0 && m.index >= 0 ? (u32)m.index >> 3 : 0, b = m.base >= 0 ? (u32)m.base >> 3 : (u32)m.index >> 3;
    if (!x && !b && !w && map == 1) e8(0xC5), e8((~reg & 8) << 4 | (~v & 15) << 3 | l << 2 | pp);
    else e8(0xC4), e8((~reg & 8) << 4 | (x ^ 1) << 6 | (b ^ 1) << 5 | map), e8((u32)w << 7 | (~v & 15) << 3 | l << 2 | pp);
    e8(op);
    operand(reg, m);
}

static inline void mov(bool w, u32 d, M s)
{
    if (s.base < 0 && s.index == (i8)d && w) return;
    ins(0, w, 0x8B, d, s);
}

static inline void store(bool w, M d, u32 s) { ins(0, w, 0x89, s, d); }
static inline void lea(bool w, u32 d, M s) { ins(0, w, 0x8D, d, s); }

static inline void alu(u32 op, bool w, u32 d, M s)
{
    clobber();
    ins(0, w, op << 3 | 3, d, s);
}

static inline void alu_i(u32 op, bool w, M d, i32 imm)
{
    clobber();
    if (imm == (i8)imm) ins(0, w, 0x83, op, d), e8((u32)imm);
    else ins(0, w, 0x81, op, d), e32((u32)imm);
}

static inline void test(bool w, u32 a, M b)
{
    clobber();
    ins(0, w, 0x85, a, b);
}

static inline void test_i(bool w, M a, u32 imm)
{
    clobber();
    if (imm < 128 && a.base < 0) ins(0, false, B8 | 0xF6, 0, a), e8(imm);
    else ins(0, w, 0xF7, 0, a), e32(imm);
}

static inline void shift_i(u32 op, bool w, u32 r, u32 n)
{
    if (!n) return;
    clobber();
    if (n == 1) ins(0, w, 0xD1, op, R(r));
    else ins(0, w, 0xC1, op, R(r)), e8(n);
}

static inline void rorx(bool w, u32 d, M s, u32 n) { vex(3, 3, w, 0, 0xF0, d, 0, s), e8(n); }
static inline void shx(u32 pp, bool w, u32 d, M s, u32 n) { vex(pp, 2, w, 0, 0xF7, d, n, s); }
static inline void cmov(u32 cc, bool w, u32 d, M s) { ins(0, w, 0x0F40 | cc, d, s); }
static inline void setcc(u32 cc, u32 d) { ins(0, false, B8 | 0x0F90 | cc, 0, R(d)); }
static inline void not_(bool w, u32 d) { ins(0, w, 0xF7, 2, R(d)); }

static inline void neg(bool w, u32 d)
{
    clobber();
    ins(0, w, 0xF7, 3, R(d));
}

static inline void imm(u32 d, u64 v)
{
    if (v <= 0xFFFFFFFF) {
        if (d > 7) e8(0x41);
        e8(0xB8 | (d & 7)), e32((u32)v);
    } else if ((i64)v == (i32)v) {
        ins(0, true, 0xC7, 0, R(d)), e32((u32)v);
    } else {
        e8(0x48 | d >> 3), e8(0xB8 | (d & 7)), e64(v);
    }
}

static inline void store_i(bool w, M d, i32 v) { ins(0, w, 0xC7, 0, d), e32((u32)v); }

static inline u8 *jcc(u32 cc)
{
    e8(0x0F), e8(0x80 | cc), e32(0);
    return p;
}

static inline u8 *jmp(void)
{
    e8(0xE9), e32(0);
    return p;
}

static inline u8 *short_jcc(u32 cc)
{
    e8(0x70 | cc), e8(0);
    return p;
}

static inline void pad(u32 n)
{
    while ((((u64)p + n) & 63) > 60) e8(0x90);
}

static inline u8 *short_jmp(void)
{
    e8(0xEB), e8(0);
    return p;
}

static inline void land8(u8 *from) { from[-1] = (u8)(p - from); }
static inline void land8_back(u8 *from, const u8 *to) { from[-1] = (u8)(to - from); }
static inline void patch32(u8 *from, const u8 *to)
{
    i32 d = (i32)(to - from);
    _InterlockedExchange((volatile long *)(from - 4), d);
}
