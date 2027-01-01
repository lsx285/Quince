#pragma once
#include <stdint.h>
#include <string.h>

typedef struct {
    uint64_t x[32];
    uint64_t nzcv, fpsr;
    uint64_t v[32][2];
} Regs;

enum { PER_PATTERN = 3000, MEM_SIZE = 4096, MEM_BASE = 2048 };

static uint64_t rng;

static uint64_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng * 0x2545F4914F6CDD1Dull;
}

enum { GPR, SPN, SPD, MEM, VEC, SPND };

typedef struct {
    uint32_t mask, value;
    uint8_t kind;
    const char *name;
} Pattern;

static const Pattern patterns[] = {
    {0x1F000000, 0x11000000, SPND, "add/sub imm"}, {0x1F800000, 0x12000000, SPD, "logical imm"}, {0x1F800000, 0x12800000, GPR, "mov wide"},
    {0x1F800000, 0x13000000, GPR, "bitfield"}, {0x7FA00000, 0x13800000, GPR, "extr"}, {0x1F000000, 0x0A000000, GPR, "logical reg"},
    {0x1F200000, 0x0B000000, GPR, "add/sub reg"}, {0x1FE00000, 0x0B200000, SPND, "add/sub ext"}, {0x1FE0FC00, 0x1A000000, GPR, "adc/sbc"},
    {0x3FE00410, 0x3A400000, GPR, "ccmp"}, {0x3FE00800, 0x1A800000, GPR, "csel"}, {0x7FFFC000, 0x5AC00000, GPR, "1-source"},
    {0x7FE0F000, 0x1AC00000, GPR, "div"}, {0x7FE0F000, 0x1AC02000, GPR, "shift var"}, {0x7FE0E000, 0x1AC04000, GPR, "crc32"},
    {0x1F000000, 0x1B000000, GPR, "mul"}, {0xFFE07C10, 0xBA000400, GPR, "rmif"}, {0xFFFFBC1F, 0x3A00080D, GPR, "setf"},
    {0xFFFFFF1F, 0xD500401F, GPR, "flag ops"},
    {0xFFA0FC00, 0x08207C00, MEM, "casp"}, {0x3FE07C00, 0x08A07C00, MEM, "cas"}, {0x3FFFFC00, 0x08DFFC00, MEM, "ldar"}, {0x3FFFFC00, 0x089FFC00, MEM, "stlr"},
    {0x3F208C00, 0x38200000, MEM, "ldadd.."}, {0x3F20FC00, 0x38208000, MEM, "swp"}, {0x3F3FFC00, 0x38BFC000, MEM, "ldapr"}, {0x3F200C00, 0x19000000, MEM, "ldapur"},
    {0x3F200000, 0x38000000, MEM, "ldst imm9"}, {0x3F200C00, 0x38200800, MEM, "ldst reg"}, {0x3FC00000, 0x39400000, MEM, "ldr uimm"}, {0x3F000000, 0x39000000, MEM, "ldst uimm"},
    {0x3E000000, 0x28000000, MEM, "ldp/stp"}, {0x3F200000, 0x3C000000, MEM, "v ldst imm9"}, {0x3F200C00, 0x3C200800, MEM, "v ldst reg"}, {0x3F000000, 0x3D000000, MEM, "v ldst uimm"},
    {0x3E000000, 0x2C000000, MEM, "v ldp/stp"}, {0xBFBF0000, 0x0C000000, MEM, "ld1-4"}, {0xBFA00000, 0x0C800000, MEM, "ld1-4 post"}, {0xBF9F0000, 0x0D000000, MEM, "ld1-4 lane"},
    {0xBF800000, 0x0D800000, MEM, "ld1-4 lane post"},
    {0x9F200400, 0x0E200400, VEC, "three same"}, {0xDF200400, 0x5E200400, VEC, "s three same"}, {0x9F60C400, 0x0E400400, VEC, "three same fp16"}, {0xDF60C400, 0x5E400400, VEC, "s three same fp16"},
    {0x9F3E0C00, 0x0E200800, VEC, "two misc"}, {0xDF3E0C00, 0x5E200800, VEC, "s two misc"}, {0x9F7E0C00, 0x0E780800, VEC, "two misc fp16"}, {0xDF7E0C00, 0x5E780800, VEC, "s two misc fp16"},
    {0x9F3E0C00, 0x0E300800, VEC, "across"}, {0xDF3E0C00, 0x5E300800, VEC, "s pair"}, {0x9F200C00, 0x0E200000, VEC, "three diff"}, {0xDF200C00, 0x5E200000, VEC, "s three diff"},
    {0x9F208400, 0x0E008400, VEC, "three extra"}, {0xDF208400, 0x5E008400, VEC, "s three extra"}, {0x9FE08400, 0x0E000400, VEC, "copy"}, {0xFFE0FC00, 0x5E000400, VEC, "s dup"},
    {0xBFE08C00, 0x0E000000, VEC, "tbl"}, {0xBF208C00, 0x0E000800, VEC, "zip/uzp/trn"}, {0xBFE08400, 0x2E000000, VEC, "ext"}, {0x9FF80400, 0x0F000400, VEC, "mod imm"},
    {0x9F800400, 0x0F000400, VEC, "shift imm"}, {0xDF800400, 0x5F000400, VEC, "s shift imm"}, {0x9F000400, 0x0F000000, VEC, "by element"}, {0xDF000400, 0x5F000000, VEC, "s by element"},
    {0xFFFFCC00, 0x4E284800, VEC, "aes"}, {0xFFE08C00, 0x5E000000, VEC, "sha 3"}, {0xFFFFCC00, 0x5E280800, VEC, "sha 2"}, {0xFF800000, 0xCE000000, VEC, "eor3.."}, {0xFFE00000, 0xCE800000, VEC, "xar"},
    {0xFFFFF000, 0xCEC08000, VEC, "sha512su0"},
    {0x7F20FC00, 0x1E200000, VEC, "fp int"}, {0x7F200000, 0x1E000000, VEC, "fp fixed"}, {0xFF207C00, 0x1E204000, VEC, "fp 1-source"}, {0xFF200C00, 0x1E200800, VEC, "fp 2-source"},
    {0xFF20FC07, 0x1E202000, VEC, "fcmp"}, {0xFF200C00, 0x1E200400, VEC, "fccmp"}, {0xFF200C00, 0x1E200C00, VEC, "fcsel"}, {0xFF201FE0, 0x1E201000, VEC, "fmov imm"}, {0xFF000000, 0x1F000000, VEC, "fma"},
};

enum { PATTERNS = sizeof patterns / sizeof *patterns };

static uint32_t fix_reg(uint32_t i, int at, int base)
{
    uint32_t r = i >> at & 31;
    if (r == 18 || r == 28 || r == 30 || r == 29 || (base && r == 1)) r = (r + 5) % 16 + 2;
    return (i & ~(31u << at)) | r << at;
}

static uint32_t make_insn(const Pattern *p)
{
    uint32_t i = ((uint32_t)rnd() & ~p->mask) | p->value;
    if (p->kind == MEM) {
        i = (i & ~(31u << 5)) | 1u << 5;
        if (!(p->mask >> 16 & 31)) i = fix_reg(i, 16, 1);
        if (!(i >> 26 & 1)) {
            i = fix_reg(i, 0, 1);
            if ((i & 0x3A000000) == 0x28000000) {
                i = fix_reg(i, 10, 1);
                if ((i >> 10 & 31) == (i & 31)) i = (i & ~31u) | 31;
            }
        }
        if (p->value == 0x08207C00) i = (i & ~(1u << 16 | 1u)) | 1u << 17 | 1u << 1;
    } else if (p->kind != VEC || (i & 0x7F000000) == 0x1E000000 || (i & 0x9FE08400) == 0x0E000400) {
        i = fix_reg(fix_reg(fix_reg(i, 0, 0), 5, 0), 16, 0);
        if (p->kind == GPR && p->value == 0x1B000000) i = fix_reg(i, 10, 0);
    }
    if (p->kind == SPND && (i >> 5 & 31) == 31) i ^= 1u << 9;
    if ((p->kind == SPD || p->kind == SPND) && (i & 31) == 31) i ^= 1u << 4;
    return (i & p->mask) == p->value ? i : p->value | 1u << 5;
}

static uint64_t int_value(void)
{
    static const uint64_t special[] = {0, 1, ~0ull, 0x7FFFFFFF, 0x80000000, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0xFFFFFFFF, 0x100000000, 31, 64};
    uint64_t r = rnd();
    return r % 4 == 0 ? special[(r >> 8) % (sizeof special / 8)] : r % 4 == 1 ? r >> (r >> 2 & 63) : rnd();
}

static uint64_t fp_lanes(void)
{
    static const uint64_t d[] = {0, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000001, 0x7FF0000000000001, 1, 0x3FF0000000000000, 0xBFF8000000000000, 0x43E0000000000000, 0x4004000000000000, 0x000FFFFFFFFFFFFF};
    static const uint32_t s[] = {0, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00001, 0x7F800001, 1, 0x3F800000, 0xBFC00000, 0x4F000000, 0x40200000, 0x007FFFFF};
    static const uint16_t h[] = {0, 0x8000, 0x7C00, 0xFC00, 0x7E01, 0x7C01, 1, 0x3C00, 0xBE00, 0x7BFF, 0x4100, 0x03FF};
    uint64_t r = rnd(), v = 0;
    switch (r & 7) {
    case 0: return d[(r >> 8) % 12];
    case 1: return (uint64_t)s[(r >> 8) % 12] << 32 | s[(r >> 16) % 12];
    case 2: for (int k = 0; k < 4; k++) v = v << 16 | h[(r >> (8 + k * 8) & 255) % 12]; return v;
    case 3: { double f = (double)(int64_t)(rnd() >> (r >> 8 & 63)) / (double)(1ull << (r >> 16 & 31)); memcpy(&v, &f, 8); return v; }
    case 4: { float f[2] = {(float)(int32_t)rnd() / 65536.0f, (float)(int16_t)rnd() / 8.0f}; memcpy(&v, f, 8); return v; }
    default: return rnd();
    }
}

static void make_state(const Pattern *p, Regs *r, uint8_t *mem)
{
    for (int k = 0; k < 32; k++) {
        r->x[k] = int_value();
        r->v[k][0] = p->kind == VEC ? fp_lanes() : rnd();
        r->v[k][1] = p->kind == VEC ? fp_lanes() : rnd();
    }
    r->nzcv = rnd() & 15;
    r->fpsr = 0;
    for (int k = 0; k < MEM_SIZE / 8; k++) {
        uint64_t v = rnd();
        memcpy(mem + k * 8, &v, 8);
    }
}

static uint32_t memory_offset_fix(uint32_t i, Regs *r)
{
    if ((i & 0x3B000000) == 0x39000000) i &= ~(0xFF0u << 10);
    if ((i & 0x3B200C00) == 0x38200800) r->x[i >> 16 & 31] &= 15;
    return i;
}
