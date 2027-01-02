#include "emit.h"

static const i8 gmap[32] = {[0] = RBX, [1] = RSI, [2] = RDI, [3] = R8, [8] = RBP, [9] = R9, [19] = R10, [20] = R11, [21] = R12, [29] = R13, [31] = R14};
static const i8 vmap[32] = {[0] = 4, 5, 6, 7, 8, 9, 10, 11, [16] = 12, 13, 14, 15};
static const u8 cond_bits[8] = {FZ, FC, FN, FV, FC | FZ, FN | FV, FN | FV | FZ, 0};

enum { F_SAVED, F_SUB, F_LOGIC, F_FLOAT, F_SWAPPED };
enum { K_ABS1, K_ABS1S, K_SIGN1, K_SIGN1S, K_ABS_D, K_ABS_S, K_SIGN_D, K_SIGN_S, K_LOW_D, K_HIGH_U, K_BOTH_U, K_HIGH_S, K_BOTH_S, K_LOW_F, K_HIGH_F, K_BOTH_F, K_ONES, K_SIXTEEN, K_LOW8, K_LOW16, K_LOW32, K_NIBBLE, K_COUNT, K_REV64, K_REV32, K_REV16, K_REV64H, K_REV32H, K_TABLE, K_BITS, K_HALF_D, K_HALF_S, K_SHL, K_SHR = K_SHL + 8, K_SAR = K_SHR + 8 };
_Static_assert(K_SAR + 8 <= countof(((Cpu *)0)->k));

typedef struct {
    u8 *from, *resume;
    u64 pc;
    enum { X_LINK, X_BACK, X_STEP, X_POLL, X_RESET } kind;
} Tail;

static Block *B;
static u64 pc;
static u32 zero_d, zero_s, ntails, used;
static u64 used_at, last;
static bool crossed;
static Tail tails[EXITS];
static bool open;
static u8 labels[UNIT];
static u8 *at_label[UNIT];

typedef struct {
    u32 d, s;
} Zero;

static Zero arriving[UNIT], assumed[UNIT], lost[UNIT];
static bool again;
u8 *thunks[THUNKS];

static u32 label(u64 at) { return at - B->pc < UNIT * 4 ? labels[(at - B->pc) / 4] : 0; }

static u32 code_at(u64 at) { return rd32((const u8 *)at); }
static i64 offset19(u32 i) { return sext((u64)(i >> 5 & 0x7FFFF) << 2, 21); }
static i64 offset14(u32 i) { return sext((u64)(i >> 5 & 0x3FFF) << 2, 16); }
static i64 offset26(u32 i) { return sext((u64)(i & 0x3FFFFFF) << 2, 28); }

static u32 callee_flags(u64 at)
{
    for (u32 n = 0; n < 8 && at >= B->lo && at < B->hi; n++, at += 4) {
        u32 i = code_at(at);
        if ((i & 0xFF000010) == 0x54000000) return cond_bits[i >> 1 & 7];
        if ((i & 0x1FE00000) == 0x1A800000 || (i & 0x1FE00000) == 0x1A400000 || (i & 0xFF200400) == 0x1E200400) return cond_bits[i >> 13 & 7];
        if ((i & 0x1FE0FC00) == 0x1A000000) return FC;
        if ((i & 0x3F800000) == 0x31000000 || (i & 0x3F000000) == 0x2B000000 || (i & 0x7F800000) == 0x72000000 || (i & 0x7F000000) == 0x6A000000 || (i >> 26 & 7) == 5) return 0;
    }
    return 0;
}

static u32 flags_used(u64 at, u32 depth, bool direct)
{
    u32 need = 0;
    for (u32 n = 0; n < 24; n++, at += 4) {
        if (at < B->lo || at >= B->hi) return 15;
        u32 i = code_at(at), cond = cond_bits[i >> 13 & 7];
        if ((i & 0xFF000010) == 0x54000000) {
            need |= cond_bits[i >> 1 & 7];
            return !depth ? 15 : need | flags_used(at + offset19(i), depth - 1, false) | flags_used(at + 4, depth - 1, false);
        }
        if ((i & 0xFC000000) == 0x14000000) {
            if (!depth--) return 15;
            at += offset26(i) - 4;
            continue;
        }
        if ((i & 0x7C000000) == 0x34000000) {
            i64 off = i >> 25 & 1 ? offset14(i) : offset19(i);
            return !depth ? 15 : need | flags_used(at + off, depth - 1, false) | flags_used(at + 4, depth - 1, false);
        }
        if (i == 0xD4200000) return 15;
        if ((i & 0xFC000000) == 0x94000000) return direct ? need | callee_flags(at + offset26(i)) : need;
        if ((i & 0xFFFFF3E0) == 0xD65F03C0 || (i & 0xFFFFF800) == 0xD65F0800) return direct ? 15 : need;
        if ((i & 0xFFFFFC1F) == 0xD65F0000) return 15;
        if ((i & 0xFE000000) == 0xD6000000 || (i & 0xFF000000) == 0xD4000000) return need;
        if ((i & 0x1FE00000) == 0x1A800000 || (i & 0xFF200C00) == 0x1E200C00) need |= cond;
        if ((i & 0x1FE00000) == 0x1A400000 || (i & 0xFF200C00) == 0x1E200400) return need | cond;
        if ((i & 0x1FE0FC00) == 0x1A000000) {
            need |= FC;
            if (i >> 29 & 1) return need;
        }
        if ((i & 0x3F800000) == 0x31000000 || (i & 0x3F000000) == 0x2B000000 || (i & 0x7F800000) == 0x72000000 || (i & 0x7F000000) == 0x6A000000 || (i & 0xFF20FC07) == 0x1E202000) return need;
        if ((i & 0xFFDFFFE0) == 0xD51B4200 || (i & 0xFFF8F01F) == 0xD500401F || ((i & 0x1FE00000) == 0x1A000000 && i >> 10 & 63)) return 15;
    }
    return 15;
}

static u32 need(void)
{
    if (used_at != pc) used = flags_used(pc + 4, 3, true), used_at = pc;
    crossed = false;
    return used;
}

static void pext(u32 d, u32 s, u32 mask) { vex(2, 2, false, 0, 0xF5, d, s, R(mask)); }
static void pdep(u32 d, u32 s, u32 mask) { vex(3, 2, false, 0, 0xF5, d, s, R(mask)); }

static void save_flags(bool keep)
{
    if (fl == F_SAVED) return;
    if (fl <= F_LOGIC) {
        if (fl == F_SUB) e8(0xF5);
        e8(0x9F);
        setcc(CC_O, RAX);
        if (keep && fl == F_SUB) e8(0xF5);
        imm(RCX, 0xC101);
        pext(RAX, RAX, RCX);
    } else {
        e8(0x9F);
        imm(RCX, 0x4500);
        pext(RAX, RAX, RCX);
        imm(RCX, 0x1C);
        pdep(RCX, RAX, RCX);
        imm(RAX, fl == F_FLOAT ? 0x30060082 : 0x30060028);
        shx(3, false, RAX, R(RAX), RCX);
        imm(RCX, 15);
        pext(RAX, RAX, RCX);
    }
    store(false, ST(nzcv), RAX);
    if (!keep) fl = F_SAVED;
}

static void load_flags(void)
{
    mov(false, RAX, ST(nzcv));
    imm(RCX, 0xC101);
    pdep(RAX, RAX, RCX);
    e8(0x04), e8(127);
    e8(0x9E), e8(0xF5);
    fl = F_SUB;
}

enum { ALONE, AND_ORDERED, OR_UNORDERED };

static u32 cc_for(u32 cond, u32 *extra)
{
    static const u8 plain[14] = {CC_E, CC_NE, CC_AE, CC_B, CC_S, CC_NS, CC_O, CC_NO, CC_A, CC_BE, CC_GE, CC_L, CC_G, CC_LE};
    static const i8 direct[14] = {CC_E, CC_NE, -1, -1, -1, -1, CC_P, CC_NP, -1, -1, CC_AE, CC_B, CC_A, CC_BE};
    static const i8 swapped[14] = {CC_E, CC_NE, CC_BE, CC_A, CC_A, CC_BE, CC_P, CC_NP, CC_B, CC_AE, -1, -1, -1, -1};
    *extra = ALONE;
    if (fl >= F_FLOAT) {
        i32 cc = (fl == F_FLOAT ? direct : swapped)[cond];
        if (cc >= 0) {
            if (cond < 2) *extra = cond ? OR_UNORDERED : AND_ORDERED;
            return (u32)cc;
        }
        save_flags(false);
    }
    if (fl == F_SAVED) load_flags();
    if (fl == F_LOGIC && cond_bits[cond >> 1] & FC) e8(0xF9), fl = F_SUB;
    return plain[cond];
}

static void in(bool w, u32 d, M s)
{
    if (s.base >= 0 || s.index != (i8)d) mov(w, d, s);
}

static u32 g(u32 n, u32 t, bool w)
{
    if (n == 31) {
        imm(t, 0);
        return t;
    }
    if (gmap[n]) return (u32)gmap[n];
    mov(w, t, ST(x[n]));
    return t;
}

static u32 gs(u32 n, u32 t, bool w) { return n == 31 ? R14 : g(n, t, w); }

static M gm(u32 n, u32 t)
{
    if (n == 31) {
        imm(t, 0);
        return R(t);
    }
    return gmap[n] ? R(gmap[n]) : ST(x[n]);
}

static u32 dst(u32 n) { return n != 31 && gmap[n] ? (u32)gmap[n] : RAX; }
static u32 dst_sp(u32 n) { return gmap[n] ? (u32)gmap[n] : RAX; }

static void fin_sp(u32 n, u32 r)
{
    if (gmap[n]) mov(true, (u32)gmap[n], R(r));
    else store(true, ST(x[n]), r);
}

static void fin(u32 n, u32 r)
{
    if (n != 31) fin_sp(n, r);
}

static void tail(u8 *from, u64 to, u32 kind)
{
    tails[ntails++] = (Tail){from, p, to, kind};
}

static void sync_flags(u64 to, bool keep)
{
    if (fl != F_SAVED && flags_used(to, 2, !crossed)) save_flags(keep);
}

static void call_thunk(u32 k)
{
    e8(0xE8);
    e32((u32)(thunks[k] - p - 4));
}

static void table_load(void)
{
    imm(RCX, CODE_BASE);
    ins(0, true, 0x63, RDX, ATX(RCX, RAX, 0, 0));
    lea(true, RCX, ATX(RCX, RDX, 0, 0));
}

static void table_jump(void)
{
    table_load();
    ins(0, false, 0xFF, 4, R(RCX));
}

static void entry(u32 k, bool falls)
{
    Zero z = arriving[k];
    if (falls) z.d &= zero_d, z.s &= zero_s;
    zero_d = k && (falls || z.d != ~0u) ? z.d & ~lost[k].d : 0;
    zero_s = zero_d & z.s & ~lost[k].s;
    assumed[k] = (Zero){zero_d, zero_s};
    at_label[k] = p;
    fl = F_SAVED;
}

static void edge(u32 k, u64 to)
{
    if (to > pc) {
        arriving[k].d &= zero_d;
        arriving[k].s &= zero_s;
        return;
    }
    Zero gone = {assumed[k].d & ~zero_d, assumed[k].s & ~zero_s};
    again |= gone.d | gone.s;
    lost[k].d |= gone.d;
    lost[k].s |= gone.s;
}

static void fallback(void)
{
    save_flags(false);
    imm(RAX, pc);
    call_thunk(T_STEP);
    for (u32 n = 0, rd = code_at(pc) & 31, t2 = code_at(pc) >> 10 & 31; n < 4; n++) {
        u32 gone = BIT32((rd + n) & 31) | BIT32(t2);
        zero_d &= ~gone;
        zero_s &= ~gone;
    }
}

static void arith(u32 op, bool w, u32 rd, u32 a, M b)
{
    u32 t = dst(rd);
    if (b.base < 0 && b.index == (i8)t && a != t) t = RAX;
    in(w, t, R(a));
    alu(op, w, t, b);
    fin(rd, t);
}

static void add_const(bool w, u32 rd, u32 a, i64 v, bool sp)
{
    u32 t = sp ? dst_sp(rd) : dst(rd);
    if (v == (i32)v) {
        if (v || !w) lea(w, t, AT(a, v));
        else mov(true, t, R(a));
    } else {
        imm(RDX, (u64)v);
        lea(w, t, ATX(a, RDX, 0, 0));
    }
    if (sp) fin_sp(rd, t);
    else fin(rd, t);
}

static void mask_bits(bool w, u32 d, u32 s, u32 len)
{
    if (len == 8) ins(0, false, 0x0FB6 | B8, d, R(s));
    else if (len == 16) ins(0, false, 0x0FB7, d, R(s));
    else if (len == 32) mov(false, d, R(s));
    else if (len < 32) {
        if (d != s) mov(false, d, R(s));
        alu_i(AND, false, R(d), (i32)((1u << len) - 1));
    } else {
        mov(true, d, R(s));
        if (len < 64) shift_i(SHL, w, d, 64 - len), shift_i(SHR, w, d, 64 - len);
    }
}

static bool bitfield(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, r = i >> 16 & 63, s = i >> 10 & 63, op = i >> 29 & 3, w = i >> 31, bits = w ? 64 : 32;
    if (op == 3 || (!w && (r | s) > 31)) return false;
    u32 len = s >= r ? s - r + 1 : s + 1, at = s >= r ? 0 : bits - r, from = s >= r ? r : 0;
    if (op == 1) {
        if (rd == 31) return true;
        u32 v = g(rn, RCX, w);
        if (len == bits) return fin(rd, v), true;
        u64 mask = (1ull << len) - 1;
        if (from) shx(3, w, RCX, R(v), (imm(RDX, from), RDX)), v = RCX;
        mask_bits(w, RCX, v, len);
        if (at) shift_i(SHL, w, RCX, at);
        u64 hole = ~(mask << at);
        if (!w) hole = (u32)hole;
        mov(w, RAX, gm(rd, RAX));
        if (w ? (i64)hole == (i32)hole : true) alu_i(AND, w, R(RAX), (i32)hole);
        else imm(RDX, hole), alu(AND, w, RAX, R(RDX));
        alu(OR, w, RAX, R(RCX));
        fin(rd, RAX);
        return true;
    }
    u32 t = dst(rd), v = g(rn, RAX, w);
    if (op == 0) {
        if (!from && !at && len == 32 && w) ins(0, true, 0x63, t, R(v));
        else if (!from && !at && len == 16) ins(0, w, 0x0FBF, t, R(v));
        else if (!from && !at && len == 8) ins(0, w, 0x0FBE | B8, t, R(v));
        else {
            mov(true, t, R(v));
            u32 up = bits - from - len;
            shift_i(SHL, w, t, at ? bits - len : up);
            shift_i(SAR, w, t, bits - len - at);
            if (!w && !up && !from) mov(false, t, R(t));
        }
    } else if (at) {
        if (at + len == bits) {
            in(w, t, R(v));
            shift_i(SHL, w, t, at);
        } else {
            mask_bits(w, t, v, len);
            shift_i(SHL, w, t, at);
        }
    } else if (from) {
        in(w, t, R(v));
        shift_i(SHR, w, t, from);
        if (from + len < bits) mask_bits(w, t, t, len);
    } else {
        mask_bits(w, t, v, len);
    }
    fin(rd, t);
    return true;
}

static void compare_const(bool w, u32 rd, u32 rn, i32 v)
{
    fl = F_SAVED;
    if (rd == 31) {
        M a = rn == 31 ? R(R14) : gm(rn, RAX);
        if (!v && a.base < 0) test(w, (u32)a.index, a);
        else alu_i(CMP, w, a, v);
    } else {
        u32 t = dst(rd);
        in(w, t, rn == 31 ? R(R14) : gm(rn, RAX));
        alu_i(SUB, w, R(t), v);
        fin(rd, t);
    }
    fl = need() ? F_SUB : F_SAVED;
}

static u32 wide_moves(u32 i, u64 *value)
{
    u32 rd = i & 31, n = 1, w = i >> 31, op = i >> 29 & 3, sh = (i >> 21 & 3) * 16;
    u64 v = (u64)(i >> 5 & 0xFFFF) << sh;
    if (op == 0) v = ~v;
    for (u64 at = pc + 4; at < last && n < 4 && !label(at); at += 4, n++) {
        u32 k = code_at(at);
        if ((k & 0x7F80001F) != (0x72800000 | rd) || k >> 31 != w || (!w && k >> 22 & 1)) break;
        sh = (k >> 21 & 3) * 16;
        v = (v & ~(0xFFFFull << sh)) | (u64)(k >> 5 & 0xFFFF) << sh;
    }
    *value = w ? v : (u32)v;
    return n;
}

static bool dp_imm(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, op = i >> 29 & 3;
    bool w = i >> 31;
    switch (i >> 23 & 7) {
    case 0: case 1: {
        i64 v = sext((i >> 5 & 0x7FFFF) << 2 | (i >> 29 & 3), 21);
        u64 at = w ? (pc & ~0xFFFull) + (u64)(v * 4096) : pc + (u64)v;
        u32 k = pc + 4 < last && !label(pc + 4) ? code_at(pc + 4) : 0;
        if (w && (k & 0xFFC00000) == 0x91000000 && (k & 31) == rd && (k >> 5 & 31) == rd && rd != 31) at += k >> 10 & 0xFFF, pc += 4;
        u32 t = dst(rd);
        imm(t, at);
        fin(rd, t);
        return true;
    }
    case 2: {
        i32 v = (i32)((i >> 10 & 0xFFF) << (i >> 22 & 1 ? 12 : 0));
        bool sub = op & 2;
        if (!(op & 1)) {
            add_const(w, rd, gs(rn, RCX, w), sub ? -v : v, true);
            return true;
        }
        if (!sub && !v) {
            fl = F_SAVED;
            u32 t = dst(rd);
            in(w, t, rn == 31 ? R(R14) : gm(rn, RAX));
            test(w, t, R(t));
            fin(rd, t);
            fl = need() ? F_LOGIC : F_SAVED;
            return true;
        }
        compare_const(w, rd, rn, sub ? v : -v);
        return true;
    }
    case 4: {
        u64 v = bitmask_imm(i >> 22 & 1, i >> 16 & 63, i >> 10 & 63, 64);
        if (!w) v = (u32)v;
        bool fits = w ? (i64)v == (i32)v : true, low = v <= 0x7FFFFFFF;
        if (op == 1 && rn == 31) {
            u32 t = dst_sp(rd);
            imm(t, v);
            fin_sp(rd, t);
            return true;
        }
        if (op == 3) {
            fl = F_SAVED;
            if (rd == 31) {
                if (fits || low) test_i(w && !low, gm(rn, RCX), (u32)v);
                else imm(RAX, v), test(w, RAX, gm(rn, RCX));
            } else {
                u32 t = dst(rd);
                in(w, t, gm(rn, RAX));
                if (fits || low) alu_i(AND, w && !low, R(t), (i32)v);
                else imm(RDX, v), alu(AND, w, t, R(RDX));
                fin(rd, t);
            }
            fl = need() ? F_LOGIC : F_SAVED;
            return true;
        }
        u32 t = dst_sp(rd), s = g(rn, RAX, w);
        if (op == 0 && (v == 0xFF || v == 0xFFFF || v == 0xFFFFFFFF)) {
            mask_bits(w, t, s, v == 0xFF ? 8 : v == 0xFFFF ? 16 : 32);
        } else {
            u32 k = op == 0 ? AND : op == 1 ? OR : XOR;
            bool narrow = op == 0 && low;
            in(w, t, R(s));
            if (fits || narrow) alu_i(k, w && !narrow, R(t), (i32)v);
            else imm(RDX, v), alu(k, w, t, R(RDX));
        }
        fin_sp(rd, t);
        return true;
    }
    case 5: {
        if (op == 1 || (!w && i >> 22 & 1)) return false;
        if (op == 3) {
            u32 sh = (i >> 21 & 3) * 16;
            if (rd == 31) return true;
            u32 v = g(rd, RAX, w);
            imm(RCX, 0xFFFFull << sh);
            vex(0, 2, w, 0, 0xF2, RAX, RCX, R(v));
            clobber();
            imm(RCX, (u64)(i >> 5 & 0xFFFF) << sh);
            lea(w, RAX, ATX(RAX, RCX, 0, 0));
            fin(rd, RAX);
            return true;
        }
        u64 v;
        u32 n = wide_moves(i, &v), t = dst(rd);
        imm(t, v);
        fin(rd, t);
        pc += (n - 1) * 4;
        return true;
    }
    case 6: return bitfield(i);
    case 7: {
        u32 s = i >> 10 & 63, rm = i >> 16 & 31, t = dst(rd);
        if (op || (!w && s > 31)) return false;
        if (rn == rm) {
            rorx(w, t, gm(rn, RAX), s);
        } else if (!s) {
            mov(w, t, gm(rm, RAX));
            if (!w) mov(false, t, R(t));
        } else {
            mov(w, RAX, gm(rm, RAX));
            mov(w, RCX, gm(rn, RCX));
            shift_i(SHR, w, RAX, s);
            shift_i(SHL, w, RCX, (w ? 64 : 32) - s);
            lea(w, RAX, ATX(RAX, RCX, 0, 0));
            t = RAX;
        }
        fin(rd, t);
        return true;
    }
    }
    return false;
}

static u32 shifted(bool w, u32 rm, u32 type, u32 n, u32 t)
{
    if (!n) return g(rm, t, w);
    if (type == 3) {
        rorx(w, t, gm(rm, t), n);
        return t;
    }
    in(w, t, gm(rm, t));
    shift_i(type == 0 ? SHL : type == 1 ? SHR : SAR, w, t, n);
    return t;
}

static bool logical(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, op = i >> 29 & 3, n = i >> 10 & 63, type = i >> 22 & 3;
    bool w = i >> 31, inv = i >> 21 & 1;
    if (!w && n > 31) return false;
    if (op == 1 && rn == 31) {
        u32 t = dst(rd);
        if (!n && !inv) {
            if (rm != 31 && gmap[rm] && t == RAX && w) t = (u32)gmap[rm];
            else mov(w, t, gm(rm, t));
            if (!w && rm != 31 && t == (u32)gmap[rm]) mov(false, t, R(t));
            return fin(rd, t), true;
        }
        u32 v = shifted(w, rm, type, n, RCX);
        in(w, t, R(v));
        if (inv) not_(w, t);
        if (!w && !inv && t == v) mov(false, t, R(t));
        return fin(rd, t), true;
    }
    if (op == 3) fl = F_SAVED;
    if (!op || op == 3) {
        u32 b = shifted(w, rm, type, n, RCX);
        if (op == 3 && rd == 31 && !inv) {
            test(w, b, gm(rn, RDX));
        } else if (inv) {
            u32 t = dst(rd);
            clobber();
            vex(0, 2, w, 0, 0xF2, t, b, gm(rn, RDX));
            fin(rd, t);
        } else {
            arith(AND, w, rd, g(rn, RDX, w), R(b));
        }
        if (op == 3) fl = need() ? F_LOGIC : F_SAVED;
        return true;
    }
    u32 b = shifted(w, rm, type, n, RCX);
    if (inv) {
        if (b != RCX) mov(w, RCX, R(b));
        not_(w, RCX);
        b = RCX;
    }
    arith(op == 1 ? OR : XOR, w, rd, g(rn, RDX, w), R(b));
    return true;
}

static void add_sub(bool w, u32 op, u32 rd, u32 a, M b)
{
    bool flags = op & 1;
    if (flags) fl = F_SAVED;
    if (op == 3 && rd == 31) alu(CMP, w, a, b);
    else arith(op & 2 ? SUB : ADD, w, rd, a, b);
    if (flags) {
        if (need() & FC && !(op & 2)) e8(0xF5);
        fl = need() ? F_SUB : F_SAVED;
    }
}

static bool add_sub_reg(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, op = i >> 29 & 3, n = i >> 10 & 63, type = i >> 22 & 3;
    bool w = i >> 31;
    if (i >> 21 & 1) {
        u32 opt = i >> 13 & 7, size = opt & 3, k = i >> 10 & 7, b;
        M s = gm(rm, RCX);
        if (size == 3) b = g(rm, RCX, true);
        else {
            b = RCX;
            if (size == 2) opt & 4 ? ins(0, true, 0x63, RCX, s) : mov(false, RCX, s);
            else ins(0, w, (size ? 0x0FB7 : 0x0FB6 | B8) | (opt & 4 ? 8 : 0), RCX, s);
        }
        if (!(op & 1)) {
            u32 t = dst_sp(rd), a = gs(rn, RDX, w);
            if (!op && k < 4) {
                lea(w, t, ATX(a, b, k, 0));
            } else {
                if (b != RCX) mov(true, RCX, R(b));
                shift_i(SHL, true, RCX, k);
                mov(true, RAX, R(a));
                alu(op ? SUB : ADD, w, RAX, R(RCX));
                t = RAX;
            }
            fin_sp(rd, t);
            return true;
        }
        if (k) {
            if (b != RCX) mov(true, RCX, R(b));
            shift_i(SHL, true, RCX, k);
            b = RCX;
        }
        add_sub(w, op, rd, gs(rn, RDX, w), R(b));
        return true;
    }
    if (type == 3 || (!w && n > 31)) return false;
    if (op == 0 && type == 0 && n < 4 && rn != 31) {
        u32 t = dst(rd), a = g(rn, RDX, w);
        lea(w, t, ATX(a, g(rm, RCX, w), n, 0));
        fin(rd, t);
        return true;
    }
    if (rn == 31 && op >= 2 && rd != 31) {
        u32 v = shifted(w, rm, type, n, RCX), t = dst(rd);
        if (op == 3) fl = F_SAVED;
        in(w, t, R(v));
        neg(w, t);
        fin(rd, t);
        if (op == 3) fl = need() ? F_SUB : F_SAVED;
        return true;
    }
    if (!n) add_sub(w, op, rd, g(rn, RDX, w), gm(rm, RCX));
    else add_sub(w, op, rd, g(rn, RDX, w), R(shifted(w, rm, type, n, RCX)));
    return true;
}

static bool multiply(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, ra = i >> 10 & 31, op = i >> 21 & 7;
    bool w = i >> 31, sub = i >> 15 & 1;
    clobber();
    if (op == 6) {
        mov(true, RDX, gm(rn, RDX));
        u32 t = dst(rd);
        vex(3, 2, true, 0, 0xF6, t, RAX, gm(rm, RCX));
        fin(rd, t);
        return true;
    }
    if (op == 2) {
        mov(true, RAX, gm(rn, RAX));
        ins(0, true, 0xF7, 5, gm(rm, RCX));
        fin(rd, RDX);
        return true;
    }
    if (op == 1 || op == 5) {
        if (op == 1) ins(0, true, 0x63, RAX, gm(rn, RAX)), ins(0, true, 0x63, RCX, gm(rm, RCX));
        else mov(false, RAX, gm(rn, RAX)), mov(false, RCX, gm(rm, RCX));
        ins(0, true, 0x0FAF, RAX, R(RCX));
        w = true;
    } else if (op == 0) {
        mov(w, RAX, gm(rn, RAX));
        ins(0, w, 0x0FAF, RAX, gm(rm, RCX));
    } else {
        return false;
    }
    if (ra == 31) {
        if (sub) neg(w, RAX);
        fin(rd, RAX);
    } else if (sub) {
        u32 t = dst(rd), a = g(ra, RDX, w);
        mov(w, t == RAX ? RDX : t, R(a));
        if (t == RAX) t = RDX;
        alu(SUB, w, t, R(RAX));
        fin(rd, t);
    } else {
        u32 t = dst(rd);
        lea(w, t, ATX(RAX, g(ra, RDX, w), 0, 0));
        fin(rd, t);
    }
    return true;
}

static void divide(bool w, bool sign, u32 rd, u32 rn, u32 rm)
{
    clobber();
    mov(w, RCX, gm(rm, RCX));
    mov(w, RAX, gm(rn, RAX));
    if (sign) {
        lea(w, RDX, AT(RCX, 1));
        alu_i(CMP, w, R(RDX), 1);
        u8 *odd = short_jcc(CC_BE);
        if (w) e8(0x48);
        e8(0x99);
        ins(0, w, 0xF7, 7, R(RCX));
        u8 *done = short_jmp();
        land8(odd);
        ins(0, w, 0x0FAF, RAX, R(RCX));
        land8(done);
    } else {
        alu(XOR, false, RDX, R(RDX));
        test(w, RCX, R(RCX));
        u8 *odd = short_jcc(CC_E);
        ins(0, w, 0xF7, 6, R(RCX));
        u8 *done = short_jmp();
        land8(odd);
        mov(false, RAX, R(RCX));
        land8(done);
    }
    fin(rd, RAX);
}

static void select(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, cond = i >> 12 & 15, op = i >> 30 & 1, inc = i >> 10 & 1, extra;
    bool w = i >> 31;
    if (rd == 31) return;
    if (cond >= 14) {
        mov(w, RAX, gm(rn, RAX));
        if (!w) mov(false, RAX, R(RAX));
        fin(rd, RAX);
        return;
    }
    if (rn == 31 && rm == 31 && op != inc) {
        u32 cc = cc_for(cond ^ 1, &extra);
        setcc(cc, RAX);
        if (extra) {
            setcc(extra == AND_ORDERED ? CC_NP : CC_P, RCX);
            ins(0, false, B8 | (extra == AND_ORDERED ? 0x22 : 0x0A), RAX, R(RCX));
            clobber();
        }
        u32 t = dst(rd);
        ins(0, false, 0x0FB6 | B8, t, R(RAX));
        if (op) not_(w, t), lea(w, t, AT(t, 1));
        fin(rd, t);
        return;
    }
    u32 cc = cc_for(cond, &extra);
    mov(w, RAX, gm(rm, RAX));
    if (op) not_(w, RAX);
    if (inc) lea(w, RAX, AT(RAX, 1));
    M yes = gm(rn, RCX);
    if (extra == AND_ORDERED) {
        mov(w, RDX, yes);
        cmov(CC_NE, w, RDX, R(RAX));
        cmov(CC_P, w, RDX, R(RAX));
        fin(rd, RDX);
        return;
    }
    cmov(cc, w, RAX, yes);
    if (extra) cmov(CC_P, w, RAX, yes);
    fin(rd, RAX);
}

static u8 *cond_skip(u32 cc, u32 extra)
{
    u8 *yes = extra == OR_UNORDERED ? short_jcc(CC_P) : nullptr, *no[2] = {};
    if (extra == AND_ORDERED) {
        no[0] = short_jcc(CC_NE);
        no[1] = short_jcc(CC_P);
    } else {
        no[0] = short_jcc(cc ^ 1);
    }
    if (yes) land8(yes);
    if (!no[1]) return no[0];
    u8 *over = short_jmp();
    land8(no[0]), land8(no[1]);
    u8 *skip = short_jmp();
    land8(over);
    return skip;
}

static void cond_else(u8 *skip, u32 nzcv)
{
    u8 *end = short_jmp();
    land8(skip);
    imm(RAX, (nzcv & 8) << 12 | (nzcv & 4) << 12 | (nzcv & 2) << 7 | (nzcv & 1));
    e8(0x04), e8(127);
    e8(0x9E), e8(0xF5);
    land8(end);
    fl = F_SUB;
}

static bool cond_compare(u32 i)
{
    u32 rn = i >> 5 & 31, rm = i >> 16 & 31, cond = i >> 12 & 15, nzcv = i & 15, extra;
    bool w = i >> 31, sub = i >> 30 & 1, is_imm = i >> 11 & 1;
    if (cond >= 14) return false;
    u32 pick = 16;
    for (u32 k = 0; k < 11; k++)
        if ((sub || is_imm) && 0x74D >> k & 1 && !((k ^ nzcv) & need())) {
            pick = k;
            break;
        }
    u32 cc = cc_for(cond, &extra);
    fl = F_SAVED;
    if (pick == 16 || extra || !(sub || rm)) {
        u8 *skip = cond_skip(cc, extra);
        u32 a = g(rn, RAX, w);
        if (is_imm && sub) alu_i(CMP, w, R(a), (i32)rm);
        else if (sub) alu(CMP, w, a, gm(rm, RCX));
        else in(w, RAX, R(a)), is_imm ? alu_i(ADD, w, R(RAX), (i32)rm) : alu(ADD, w, RAX, gm(rm, RCX)), e8(0xF5);
        cond_else(skip, nzcv);
        return true;
    }
    u64 top = w ? 1ull << 63 : 1ull << 31, all = w ? ~0ull : 0xFFFFFFFF;
    u64 a = pick == 3 ? top : pick == 9 ? top - 1 : pick == 10 ? all : pick == 2;
    u64 b = pick == 0 ? top + 1 : pick == 9 ? all : pick == 3 || pick == 8;
    M ra = gm(rn, RCX);
    imm(RAX, a);
    cmov(cc, w, RAX, ra);
    if (is_imm) imm(RCX, sub ? rm : (u64)-(i64)rm);
    else mov(w, RCX, gm(rm, RCX));
    imm(RDX, b);
    cmov(cc, w, RDX, R(RCX));
    alu(CMP, w, RAX, R(RDX));
    fl = need() ? F_SUB : F_SAVED;
    return true;
}

static bool dp_reg(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, low = i >> 10 & 63;
    bool w = i >> 31;
    if ((i & 0x1F000000) == 0x0A000000) return logical(i);
    if ((i & 0x1F000000) == 0x0B000000) return add_sub_reg(i);
    if ((i & 0x1F000000) == 0x1B000000) return multiply(i);
    switch (i >> 21 & 0xFF) {
    case 0xD0: {
        if (low) return false;
        bool sub = i >> 30 & 1, flags = i >> 29 & 1;
        if (!flags && need()) save_flags(true);
        if (fl != F_SUB) {
            save_flags(false);
            load_flags();
        }
        fl = F_SAVED;
        if (!sub) e8(0xF5);
        M b = gm(rm, RCX);
        arith(sub ? SBB : ADC, w, rd, g(rn, RDX, w), b);
        if (flags) {
            if (need() & FC && !sub) e8(0xF5);
            fl = need() ? F_SUB : F_SAVED;
        }
        return true;
    }
    case 0xD2: return i >> 29 & 1 && !(i & 0x410) && cond_compare(i);
    case 0xD4:
        if (i >> 29 & 1 || i >> 11 & 1) return false;
        select(i);
        return true;
    case 0xD6: {
        u32 t = dst(rd);
        if (i >> 29 & 1) return false;
        if (i >> 30 & 1) {
            if (rm == 1) return true;
            if (rm) return false;
            switch (low) {
            case 1:
                if (w) return false;
                mov(false, t, gm(rn, RAX));
                e8(t > 7 ? 0x41 : 0x40), e8(0x0F), e8(0xC8 | (t & 7));
                rorx(false, t, R(t), 16);
                break;
            case 2: case 3:
                if (w != (low == 3) && low == 3) return false;
                mov(w, t, gm(rn, RAX));
                e8(0x40 | (u32)w << 3 | t >> 3), e8(0x0F), e8(0xC8 | (t & 7));
                if (w && low == 2) rorx(true, t, R(t), 32);
                break;
            case 4:
                clobber();
                ins(0xF3, w, 0x0FBD, t, gm(rn, RAX));
                break;
            case 0:
                mov(w, RAX, gm(rn, RAX));
                e8(0x40 | (u32)w << 3), e8(0x0F), e8(0xC8);
                vex(1, 1, w, 0, 0x6E, 0, 0, R(RAX));
                vex(1, 3, true, 0, 0xCE, 0, 0, ST(k[K_BITS])), e8(0);
                vex(1, 1, w, 0, 0x7E, 0, 0, R(t));
                break;
            default: return false;
            }
            fin(rd, t);
            return true;
        }
        switch (low) {
        case 2: case 3: divide(w, low & 1, rd, rn, rm); return true;
        case 8: case 9: case 10: shx(low == 8 ? 1 : low == 9 ? 3 : 2, w, t, gm(rn, RAX), g(rm, RCX, w)); break;
        case 11:
            clobber();
            mov(w, RCX, gm(rm, RCX));
            mov(w, RAX, gm(rn, RAX));
            ins(0, w, 0xD3, ROR, R(RAX));
            t = RAX;
            break;
        case 20: case 21: case 22: case 23:
            if (w != (low == 23)) return false;
            mov(false, RAX, gm(rn, RAX));
            rm = g(rm, RCX, true);
            if (low == 21) e8(0x66);
            ins(0xF2, low == 23, low == 20 ? B8 | 0x0F38F0 : 0x0F38F1, RAX, R(rm));
            t = RAX;
            break;
        default: return false;
        }
        fin(rd, t);
        return true;
    }
    }
    return false;
}

static void v_op(u32 pp, u32 map, u32 op, u32 d, u32 a, M b) { vex(pp, map, false, 0, op, d, a, b); }
static void v_imm(u32 op, u32 d, u32 a, M b, u32 v) { vex(1, 3, false, 0, op, d, a, b), e8(v); }
static void v_shift(u32 op, u32 n, u32 d, u32 s, u32 by) { vex(1, 1, false, 0, op, n, d, R(s)), e8(by); }

static void v_mov(u32 d, M s)
{
    if (s.base >= 0) v_op(2, 1, 0x6F, d, 0, s);
    else if (s.index != (i8)d) s.index > 7 && d < 8 ? v_op(0, 1, 0x29, (u32)s.index, 0, R(d)) : v_op(0, 1, 0x28, d, 0, s);
}

static M vm(u32 n) { return vmap[n] ? R(vmap[n]) : ST(v[n]); }

static u32 vr(u32 n, u32 t)
{
    if (vmap[n]) return (u32)vmap[n];
    v_mov(t, ST(v[n]));
    return t;
}

static u32 vdst(u32 n) { return vmap[n] ? (u32)vmap[n] : 0; }

static void vfin(u32 n, u32 r)
{
    if (vmap[n]) v_mov((u32)vmap[n], R(r));
    else v_op(2, 1, 0x7F, r, 0, ST(v[n]));
    zero_d &= ~BIT32(n);
    zero_s &= ~BIT32(n);
}

static void vfin_q(u32 n, u32 r, bool q)
{
    if (q) {
        vfin(n, r);
        return;
    }
    u32 t = vdst(n);
    v_op(2, 1, 0x7E, t, 0, R(r));
    vfin(n, t);
    zero_d |= BIT32(n);
}

static void vfin_s(u32 n, u32 r, u32 dbl, bool clean)
{
    if (!clean) dbl ? v_op(2, 1, 0x7E, r, 0, R(r)) : v_imm(0x21, r, r, R(r), 14);
    vfin(n, r);
    zero_d |= BIT32(n);
    if (!dbl) zero_s |= BIT32(n);
}

static bool is_clean(u32 n, u32 dbl) { return (dbl ? zero_d : zero_s) >> n & 1; }
static void v_zero(u32 d) { v_op(0, 1, 0x57, d, d, R(d)); }
static void v_ones(u32 d) { v_op(1, 1, 0x76, d, d, R(d)); }

typedef struct {
    u8 map, op;
} Op;

static bool v_sized(const Op *t, u32 sz, u32 d, u32 a, M b)
{
    if (!t[sz].map) return false;
    v_op(1, t[sz].map, t[sz].op, d, a, b);
    return true;
}

static const Op o_add[4] = {{1, 0xFC}, {1, 0xFD}, {1, 0xFE}, {1, 0xD4}}, o_sub[4] = {{1, 0xF8}, {1, 0xF9}, {1, 0xFA}, {1, 0xFB}},
    o_eq[4] = {{1, 0x74}, {1, 0x75}, {1, 0x76}, {2, 0x29}}, o_gt[4] = {{1, 0x64}, {1, 0x65}, {1, 0x66}, {2, 0x37}},
    o_smax[4] = {{2, 0x3C}, {1, 0xEE}, {2, 0x3D}}, o_umax[4] = {{1, 0xDE}, {2, 0x3E}, {2, 0x3F}}, o_smin[4] = {{2, 0x38}, {1, 0xEA}, {2, 0x39}},
    o_umin[4] = {{1, 0xDA}, {2, 0x3A}, {2, 0x3B}}, o_mul[4] = {{}, {1, 0xD5}, {2, 0x40}}, o_dup[4] = {{2, 0x78}, {2, 0x79}, {2, 0x58}, {2, 0x59}},
    o_lo[4] = {{1, 0x60}, {1, 0x61}, {1, 0x62}, {1, 0x6C}}, o_hi[4] = {{1, 0x68}, {1, 0x69}, {1, 0x6A}, {1, 0x6D}},
    o_zx[3] = {{2, 0x30}, {2, 0x33}, {2, 0x35}}, o_sx[3] = {{2, 0x20}, {2, 0x23}, {2, 0x25}}, o_abs[4] = {{2, 0x1C}, {2, 0x1D}, {2, 0x1E}};

static void v_gf(u32 d, u32 s, u32 k) { vex(1, 3, true, 0, 0xCE, d, s, ST(k[k])), e8(0); }
static void v_shuf(u32 d, M s, u32 order) { v_op(1, 1, 0x70, d, 0, s), e8(order); }

static void v_invert(u32 d, u32 s)
{
    v_ones(3);
    v_op(1, 1, 0xEF, d, s, R(3));
}

static void v_keep(u32 lg, u32 d, u32 s)
{
    if (lg == 3) v_op(2, 1, 0x7E, d, 0, R(s));
    else if (lg == 2) v_imm(0x21, d, s, R(s), 14);
    else v_shift(0x73, 7, d, s, 16 - (1 << lg)), v_shift(0x73, 3, d, d, 16 - (1 << lg));
}

static void v_dup(u32 lg, u32 d, u32 n, u32 at)
{
    M m = vm(n);
    if (m.base >= 0) {
        m.disp += (i32)(at << lg);
    } else if (at && lg == 2) {
        v_shuf(d, m, at * 0x55);
        return;
    } else if (at) {
        v_shift(0x73, 3, d, (u32)m.index, at << lg);
        m = R(d);
    }
    v_op(1, o_dup[lg].map, o_dup[lg].op, d, 0, m);
}

static M v_lane(u32 lg, u32 t, u32 n, u32 at)
{
    M m = vm(n);
    if (m.base >= 0) m.disp += (i32)(at << lg);
    else if (at) v_shift(0x73, 3, t, (u32)m.index, at << lg), m = R(t);
    return m;
}

static void v_widen(bool u, u32 lg, u32 d, M s, bool high)
{
    if (high && s.base >= 0) s.disp += 8;
    else if (high) v_imm(0x0F, d, (u32)s.index, s, 8), s = R(d);
    v_sized(u ? o_zx : o_sx, lg, d, 0, s);
}

static void v_sar64(u32 d, u32 s, u32 n)
{
    if (n < 32) {
        v_shift(0x72, 4, 3, s, n);
        v_shift(0x73, 2, d, s, n);
    } else {
        v_shift(0x72, 4, 3, s, 31);
        v_shift(0x72, 4, d, s, n - 32);
        v_shuf(d, R(d), 0xF5);
    }
    v_imm(0x02, d, d, R(3), 0xA);
}

static void v_unzip(u32 sz, u32 d, u32 a, u32 b, bool odd)
{
    if (sz == 3) {
        v_op(1, 1, odd ? 0x6D : 0x6C, d, a, R(b));
    } else if (sz == 2) {
        v_op(0, 1, 0xC6, d, a, R(b)), e8(odd ? 0xDD : 0x88);
    } else {
        if (odd) {
            v_shift(0x71 + sz, 2, 3, b, 8u << sz);
            v_shift(0x71 + sz, 2, d, a, 8u << sz);
        } else if (sz) {
            v_zero(3);
            v_imm(0x0E, d, a, R(3), 0xAA);
            v_imm(0x0E, 3, b, R(3), 0xAA);
        } else {
            v_ones(3);
            v_shift(0x71, 2, 3, 3, 8);
            if (a == b) {
                v_op(1, 1, 0xDB, 3, 3, R(a));
                v_op(1, 1, 0x67, d, 3, R(3));
                return;
            }
            v_op(1, 1, 0xDB, 2, b, R(3));
            v_op(1, 1, 0xDB, 3, a, R(3));
            v_op(1, 1, 0x67, d, 3, R(2));
            return;
        }
        v_op(1, 1 + sz, sz ? 0x2B : 0x67, d, d, R(3));
    }
}

static void v_mul_long(bool u, u32 sz, u32 n, M b, bool high)
{
    u32 a;
    switch (sz) {
    case 0:
        v_widen(u, 0, 2, vm(n), high);
        v_widen(u, 0, 0, b, high);
        v_op(1, 1, 0xD5, 0, 2, R(0));
        break;
    case 1:
        a = vr(n, 1);
        v_op(1, 1, 0xD5, 3, a, b);
        v_op(1, 1, u ? 0xE4 : 0xE5, 0, a, b);
        v_op(1, 1, high ? 0x69 : 0x61, 0, 3, R(0));
        break;
    default:
        v_shuf(2, vm(n), high ? 0xFA : 0x50);
        v_shuf(0, b, high ? 0xFA : 0x50);
        v_op(1, u ? 1 : 2, u ? 0xF4 : 0x28, 0, 2, R(0));
    }
}

static void v_from_int(u32 d, M s, bool dbl, bool uns)
{
    if (!dbl && !uns) {
        v_op(0, 1, 0x5B, d, 0, s);
        return;
    }
    u32 a = s.base < 0 ? (u32)s.index : 1;
    if (s.base >= 0) v_mov(1, s);
    if (dbl) {
        v_shift(0x73, 2, 3, a, 32);
        v_op(1, 1, 0xEF, 3, 3, ST(k[uns ? K_HIGH_U : K_HIGH_S]));
        v_op(1, 1, 0x5C, 3, 3, ST(k[uns ? K_BOTH_U : K_BOTH_S]));
        v_imm(0x02, d, a, ST(k[K_LOW_D]), 0xA);
    } else {
        v_shift(0x72, 2, 3, a, 16);
        v_imm(0x0E, 3, 3, ST(k[K_HIGH_F]), 0xAA);
        v_op(0, 1, 0x5C, 3, 3, ST(k[K_BOTH_F]));
        v_imm(0x0E, d, a, ST(k[K_LOW_F]), 0xAA);
    }
    v_op(dbl, 1, 0x58, d, 3, R(d));
}

static void fp_done(u32 rd, u32 r, bool scalar, bool dbl, bool q)
{
    if (scalar) vfin_s(rd, r, dbl, false);
    else vfin_q(rd, r, q);
}

static void fp_add_product(u32 rd, u32 n, M m, bool minus, bool scalar, bool dbl, bool q)
{
    u32 d = vr(rd, 0), op = (minus ? 0xBC : 0xB8) | scalar;
    bool clean = scalar && is_clean(rd, dbl);
    vex(1, 2, dbl, 0, op, d, n, m);
    if (scalar) vfin_s(rd, d, dbl, clean);
    else vfin_q(rd, d, q);
}

static bool fp_same(u32 i, bool scalar)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, dbl = i >> 22 & 1, q = i >> 30 & 1;
    u32 key = (i >> 29 & 1) << 6 | (i >> 23 & 1) << 5 | (i >> 11 & 31), pp = scalar ? 2 + dbl : dbl, a = vr(rn, 1), op = 0, test = 0;
    M b = vm(rm);
    if (!scalar && dbl && !q) return false;
    switch (key) {
    case 25: case 57: fp_add_product(rd, a, b, key == 57, scalar, dbl, q); return true;
    case 26: op = 0x58; break;
    case 58: op = 0x5C; break;
    case 91: op = 0x59; break;
    case 95:
        op = 0x5E;
        if (!q && !scalar) {
            v_op(1, 1, 0x6C, 1, a, R(a)), a = 1;
            v_mov(2, b), v_op(1, 1, 0x6C, 2, 2, R(2)), b = R(2);
        }
        break;
    case 90:
        if (!q) v_op(1, 1, 0x6C, 1, a, b), a = 1, b = R(1);
        v_op(dbl ? 1 : 3, 1, 0x7C, 0, a, b);
        vfin_q(rd, 0, q);
        return true;
    case 24: case 30: case 56: case 62: {
        u32 o = vr(rm, 2);
        bool most = key < 32;
        v_op(pp, 1, most ? 0x5F : 0x5D, 0, a, R(o));
        v_op(pp, 1, most ? 0x5F : 0x5D, 1, o, R(a));
        v_op(0, 1, most ? 0x54 : 0x56, 0, 0, R(1));
        fp_done(rd, 0, scalar, dbl, q);
        return true;
    }
    case 122:
        v_op(pp, 1, 0x5C, 0, a, b);
        v_op(0, 1, 0x54, 0, 0, ST(k[dbl ? K_ABS_D : K_ABS_S]));
        fp_done(rd, 0, scalar, dbl, q);
        return true;
    case 28: break;
    case 92: test = 0x1D; break;
    case 124: test = 0x1E; break;
    case 93: case 125:
        v_mov(3, ST(k[dbl ? K_ABS_D : K_ABS_S]));
        v_op(0, 1, 0x54, 2, 3, b), b = R(2);
        v_op(0, 1, 0x54, 1, 3, R(a)), a = 1;
        test = key == 93 ? 0x1D : 0x1E;
        break;
    default: return false;
    }
    v_op(pp, 1, op ? op : 0xC2, 0, a, b);
    if (!op) e8(test);
    fp_done(rd, 0, scalar, dbl, q);
    return true;
}

static bool fp_misc(u32 i, bool scalar)
{
    u32 rd = i & 31, rn = i >> 5 & 31, dbl = i >> 22 & 1, q = i >> 30 & 1, pp = scalar ? 2 + dbl : dbl;
    u32 key = (i >> 29 & 1) << 6 | (i >> 23 & 1) << 5 | (i >> 12 & 31), a = vr(rn, 1);
    if (!scalar && dbl && !q && key != 22 && key != 23) return false;
    switch (key) {
    case 44: case 45: case 46: case 108: case 109: {
        static const u8 tests[] = {0x1E, 0, 0x11};
        v_zero(0);
        v_op(pp, 1, 0xC2, 0, a, R(0)), e8(key == 108 ? 0x1D : key == 109 ? 0x12 : tests[key - 44]);
        break;
    }
    case 47: v_op(0, 1, 0x54, 0, a, ST(k[dbl ? K_ABS_D : K_ABS_S])); break;
    case 111: v_op(0, 1, 0x57, 0, a, ST(k[dbl ? K_SIGN_D : K_SIGN_S])); break;
    case 127: v_op(dbl, 1, 0x51, 0, 0, R(a)); break;
    case 24: case 25: case 56: case 57: case 89: case 121:
        v_imm(8 + dbl + 2 * scalar, 0, 0, R(a), key == 24 ? 8 : key == 25 ? 9 : key == 56 ? 10 : key == 57 ? 11 : 4);
        break;
    case 88:
        v_op(1, 1, 0xDB, 2, a, ST(k[dbl ? K_SIGN_D : K_SIGN_S]));
        v_op(1, 1, 0xEB, 2, 2, ST(k[dbl ? K_HALF_D : K_HALF_S]));
        v_op(pp, 1, 0x58, 0, 2, R(a));
        v_imm(8 + dbl + 2 * scalar, 0, 0, R(0), 11);
        break;
    case 123:
        if (dbl) return false;
        v_zero(0);
        v_op(0, 1, 0x5F, 0, a, R(0));
        v_op(2, 1, 0x5B, 0, 0, R(0));
        break;
    case 29: case 93: v_from_int(0, vm(rn), dbl, key == 93); break;
    case 59:
        if (scalar) return false;
        if (dbl) {
            vex(3, 1, true, 0, 0x2C, RAX, 0, R(a));
            v_shift(0x73, 3, 0, a, 8);
            vex(3, 1, true, 0, 0x2C, RCX, 0, R(0));
            vex(1, 1, true, 0, 0x6E, 0, 0, R(RAX));
            vex(1, 3, true, 0, 0x22, 0, 0, R(RCX)), e8(1);
        } else {
            v_op(2, 1, 0x5B, 0, 0, R(a));
        }
        break;
    case 23:
        if (scalar) return false;
        if (q) v_shift(0x73, 3, 0, a, 8), a = 0;
        v_op(!dbl, 2 - dbl, dbl ? 0x5A : 0x13, 0, 0, R(a));
        vfin(rd, 0);
        return true;
    case 22:
        if (scalar) return false;
        if (dbl) v_op(1, 1, 0x5A, 0, 0, R(a));
        else v_imm(0x1D, a, 0, R(0), 4);
        if (q) v_op(1, 1, 0x6C, 0, vr(rd, 1), R(0));
        vfin(rd, 0);
        if (!q) zero_d |= BIT32(rd);
        return true;
    default: return false;
    }
    fp_done(rd, 0, scalar, dbl, q);
    return true;
}

static void round_product(u32 d, u32 a, M b)
{
    v_op(1, 2, 0x0B, 0, a, b);
    v_ones(3);
    v_shift(0x71, 6, 3, 3, 15);
    v_op(1, 1, 0x75, 3, 0, R(3));
    v_op(1, 1, 0xEF, d, 0, R(3));
}

static bool by_element(u32 i, bool scalar)
{
    u32 rd = i & 31, rn = i >> 5 & 31, sz = i >> 22 & 3, op = i >> 12 & 15, u = i >> 29 & 1, q = i >> 30 & 1, rm = i >> 16 & 31;
    u32 h = i >> 11 & 1, l = i >> 21 & 1, t = vdst(rd);
    if (op == 1 || op == 5 || op == 9) {
        if (u || sz < 2 || (sz == 3 && (l || !(q | scalar)))) return false;
        u32 at = sz == 3 ? h : h << 1 | l, a = vr(rn, 1);
        M b = R(2);
        if (scalar) b = v_lane(sz, 2, rm, at);
        else v_dup(sz, 2, rm, at);
        if (op != 9) {
            fp_add_product(rd, a, b, op == 5, scalar, sz == 3, q);
            return true;
        }
        v_op(scalar ? sz : sz - 2, 1, 0x59, 0, a, b);
        fp_done(rd, 0, scalar, sz == 3, q);
        return true;
    }
    if (scalar || !sz || sz == 3) return false;
    u32 at = sz == 2 ? h << 1 | l : h << 2 | l << 1 | (rm >> 4);
    if (sz == 1) rm &= 15;
    if (op == 10 || op == 2 || op == 6) {
        v_dup(sz, 0, rm, at);
        v_mul_long(u, sz, rn, R(0), q);
        if (op != 10) v_sized(op == 2 ? o_add : o_sub, sz + 1, 0, vr(rd, 1), R(0));
        vfin(rd, 0);
        return true;
    }
    if (op == 13 && !u && sz == 1) {
        v_dup(sz, 0, rm, at);
        round_product(t, vr(rn, 1), R(0));
        vfin_q(rd, t, q);
        return true;
    }
    if (op != (u ? 0 : 8) && op != (u ? 4 : 8)) return false;
    v_dup(sz, 0, rm, at);
    v_sized(o_mul, sz, op == 8 ? t : 0, vr(rn, 1), R(0));
    if (op != 8) v_sized(op ? o_sub : o_add, sz, t, vr(rd, 1), R(0));
    vfin_q(rd, t, q);
    return true;
}

static bool three_diff(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, sz = i >> 22 & 3, op = i >> 12 & 15, u = i >> 29 & 1, q = i >> 30 & 1;
    if (op == 14 && sz == 3 && !u) {
        v_imm(0x44, 0, vr(rn, 1), vm(rm), q ? 0x11 : 0);
        vfin(rd, 0);
        return true;
    }
    if (sz == 3) return false;
    switch (op) {
    case 0: case 2:
        v_widen(u, sz, 2, vm(rn), q);
        v_widen(u, sz, 0, vm(rm), q);
        v_sized(op ? o_sub : o_add, sz + 1, 0, 2, R(0));
        break;
    case 1: case 3:
        v_widen(u, sz, 0, vm(rm), q);
        v_sized(op == 3 ? o_sub : o_add, sz + 1, 0, vr(rn, 1), R(0));
        break;
    case 8: case 10: case 12:
        v_mul_long(u, sz, rn, vm(rm), q);
        if (op != 12) v_sized(op == 10 ? o_sub : o_add, sz + 1, 0, vr(rd, 1), R(0));
        break;
    default: return false;
    }
    vfin(rd, 0);
    return true;
}

static bool across(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, sz = i >> 22 & 3, op = i >> 12 & 31, u = i >> 29 & 1, q = i >> 30 & 1, a = vr(rn, 1);
    if (sz == 3) return false;
    if (op == 3) {
        if (sz || !u) return false;
        v_zero(0);
        v_op(1, 1, 0xF6, 0, a, R(0));
        if (q) v_shuf(2, R(0), 0x4E), v_op(1, 1, 0xFE, 0, 0, R(2));
        v_keep(2, 0, 0);
    } else if (op == 27 && !u) {
        if (!sz) {
            v_zero(0);
            v_op(1, 1, 0xF6, 0, a, R(0));
            if (q) v_shuf(2, R(0), 0x4E), v_op(1, 1, 0xFE, 0, 0, R(2));
        } else {
            if (q) v_shuf(0, R(a), 0x4E), v_sized(o_add, sz, 0, 0, R(a)), a = 0;
            v_shuf(2, R(a), 0xB1), v_sized(o_add, sz, 0, a, R(2));
            if (sz == 1) v_shift(0x72, 2, 2, 0, 16), v_sized(o_add, sz, 0, 0, R(2));
        }
        v_keep(sz, 0, 0);
    } else if (op == 10 || op == 26) {
        const Op *f = op == 10 ? u ? o_umax : o_smax : u ? o_umin : o_smin;
        if (q) v_shuf(0, R(a), 0x4E), v_sized(f, sz, 0, 0, R(a)), a = 0;
        v_shuf(2, R(a), 0xB1), v_sized(f, sz, 0, a, R(2));
        if (sz < 2) v_shift(0x72, 2, 2, 0, 16), v_sized(f, sz, 0, 0, R(2));
        if (!sz) v_shift(0x71, 2, 2, 0, 8), v_sized(f, sz, 0, 0, R(2));
        v_keep(sz, 0, 0);
    } else {
        return false;
    }
    vfin(rd, 0);
    zero_d |= BIT32(rd);
    zero_s |= BIT32(rd);
    return true;
}

static bool crypto(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    switch (i & 0xFFFFFC00) {
    case 0x4E284800: case 0x4E285800: {
        bool dec = i >> 12 & 1;
        u32 next = pc + 4 < last && !label(pc + 4) ? code_at(pc + 4) : 0;
        bool mix = !dec && next == (0x4E286800 | rd << 5 | rd);
        v_op(1, 1, 0xEF, 0, vr(rd, 1), vm(rn));
        v_zero(2);
        v_op(1, 2, mix ? 0xDC : dec ? 0xDF : 0xDD, 0, 0, R(2));
        if (mix) pc += 4;
        break;
    }
    case 0x4E286800:
        v_zero(2);
        v_op(1, 2, 0xDF, 0, vr(rn, 1), R(2));
        v_op(1, 2, 0xDC, 0, 0, R(2));
        break;
    case 0x4E287800: v_op(1, 2, 0xDB, 0, 0, vm(rn)); break;
    case 0x5E282800:
        v_mov(0, vm(rd));
        ins(0, false, 0x0F38CC, 0, R(vr(rn, 1)));
        break;
    default:
        switch (i & 0xFFE0FC00) {
        case 0x5E004000: case 0x5E005000: {
            bool second = i >> 12 & 1;
            u32 d = vr(rd, 1), n = vr(rn, 2), abcd = second ? n : d, efgh = second ? d : n;
            v_op(0, 1, 0xC6, 3, efgh, R(abcd)), e8(0x11);
            v_op(0, 1, 0xC6, 1, efgh, R(abcd)), e8(0xBB);
            v_mov(0, vm(rm));
            ins(0, false, 0x0F38CB, 1, R(3));
            v_shuf(0, R(0), 0x0E);
            ins(0, false, 0x0F38CB, 3, R(1));
            v_op(0, 1, 0xC6, 0, 3, R(1)), e8(second ? 0x11 : 0xBB);
            break;
        }
        case 0x5E006000:
            v_imm(0x0F, 0, vr(rm, 1), vm(rn), 4);
            v_op(1, 1, 0xFE, 0, 0, vm(rd));
            ins(0, false, 0x0F38CD, 0, R(vr(rm, 1)));
            break;
        default: return false;
        }
    }
    vfin(rd, 0);
    return true;
}

static void slow_when(u32 cc)
{
    pad(2);
    tail(jcc(cc), pc, X_STEP);
}

static void load_int(u32 sz, u32 op, u32 rt, M m)
{
    static const u32 wide[4] = {0x0FB6, 0x0FB7, 0x8B, 0x8B}, sign[3] = {0x0FBE, 0x0FBF, 0x63};
    u32 t = dst(rt);
    if (op == 1) ins(0, sz == 3, wide[sz], t, m);
    else ins(0, op == 2, sign[sz], t, m);
    fin(rt, t);
}

static void store_int(u32 sz, u32 rt, M m)
{
    if (rt == 31) {
        if (sz == 0) ins(0, false, 0xC6, 0, m), e8(0);
        else if (sz == 1) ins(0x66, false, 0xC7, 0, m), e8(0), e8(0);
        else store_i(sz == 3, m, 0);
        return;
    }
    u32 r = g(rt, RAX, sz == 3);
    if (sz == 0) ins(0, false, B8 | 0x88, r, m);
    else ins(sz == 1 ? 0x66 : 0, sz == 3, 0x89, r, m);
}

static void v_load(u32 lg, u32 rt, M m)
{
    u32 t = vdst(rt);
    if (lg == 4) v_mov(t, m);
    else if (lg == 3) v_op(2, 1, 0x7E, t, 0, m);
    else if (lg == 2) v_op(1, 1, 0x6E, t, 0, m);
    else ins(0, false, lg ? 0x0FB7 : 0x0FB6, RAX, m), v_op(1, 1, 0x6E, t, 0, R(RAX));
    vfin(rt, t);
    if (lg < 4) zero_d |= BIT32(rt);
    if (lg < 3) zero_s |= BIT32(rt);
}

static void v_store(u32 lg, u32 rt, M m)
{
    u32 r = vr(rt, 0);
    if (lg == 4) v_op(2, 1, 0x7F, r, 0, m);
    else if (lg == 3) v_op(1, 1, 0xD6, r, 0, m);
    else if (lg == 2) v_op(1, 1, 0x7E, r, 0, m);
    else v_imm(lg ? 0x15 : 0x14, r, 0, m, 0);
}

static void access(u32 i, M m)
{
    u32 sz = i >> 30, op = i >> 22 & 3, rt = i & 31;
    if (i >> 26 & 1) op & 1 ? v_load(op & 2 ? 4 : sz, rt, m) : v_store(op & 2 ? 4 : sz, rt, m);
    else if (!op) store_int(sz, rt, m);
    else if (op == 1 || sz != 3) load_int(sz, op, rt, m);
}

static M untag(u32 rn, M m)
{
    if (rn == 31 || !jit_tagged(pc)) return m;
    lea(true, RCX, m);
    alu(AND, true, RCX, ST(address_mask));
    return AT(RCX, 0);
}

static void bump(u32 rn, u32 base, i64 off)
{
    if (base == RCX) base = gs(rn, RCX, true);
    u32 t = dst_sp(rn);
    lea(true, t, AT(base, off));
    fin_sp(rn, t);
}

static bool pair(u32 i)
{
    u32 op = i >> 30, rt = i & 31, t2 = i >> 10 & 31, rn = i >> 5 & 31, mode = i >> 23 & 3;
    bool v = i >> 26 & 1, l = i >> 22 & 1;
    if (op == 3 || (!v && op == 1 && !l)) return false;
    u32 lg = v ? op + 2 : op & 2 ? 3 : 2;
    i32 off = (i32)sext(i >> 15 & 127, 7) * (1 << lg), at = mode == 1 ? 0 : off;
    u32 b = gs(rn, RCX, true);
    M lo = untag(rn, AT(b, at)), hi = lo;
    hi.disp += 1 << lg;
    if (v) {
        if (l) v_load(lg, rt, lo), v_load(lg, t2, hi);
        else v_store(lg, rt, lo), v_store(lg, t2, hi);
    } else if (!l) {
        store_int(lg, rt, lo);
        store_int(lg, t2, hi);
    } else if (t2 != 31 && dst(t2) == b) {
        ins(0, lg == 3 || op == 1, op == 1 ? 0x63 : 0x8B, RDX, hi);
        load_int(lg, op == 1 ? 2 : 1, rt, lo);
        fin(t2, RDX);
    } else {
        load_int(lg, op == 1 ? 2 : 1, t2, hi);
        load_int(lg, op == 1 ? 2 : 1, rt, lo);
    }
    if (mode & 1) bump(rn, b, off);
    return true;
}

static void locked(u32 sz, u32 op, u32 reg, M m)
{
    clobber();
    e8(0xF0);
    ins(sz == 1 ? 0x66 : 0, sz == 3, sz ? op : B8 | (op - 1), reg, m);
}

static void fin_zx(u32 sz, u32 rd)
{
    if (rd == 31) return;
    u32 t = dst(rd);
    if (sz == 3) mov(true, t, R(RAX));
    else ins(0, false, sz == 0 ? B8 | 0x0FB6 : sz == 1 ? 0x0FB7 : 0x8B, t, R(RAX));
    fin(rd, t);
}

static void swap_pair(u32 rs, u32 rn, u32 rt)
{
    M m = untag(rn, AT(gs(rn, RCX, true), 0));
    mov(true, RAX, m);
    vex(1, 1, true, 0, 0x6E, 0, 0, R(RBX));
    vex(1, 1, true, 0, 0x6E, 1, 0, R(RSI));
    mov(true, RAX, gm(rs, RAX));
    mov(true, RDX, gm(rs + 1, RDX));
    if (rt) mov(true, RSI, R(m.base));
    else if (m.base == RCX) ins(0, true, 0x87, RCX, R(RSI));
    else mov(true, RCX, R(RSI)), mov(true, RSI, R(m.base));
    if (rt) mov(true, RCX, gm(rt + 1, RCX)), mov(true, RBX, gm(rt, RBX));
    clobber();
    e8(0xF0);
    ins(0, true, 0x0FC7, 1, AT(RSI, 0));
    vex(1, 1, true, 0, 0x7E, 0, 0, R(RBX));
    vex(1, 1, true, 0, 0x7E, 1, 0, R(RSI));
    fin(rs, RAX);
    fin(rs + 1, RDX);
}

static void load_exclusive(u32 sz, u32 rn, u32 rt)
{
    static const u32 wide[4] = {0x0FB6, 0x0FB7, 0x8B, 0x8B};
    u32 b = gs(rn, RCX, true);
    store(true, ST(ex_addr), b);
    ins(0, sz == 3, wide[sz], RAX, untag(rn, AT(b, 0)));
    store(true, ST(ex_val), RAX);
    fin(rt, RAX);
}

static void store_exclusive(u32 sz, u32 rs, u32 rn, u32 rt)
{
    u32 b = gs(rn, RCX, true);
    alu(CMP, true, b, ST(ex_addr));
    u8 *lost = short_jcc(CC_NE);
    mov(true, RAX, ST(ex_val));
    u32 v = g(rt, RDX, true);
    locked(sz, 0x0FB1, v, untag(rn, AT(b, 0)));
    land8(lost);
    store_i(true, ST(ex_addr), -1);
    setcc(CC_NE, RAX);
    fin_zx(0, rs);
}

static bool exclusive(u32 i)
{
    u32 sz = i >> 30, rs = i >> 16 & 31, rn = i >> 5 & 31, rt = i & 31;
    bool o2 = i >> 23 & 1, l = i >> 22 & 1, o1 = i >> 21 & 1;
    if (!o2) {
        if (o1 && sz != 1) return false;
        if (o1) swap_pair(rs, rn, rt);
        else if (l) load_exclusive(sz, rn, rt);
        else store_exclusive(sz, rs, rn, rt);
        return true;
    }
    M m = untag(rn, AT(gs(rn, RCX, true), 0));
    if (o1) {
        mov(true, RAX, gm(rs, RAX));
        u32 v = g(rt, RDX, true);
        locked(sz, 0x0FB1, v, m);
        fin_zx(sz, rs);
    } else if (l) {
        load_int(sz, 1, rt, m);
    } else {
        mov(true, RAX, gm(rt, RAX));
        ins(sz == 1 ? 0x66 : 0, sz == 3, sz ? 0x87 : B8 | 0x86, RAX, m);
    }
    return true;
}

static bool atomic(u32 i)
{
    u32 sz = i >> 30, rs = i >> 16 & 31, op = i >> 12 & 15, rt = i & 31, rn = i >> 5 & 31;
    if (op > 3 && op != 8 && op != 12) return false;
    M m = untag(rn, AT(gs(rn, RCX, true), 0));
    if (op == 12) {
        load_int(sz, 1, rt, m);
        return true;
    }
    if (op == 8) {
        mov(true, RAX, gm(rs, RAX));
        ins(sz == 1 ? 0x66 : 0, sz == 3, sz ? 0x87 : B8 | 0x86, RAX, m);
        fin_zx(sz, rt);
        return true;
    }
    if (op == 0) {
        mov(true, RAX, gm(rs, RAX));
        locked(sz, rt == 31 ? 1 : 0x0FC1, RAX, m);
        fin_zx(sz, rt);
        return true;
    }
    if (rt == 31) {
        mov(true, RAX, gm(rs, RAX));
        if (op == 1) not_(true, RAX);
        locked(sz, op == 1 ? 0x21 : op == 2 ? 0x31 : 0x09, RAX, m);
        return true;
    }
    static const u32 wide[4] = {0x0FB6, 0x0FB7, 0x8B, 0x8B};
    clobber();
    ins(0, sz == 3, wide[sz], RAX, m);
    u8 *again = p;
    mov(true, RDX, gm(rs, RDX));
    if (op == 1) vex(0, 2, true, 0, 0xF2, RDX, RDX, R(RAX));
    else alu(op == 2 ? XOR : OR, true, RDX, R(RAX));
    locked(sz, 0x0FB1, RDX, m);
    land8_back(short_jcc(CC_NE), again);
    fin_zx(sz, rt);
    return true;
}

static bool structure(u32 i)
{
    u32 rt = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, sz = i >> 10 & 3, q = i >> 30 & 1, load = i >> 22 & 1, size = 0;
    bool post = i >> 23 & 1, single = i >> 24 & 1;
    u32 b = gs(rn, RCX, true);
    if (!single) {
        static const u8 counts[16] = {[2] = 4, [6] = 3, [7] = 1, [8] = 2, [10] = 2};
        u32 op = i >> 12 & 15, n = counts[op], r2 = (rt + 1) & 31;
        if (!n || i >> 21 & 1 || (op == 8 && !q)) return false;
        M m = untag(rn, AT(b, 0)), second = m;
        size = n * (q ? 16 : 8);
        second.disp += 16;
        if (op == 8 && load) {
            v_mov(1, m);
            v_mov(2, second);
            v_unzip(sz, 0, 1, 2, false);
            v_mov(2, second);
            v_unzip(sz, 1, 1, 2, true);
            vfin(rt, 0);
            vfin(r2, 1);
        } else if (op == 8) {
            u32 x = vr(rt, 1), y = vr(r2, 2);
            v_sized(o_lo, sz, 0, x, R(y));
            v_op(2, 1, 0x7F, 0, 0, m);
            v_sized(o_hi, sz, 0, x, R(y));
            v_op(2, 1, 0x7F, 0, 0, second);
        } else {
            for (u32 k = 0; k < n; k++, m.disp += q ? 16 : 8) load ? v_load(3 + q, (rt + k) & 31, m) : v_store(3 + q, (rt + k) & 31, m);
        }
    } else {
        u32 op = i >> 13 & 7, s = i >> 12 & 1;
        if (i >> 21 & 1 || op & 1 || (op == 2 && sz & 1) || (op == 4 && sz && sz + s > 1)) return false;
        if (op == 6) {
            if (!load || s) return false;
            u32 t = vdst(rt);
            v_op(1, o_dup[sz].map, o_dup[sz].op, t, 0, untag(rn, AT(b, 0)));
            vfin_q(rt, t, q);
            size = 1 << sz;
        } else {
            u32 lg = op / 2 + (op == 4 && sz == 1), at = (q << 3 | s << 2 | sz) >> lg;
            M m = untag(rn, AT(b, 0));
            u32 d = vr(rt, 1), t = vdst(rt);
            if (load) {
                if (lg == 1) v_op(1, 1, 0xC4, t, d, m);
                else vex(1, 3, lg == 3, 0, lg ? 0x22 : 0x20, t, d, m);
                e8(at);
                vfin(rt, t);
            } else {
                vex(1, 3, lg == 3, 0, lg == 0 ? 0x14 : lg == 1 ? 0x15 : 0x16, d, 0, m), e8(at);
            }
            size = 1 << lg;
        }
    }
    if (post && rm == 31) bump(rn, b, size);
    else if (post) alu(ADD, true, b = gs(rn, RCX, true), gm(rm, RDX)), fin_sp(rn, b);
    return true;
}

static bool mem(u32 i)
{
    if ((i & 0xBE000000) == 0x0C000000) return structure(i);
    u32 rn = i >> 5 & 31, rt = i & 31, sz = i >> 30;
    if ((i & 0x3F000000) == 0x08000000) return exclusive(i);
    if ((i & 0x3B000000) == 0x18000000) {
        if (sz == 3) return !(i >> 26 & 1);
        imm(RCX, pc + (u64)offset19(i));
        if (i >> 26 & 1) v_load(sz + 2, rt, AT(RCX, 0));
        else load_int(sz == 2 ? 2 : sz + 2, sz == 2 ? 2 : 1, rt, AT(RCX, 0));
        return true;
    }
    if ((i & 0x3A000000) == 0x28000000) return pair(i);
    u32 lg = i >> 26 & 1 && i >> 23 & 1 ? 4 : sz;
    if ((i & 0x3B000000) == 0x39000000) {
        access(i, untag(rn, AT(gs(rn, RCX, true), (i >> 10 & 0xFFF) << lg)));
        return true;
    }
    if ((i & 0x3B000000) != 0x38000000) return false;
    if (!(i >> 21 & 1)) {
        u32 mode = i >> 10 & 3, b = gs(rn, RCX, true);
        i64 off = sext(i >> 12 & 511, 9);
        bool same = mode & 1 && !(i >> 26 & 1) && rt == rn && rn != 31;
        if (same) return false;
        access(i, untag(rn, AT(b, mode == 1 ? 0 : off)));
        if (mode & 1) bump(rn, b, off);
        return true;
    }
    if ((i >> 10 & 3) == 2) {
        u32 opt = i >> 13 & 7, s = i >> 12 & 1 ? lg : 0, rm = i >> 16 & 31, x = RDX;
        if (opt == 2) mov(false, RDX, gm(rm, RDX));
        else if (opt == 6) ins(0, true, 0x63, RDX, gm(rm, RDX));
        else x = g(rm, RDX, true);
        if (s == 4) lea(true, RDX, ATX(x, x, 0, 0)), x = RDX, s = 3;
        access(i, untag(rn, ATX(gs(rn, RCX, true), x, s, 0)));
        return true;
    }
    return !(i >> 26 & 1) && !(i >> 10 & 3) && atomic(i);
}

static u32 first_use(void)
{
    for (u64 at = pc + 4; at < B->hi && at < pc + 32; at += 4) {
        u32 i = code_at(at);
        if ((i & 0xFF000010) == 0x54000000) return i & 15;
        if ((i & 0x1FE00000) == 0x1A800000 || (i & 0x1FE00000) == 0x1A400000 || (i & 0xFF200400) == 0x1E200400) return i >> 12 & 15;
    }
    return 0;
}

static void v_insert(u32 lg, u32 d, u32 a, u32 gpr, u32 at);
static void v_extract(u32 lg, u32 gpr, u32 n, u32 at);

static u32 scalar_dst(u32 rd, u32 a, u32 b, u32 c)
{
    return vmap[rd] && rd != a && rd != b && rd != c ? (u32)vmap[rd] : 0;
}

static bool fp_cond_compare(u32 i)
{
    u32 rn = i >> 5 & 31, rm = i >> 16 & 31, dbl = i >> 22 & 3, cond = i >> 12 & 15, extra;
    if (cond >= 14) return false;
    u32 cc = cc_for(cond, &extra);
    fl = F_SAVED;
    u8 *skip = cond_skip(cc, extra);
    v_op(dbl, 1, 0x2E, vr(rn, 0), 0, vm(rm));
    fl = F_FLOAT;
    save_flags(false);
    load_flags();
    cond_else(skip, i & 15);
    return true;
}

static bool fp_scalar(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, dbl = i >> 22 & 3, lo = i >> 10 & 3, pf = dbl ? 3 : 2;
    bool w = i >> 31;
    if (!(i >> 21 & 1)) return false;
    if (!(i >> 10 & 63)) {
        u32 k = i >> 16 & 31;
        if (w && dbl == 2 && k >= 14 && k <= 15) {
            if (k == 15) v_insert(3, vdst(rd), vr(rd, 1), g(rn, RAX, true), 1), vfin(rd, vdst(rd));
            else if (rd != 31) v_extract(3, dst(rd), rn, 1), fin(rd, dst(rd));
            return true;
        }
        if (dbl > 1 || (w != (dbl == 1) && k >= 6 && k <= 7)) return false;
        if (k == 7) {
            u32 t = vdst(rd);
            vex(1, 1, w, 0, 0x6E, t, 0, gm(rn, RAX));
            vfin_s(rd, t, dbl, true);
        } else if (k == 6) {
            if (rd == 31) return true;
            u32 t = dst(rd);
            if (vmap[rn]) vex(1, 1, w, 0, 0x7E, (u32)vmap[rn], 0, R(t));
            else mov(w, t, ST(v[rn]));
            fin(rd, t);
        } else if (k == 2 || (k == 3 && !w)) {
            M s = gm(rn, RAX);
            if (k == 3) mov(false, RAX, s), s = R(RAX), w = true;
            v_zero(0);
            vex(pf, 1, w, 0, 0x2A, 0, 0, s);
            vfin_s(rd, 0, dbl, true);
        } else if (k == 3 && !dbl) {
            mov(true, RAX, gm(rn, RAX));
            v_zero(0);
            test(true, RAX, R(RAX));
            u8 *big = short_jcc(CC_S);
            vex(pf, 1, true, 0, 0x2A, 0, 0, R(RAX));
            u8 *done = short_jmp();
            land8(big);
            mov(true, RDX, R(RAX));
            shift_i(SHR, true, RAX, 1);
            alu_i(AND, false, R(RDX), 1);
            alu(OR, true, RAX, R(RDX));
            vex(pf, 1, true, 0, 0x2A, 0, 0, R(RAX));
            v_op(pf, 1, 0x58, 0, 0, R(0));
            land8(done);
            vfin_s(rd, 0, dbl, true);
        } else if (k == 3) {
            vex(1, 1, true, 0, 0x6E, 1, 0, gm(rn, RAX));
            v_from_int(0, R(1), true, true);
            vfin_s(rd, 0, true, false);
        } else if ((k & 6) == 0) {
            static const u8 round[] = {8, 10, 9};
            bool uns = k & 1;
            M s = vm(rn);
            if (k < 0x18) v_imm(0x0A + dbl, 0, 0, s, round[k >> 3]), s = R(0);
            vex(pf, 1, w || uns, 0, 0x2C, RAX, 0, s);
            if (!uns) {
            } else if (w) {
                test(true, RAX, R(RAX));
                slow_when(CC_S);
            } else {
                mov(false, RDX, R(RAX));
                alu(CMP, true, RDX, R(RAX));
                slow_when(CC_NE);
            }
            fin(rd, RAX);
        } else {
            return false;
        }
        return true;
    }
    if ((i & 0xFFFFFC00) == 0x1EE24000) {
        v_keep(1, 0, vr(rn, 1));
        v_op(1, 2, 0x13, 0, 0, R(0));
        vfin_s(rd, 0, false, true);
        return true;
    }
    if (w || dbl > 1) return false;
    if (lo == 3) {
        u32 extra, cond = i >> 12 & 15;
        if (cond >= 14) return false;
        u32 cc = cc_for(cond, &extra);
        M n = vm(rn), m = vm(rm);
        vmap[rm] ? vex(1, 1, true, 0, 0x7E, (u32)vmap[rm], 0, R(RAX)) : mov(true, RAX, m);
        vmap[rn] ? vex(1, 1, true, 0, 0x7E, (u32)vmap[rn], 0, R(RCX)) : mov(true, RCX, n);
        if (extra == AND_ORDERED) {
            cmov(CC_NE, true, RCX, R(RAX));
            cmov(CC_P, true, RCX, R(RAX));
            mov(true, RAX, R(RCX));
        } else {
            cmov(cc, true, RAX, R(RCX));
            if (extra) cmov(CC_P, true, RAX, R(RCX));
        }
        u32 t = vdst(rd);
        vex(1, 1, dbl, 0, 0x6E, t, 0, R(RAX));
        vfin_s(rd, t, dbl, true);
        return true;
    }
    if (lo == 1) return fp_cond_compare(i);
    if (lo == 2) {
        static const u8 ops[] = {0x59, 0x5E, 0x58, 0x5C};
        u32 op = i >> 12 & 15;
        if (op > 8) return false;
        if (op == 8) {
            v_op(pf, 1, 0x59, 0, vr(rn, 1), vm(rm));
            v_op(0, 1, 0x57, 0, 0, ST(k[dbl ? K_SIGN1 : K_SIGN1S]));
            vfin_s(rd, 0, dbl, is_clean(rn, dbl));
            return true;
        }
        if (op > 3) return fp_same(0x0E20F400 | (op & 1) << 23 | (i & 0x5F03FF), true);
        u32 t = scalar_dst(rd, rn, rm, rn);
        v_op(pf, 1, ops[op], t, vr(rn, 1), vm(rm));
        vfin_s(rd, t, dbl, is_clean(rn, dbl));
        return true;
    }
    if ((i >> 10 & 7) == 4) {
        Cpu c = {};
        simd_step(&c, i);
        u32 t = vdst(rd);
        imm(RAX, c.v[rd].d[0]);
        vex(1, 1, true, 0, 0x6E, t, 0, R(RAX));
        vfin_s(rd, t, dbl, true);
        return true;
    }
    if ((i >> 10 & 15) == 8) {
        u32 use = first_use();
        bool swap = use < 14 && 0x33C >> use & 1, zero = i >> 3 & 1;
        fl = F_SAVED;
        u32 a = vr(rn, 0);
        M b = vm(rm);
        if (zero) v_zero(1), b = R(1);
        if (swap) v_op(dbl, 1, 0x2E, b.base < 0 ? (u32)b.index : vr(rm, 1), 0, R(a));
        else v_op(dbl, 1, 0x2E, a, 0, b);
        fl = need() ? swap ? F_SWAPPED : F_FLOAT : F_SAVED;
        return true;
    }
    if ((i >> 10 & 31) != 16) return false;
    u32 op = i >> 15 & 63, t = vdst(rd), a;
    switch (op) {
    case 0:
        if (dbl) v_op(2, 1, 0x7E, t, 0, vm(rn));
        else a = vr(rn, 1), v_imm(0x21, t, a, R(a), 14);
        vfin_s(rd, t, dbl, true);
        return true;
    case 1:
        v_op(1, 1, 0xDB, t, vr(rn, 1), ST(k[dbl ? K_ABS1 : K_ABS1S]));
        vfin_s(rd, t, dbl, true);
        return true;
    case 2: {
        bool clean = is_clean(rn, dbl);
        v_op(1, 1, 0xEF, t, vr(rn, 1), ST(k[dbl ? K_SIGN1 : K_SIGN1S]));
        vfin_s(rd, t, dbl, clean);
        return true;
    }
    case 3: {
        a = vr(rn, 1);
        t = scalar_dst(rd, rn, rn, rn);
        v_op(pf, 1, 0x51, t, a, R(a));
        vfin_s(rd, t, dbl, is_clean(rn, dbl));
        return true;
    }
    case 4: case 5: {
        if (op - 4 == dbl) return false;
        v_zero(0);
        v_op(pf, 1, 0x5A, 0, 0, vm(rn));
        vfin_s(rd, 0, !dbl, true);
        return true;
    }
    case 7:
        if (dbl) return false;
        a = vr(rn, 1);
        if (!is_clean(rn, false)) v_imm(0x21, 1, a, R(a), 14), a = 1;
        v_imm(0x1D, a, 0, R(0), 4);
        vfin_s(rd, 0, false, true);
        return true;
    case 12: return fp_misc(0x2E218800 | dbl << 22 | rn << 5 | rd, true);
    case 8: case 9: case 10: case 11: case 14: case 15: {
        static const u8 round[] = {8, 10, 9, 11, 0, 0, 4, 4};
        v_zero(0);
        v_imm(0x0A + dbl, 0, 0, vm(rn), round[op - 8]);
        vfin_s(rd, 0, dbl, true);
        return true;
    }
    }
    return false;
}

static bool fp_fused(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, ra = i >> 10 & 31, dbl = i >> 22 & 3;
    static const u8 ops[] = {0xA9, 0xAD, 0xAF, 0xAB};
    if (dbl > 1) return false;
    u32 op = ops[(i >> 21 & 1) << 1 | (i >> 15 & 1)];
    bool keeps = is_clean(rd, dbl);
    if (rd == ra && vmap[rd] && (keeps || (!is_clean(rn, dbl) && !is_clean(rm, dbl)))) {
        vex(1, 2, dbl, 0, op + 16, (u32)vmap[rd], vr(rn, 1), vm(rm));
        vfin_s(rd, (u32)vmap[rd], dbl, keeps);
        return true;
    }
    if (!is_clean(rn, dbl) && is_clean(rm, dbl)) {
        u32 n = rn;
        rn = rm, rm = n;
    }
    bool clean = is_clean(rn, dbl);
    v_mov(0, vm(rn));
    vex(1, 2, dbl, 0, op, 0, vr(rm, 1), vm(ra));
    vfin_s(rd, 0, dbl, clean);
    return true;
}

static void pairwise(const Op *f, u32 sz, u32 rd, u32 rn, u32 rm, bool q)
{
    u32 a = vr(rn, 1), b = vr(rm, 2);
    if (!q) v_op(1, 1, 0x6C, 1, a, R(b)), a = b = 1;
    v_unzip(sz, 0, a, b, false);
    if (b == 2) b = vr(rm, 2);
    v_unzip(sz, 1, a, b, true);
    v_sized(f, sz, 0, 0, R(1));
    vfin_q(rd, 0, q);
}

static bool three_same(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, sz = i >> 22 & 3, op = i >> 11 & 31, u = i >> 29 & 1, q = i >> 30 & 1, t = vdst(rd);
    if (op == 3) {
        static const u8 ops[8] = {0xDB, 0xDF, 0xEB, 0, 0xEF};
        u32 k = u << 2 | sz;
        if (k == 1) v_op(1, 1, 0xDF, t, vr(rm, 1), vm(rn));
        else if (k == 2 && rn == rm) v_mov(t, vm(rn));
        else if (k < 5 && k != 3) v_op(1, 1, ops[k], t, vr(rn, 1), vm(rm));
        else if (k == 3) v_ones(0), v_op(1, 1, 0xEF, 0, 0, vm(rm)), v_op(1, 1, 0xEB, t, 0, vm(rn));
        else {
            u32 mask = k == 5 ? rd : rm, on = k == 6 ? rn : k == 5 ? rn : rd, off = k == 7 ? rn : k == 5 ? rm : rd;
            u32 m = vr(mask, 2);
            v_op(1, 1, 0xDF, 0, m, vm(off));
            v_op(1, 1, 0xDB, 1, m, vm(on));
            v_op(1, 1, 0xEB, t, 0, R(1));
        }
        vfin_q(rd, t, q);
        return true;
    }
    if (op >= 24) return fp_same(i, false);
    u32 a = vr(rn, 1);
    M b = vm(rm);
    bool ok;
    switch (op | u << 5) {
    case 1: case 5: case 33: case 37:
        if (sz == 2 && op == 1 && !u) {
            v_op(1, 1, 0xFE, 0, a, b);
            v_op(1, 1, 0xEF, 2, 0, R(a));
            v_op(1, 1, 0xEF, 3, 0, b);
            v_op(1, 1, 0xDB, 2, 2, R(3));
            v_shift(0x72, 4, 3, 0, 31);
            v_op(1, 1, 0xEF, 3, 3, ST(k[K_SIGN_S]));
            vex(1, 3, false, 0, 0x4A, t, 0, R(3)), e8(2 << 4);
            ok = true;
            break;
        }
        if (sz > 1) return false;
        v_op(1, 1, (op == 1 ? 0xDC : 0xD8) + (u ? 0 : 0x10) + sz, t, a, b);
        ok = true;
        break;
    case 54:
        if (sz != 1) return false;
        round_product(t, a, b);
        ok = true;
        break;
    case 34:
        if (sz > 1) return false;
        v_op(1, 1, sz ? 0xE3 : 0xE0, t, a, b);
        ok = true;
        break;
    case 8: case 40: {
        if (sz < 2) return false;
        bool wide = sz == 3;
        u32 n = vr(rm, 2);
        v_zero(3);
        v_op(1, 1, sz == 3 ? 0xFB : 0xFA, 0, 3, R(n));
        if (wide) v_shift(0x73, 6, 0, 0, 56), v_shift(0x73, 2, 0, 0, 56), v_shift(0x73, 6, 3, n, 56), v_shift(0x73, 2, 3, 3, 56);
        else v_shift(0x72, 6, 0, 0, 24), v_shift(0x72, 2, 0, 0, 24), v_shift(0x72, 6, 3, n, 24), v_shift(0x72, 2, 3, 3, 24);
        if (u) {
            vex(1, 2, wide, 0, 0x45, 0, a, R(0));
            vex(1, 2, wide, 0, 0x47, 3, a, R(3));
            v_op(1, 1, 0xEB, t, 0, R(3));
        } else {
            if (wide) return false;
            v_op(1, 2, 0x46, 0, a, R(0));
            v_op(1, 2, 0x47, 3, a, R(3));
            v_shift(0x72, 6, 2, n, 24);
            vex(1, 3, false, 0, 0x4A, t, 3, R(0)), e8(2 << 4);
        }
        ok = true;
        break;
    }
    case 14: case 46: case 15: case 47: {
        if (sz == 3) return false;
        u32 o = vr(rm, 2);
        v_sized(u ? o_umax : o_smax, sz, 0, a, R(o));
        v_sized(u ? o_umin : o_smin, sz, 3, a, R(o));
        v_sized(o_sub, sz, 0, 0, R(3));
        if (op == 15) v_sized(o_add, sz, 0, 0, vm(rd));
        vfin_q(rd, 0, q);
        return true;
    }
    case 18: case 50:
        if (!v_sized(o_mul, sz, 0, a, b)) return false;
        ok = v_sized(u ? o_sub : o_add, sz, t, vr(rd, 1), R(0));
        break;
    case 23:
        if (sz == 3 && !q) return false;
        pairwise(o_add, sz, rd, rn, rm, q);
        return true;
    case 20: case 52: case 21: case 53:
        if (sz == 3) return false;
        pairwise(op == 20 ? u ? o_umax : o_smax : u ? o_umin : o_smin, sz, rd, rn, rm, q);
        return true;
    case 6: ok = v_sized(o_gt, sz, t, a, b); break;
    case 7:
        if (sz == 3) {
            v_sized(o_gt, sz, 0, vr(rm, 2), R(a));
            v_invert(t, 0);
            ok = true;
            break;
        }
        v_sized(o_smax, sz, 0, a, b);
        ok = v_sized(o_eq, sz, t, 0, R(a));
        break;
    case 38:
        if (sz == 3) {
            v_op(1, 1, 0xEF, 0, a, ST(k[K_SIGN_D]));
            v_mov(2, ST(k[K_SIGN_D]));
            v_op(1, 1, 0xEF, 2, 2, b);
            ok = v_sized(o_gt, sz, t, 0, R(2));
            break;
        }
        v_sized(o_umin, sz, 0, a, b);
        v_sized(o_eq, sz, 0, 0, R(a));
        v_ones(2);
        v_op(1, 1, 0xEF, t, 0, R(2));
        ok = true;
        break;
    case 39:
        if (sz == 3) {
            v_op(1, 1, 0xEF, 0, a, ST(k[K_SIGN_D]));
            v_mov(2, ST(k[K_SIGN_D]));
            v_op(1, 1, 0xEF, 2, 2, b);
            v_sized(o_gt, sz, 0, 2, R(0));
            v_invert(t, 0);
            ok = true;
            break;
        }
        v_sized(o_umax, sz, 0, a, b);
        ok = v_sized(o_eq, sz, t, 0, R(a));
        break;
    case 12: ok = v_sized(o_smax, sz, t, a, b); break;
    case 44: ok = v_sized(o_umax, sz, t, a, b); break;
    case 13: ok = v_sized(o_smin, sz, t, a, b); break;
    case 45: ok = v_sized(o_umin, sz, t, a, b); break;
    case 16: ok = v_sized(o_add, sz, t, a, b); break;
    case 48: ok = v_sized(o_sub, sz, t, a, b); break;
    case 17:
        v_op(1, 1, 0xDB, 0, a, b);
        v_zero(2);
        v_sized(o_eq, sz, 0, 0, R(2));
        v_ones(2);
        v_op(1, 1, 0xEF, t, 0, R(2));
        ok = true;
        break;
    case 49: ok = v_sized(o_eq, sz, t, a, b); break;
    case 19: ok = v_sized(o_mul, sz, t, a, b); break;
    default: return false;
    }
    if (ok) vfin_q(rd, t, q);
    return ok;
}

static void v_insert(u32 lg, u32 d, u32 a, u32 gpr, u32 at)
{
    if (lg == 1) v_op(1, 1, 0xC4, d, a, R(gpr));
    else vex(1, 3, lg == 3, 0, lg ? 0x22 : 0x20, d, a, R(gpr));
    e8(at);
}

static void v_extract(u32 lg, u32 gpr, u32 n, u32 at)
{
    static const u32 wide[4] = {0x0FB6, 0x0FB7, 0x8B, 0x8B};
    if (!vmap[n]) {
        M m = ST(v[n]);
        m.disp += (i32)(at << lg);
        ins(0, lg == 3, wide[lg], gpr, m);
        return;
    }
    if (!at && lg > 1) vex(1, 1, lg == 3, 0, 0x7E, (u32)vmap[n], 0, R(gpr));
    else vex(1, 3, lg == 3, 0, lg == 0 ? 0x14 : lg == 1 ? 0x15 : 0x16, (u32)vmap[n], 0, R(gpr)), e8(at);
}

static bool copy(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, i5 = i >> 16 & 31, op = i >> 11 & 15, q = i >> 30 & 1, lg = 0, t = vdst(rd);
    if (!(i5 & 15)) return false;
    while (!(i5 >> lg & 1)) lg++;
    u32 at = i5 >> (lg + 1);
    if (i >> 29 & 1) {
        u32 from = (i >> 11 & 15) >> lg;
        if (lg == 3) {
            u32 d = vr(rd, 1), n = vr(rn, 2);
            at ? v_op(1, 1, 0xC6, t, d, R(n)), e8(from << 1) : (v_op(1, 1, 0xC6, t, n, R(d)), e8(from | 2));
            vfin(rd, t);
            return true;
        }
        v_extract(lg, RAX, rn, from);
        v_insert(lg, t, vr(rd, 1), RAX, at);
        vfin(rd, t);
        return true;
    }
    switch (op) {
    case 0:
        v_dup(lg, t, rn, at);
        vfin_q(rd, t, q);
        return true;
    case 1:
        vex(1, 1, lg == 3, 0, 0x6E, 0, 0, gm(rn, RAX));
        v_op(1, o_dup[lg].map, o_dup[lg].op, t, 0, R(0));
        vfin_q(rd, t, q);
        return true;
    case 3: {
        u32 d = vr(rd, 1);
        v_insert(lg, t, d, g(rn, RAX, true), at);
        vfin(rd, t);
        return true;
    }
    case 5: case 7: {
        if (op == 5 && lg == 3) return false;
        u32 r = dst(rd);
        v_extract(lg, r, rn, at);
        if (op == 5) ins(0, q, lg == 0 ? B8 | 0x0FBE : lg == 1 ? 0x0FBF : 0x63, r, R(r));
        fin(rd, r);
        return true;
    }
    }
    return false;
}

static void narrow(u32 sz, u32 rd, u32 s, bool high)
{
    u32 t = high ? 0 : vdst(rd);
    v_op(1, 2, 0, t, s, ST(k[K_LOW8 + sz]));
    if (high) v_op(1, 1, 0x6C, 0, vr(rd, 1), R(0));
    vfin(rd, t);
    if (!high) zero_d |= BIT32(rd);
}

static bool shift_imm(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, op = i >> 11 & 31, u = i >> 29 & 1, q = i >> 30 & 1, n = i >> 16 & 127, lg = 31 - _lzcnt_u32(n >> 3), t = vdst(rd);
    u32 left = n - (8u << lg), right = (16u << lg) - n;
    static const u8 by[4] = {0, 0x71, 0x72, 0x73};
    switch (op) {
    case 0: case 2: {
        u32 d = op ? 0 : t, s = vr(rn, 1);
        if (!lg) v_gf(d, s, (u ? K_SHR : K_SAR) + right - 1);
        else if (lg == 3 && !u) v_sar64(d, s, right);
        else v_shift(by[lg], u ? 2 : 4, d, s, right);
        if (op) v_sized(o_add, lg, t, vr(rd, 1), R(0));
        vfin_q(rd, t, q);
        return true;
    }
    case 10:
        if (u && left) {
            u32 d = vr(rd, 1), hole = (8u << lg) - left;
            if (!lg) v_gf(2, d, K_SHL + hole), v_gf(2, 2, K_SHR + hole - 1), v_gf(0, vr(rn, 1), K_SHL + left);
            else v_shift(by[lg], 6, 2, d, hole), v_shift(by[lg], 2, 2, 2, hole), v_shift(by[lg], 6, 0, vr(rn, 1), left);
            v_op(1, 1, 0xEB, t, 0, R(2));
            vfin_q(rd, t, q);
            return true;
        }
        if (!lg) v_gf(t, vr(rn, 1), K_SHL + left);
        else v_shift(by[lg], 6, t, vr(rn, 1), left);
        vfin_q(rd, t, q);
        return true;
    case 16:
        if (u || lg > 2) return false;
        v_shift(by[lg + 1], 2, 0, vr(rn, 1), right);
        narrow(lg, rd, 0, q);
        return true;
    case 20: {
        if (lg > 2) return false;
        v_widen(u, lg, t, vm(rn), q);
        if (left) v_shift(by[lg + 1], 6, t, t, left);
        vfin(rd, t);
        return true;
    }
    }
    return false;
}

static bool two_misc(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, sz = i >> 22 & 3, op = (i >> 12 & 31) | (i >> 24 & 32), q = i >> 30 & 1, t = vdst(rd), a;
    if (op > 52 || (op & 31) > 20 || (sz > 1 && (op & 31) >= 12 && (op & 31) <= 15)) return fp_misc(i, false);
    switch (op) {
    case 0: case 32: case 1: {
        static const u8 rev[3][3] = {{K_REV64, K_REV64H, 0}, {K_REV32, K_REV32H, 0}, {K_REV16}};
        u32 k = op == 1 ? 2 : op >> 5;
        if (!k && sz == 2) v_op(1, 1, 0x70, t, 0, vm(rn)), e8(0xB1);
        else if (sz > 1 - (k == 2)) return false;
        else v_op(1, 2, 0, t, vr(rn, 1), ST(k[rev[k][sz]]));
        break;
    }
    case 5:
        if (sz) return false;
        a = vr(rn, 1);
        v_op(1, 1, 0xDB, 0, a, ST(k[K_NIBBLE]));
        v_shift(0x71, 2, 2, a, 4);
        v_op(1, 1, 0xDB, 2, 2, ST(k[K_NIBBLE]));
        v_mov(3, ST(k[K_COUNT]));
        v_op(1, 2, 0, 0, 3, R(0));
        v_op(1, 2, 0, 2, 3, R(2));
        v_op(1, 1, 0xFC, t, 0, R(2));
        break;
    case 37:
        if (sz > 1) return false;
        if (sz == 1) {
            v_mov(0, vm(rn));
            vex(1, 3, true, 0, 0xCE, t, 0, ST(k[K_BITS])), e8(0);
        } else {
            v_ones(0);
            v_op(1, 1, 0xEF, t, 0, vm(rn));
        }
        break;
    case 8: v_zero(0), v_sized(o_gt, sz, t, vr(rn, 1), R(0)); break;
    case 9: v_zero(0), v_sized(o_eq, sz, t, 0, vm(rn)); break;
    case 10: v_zero(0), v_sized(o_gt, sz, t, 0, vm(rn)); break;
    case 40: v_zero(0), v_sized(o_gt, sz, 0, 0, vm(rn)), v_invert(t, 0); break;
    case 41: v_zero(0), v_sized(o_gt, sz, 0, vr(rn, 1), R(0)), v_invert(t, 0); break;
    case 34: case 2: case 38: case 6: {
        bool uns = op & 32;
        if (sz == 3 || (!uns && (sz != 1 || op == 6))) return false;
        a = vr(rn, 1);
        if (!sz) {
            v_op(1, 2, 0x04, 0, a, ST(k[K_ONES]));
        } else if (!uns) {
            v_shift(0x72, 6, 0, a, 16), v_shift(0x72, 4, 0, 0, 16);
            v_shift(0x72, 4, 2, a, 16);
            v_op(1, 1, 0xFE, 0, 0, R(2));
        } else {
            v_zero(0);
            v_imm(sz == 1 ? 0x0E : 0x02, 0, a, R(0), 0xAA);
            v_shift(0x71 + sz, 2, 2, a, 8u << sz);
            v_sized(o_add, sz + 1, 0, 0, R(2));
        }
        if (op & 4) v_sized(o_add, sz + 1, 0, 0, vm(rd));
        vfin_q(rd, 0, q);
        return true;
    }
    case 51:
        if (sz == 3) return false;
        v_widen(true, sz, 0, vm(rn), q);
        v_shift(0x71 + sz, 6, t, 0, 8u << sz);
        vfin(rd, t);
        return true;
    case 43: v_zero(0), v_sized(o_sub, sz, t, 0, vm(rn)); break;
    case 11:
        if (sz == 3) return false;
        v_op(1, 2, o_abs[sz].op, t, 0, vm(rn));
        break;
    case 20: case 50: case 52:
        if (sz > 1) return false;
        a = vr(rn, 1);
        if (op == 52) {
            v_ones(3);
            v_shift(0x71 + sz, 2, 3, 3, 8u << sz);
            v_sized(o_umin, sz + 1, 0, a, R(3));
            a = 0;
        }
        v_zero(2);
        v_op(1, sz && op != 20 ? 2 : 1, op == 20 ? sz ? 0x6B : 0x63 : sz ? 0x2B : 0x67, 0, a, R(2));
        if (q) v_op(1, 1, 0x6C, 0, vr(rd, 1), R(0));
        vfin(rd, 0);
        if (!q) zero_d |= BIT32(rd);
        return true;
    case 18:
        if (sz == 3) return false;
        narrow(sz, rd, vr(rn, 0), q);
        return true;
    default: return false;
    }
    vfin_q(rd, t, q);
    return true;
}

static bool permute(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, sz = i >> 22 & 3, op = i >> 12 & 7, q = i >> 30 & 1, t = vdst(rd);
    if (sz == 3) op = op & 4 ? 7 : 3;
    if (sz == 3 && !q) return false;
    if (op == 3 || op == 7) {
        v_sized(op == 7 && q ? o_hi : o_lo, sz, t, vr(rn, 1), vm(rm));
        if (op == 7 && !q) v_shift(0x73, 3, t, t, 8);
    } else if (op == 1 || op == 5) {
        u32 a = vr(rn, 1), b = vr(rm, 2);
        if (!q) v_op(1, 1, 0x6C, 1, a, R(b)), a = b = 1;
        v_unzip(sz, 0, a, b, op == 5), t = 0;
    } else {
        u32 a = vr(rn, 1), b = vr(rm, 2), bits = 8u << sz;
        bool odd = op == 6;
        if (odd) v_shift(0x71 + sz, 2, 0, a, bits), a = 0;
        else v_shift(0x71 + sz, 6, 3, b, bits), b = 3;
        if (sz) {
            v_imm(sz == 1 ? 0x0E : 0x02, t, a, R(b), 0xAA);
        } else {
            v_ones(odd ? 3 : 0);
            v_shift(0x71, odd ? 6 : 2, odd ? 3 : 0, odd ? 3 : 0, 8);
            v_op(1, 1, 0xDB, odd ? 3 : 0, odd ? 3 : 0, R(odd ? b : a));
            v_op(1, 1, 0xEB, t, 0, R(3));
        }
    }
    vfin_q(rd, t, q);
    return true;
}

static bool simd(u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, q = i >> 30 & 1, t = vdst(rd);
    if ((i & 0x7F000000) == 0x1F000000) return fp_fused(i);
    if ((i & 0x7F000000) == 0x1E000000) return fp_scalar(i);
    if ((i & 0xDE000000) == 0x5E000000) {
        u32 j = i & ~BIT32(30), sz = i >> 22 & 3, op = i >> 11 & 31;
        if (crypto(i)) return true;
        if ((i & 0xFFE0FC00) == 0x5E000400) {
            u32 i5 = i >> 16 & 31, lg = 0;
            if (!(i5 & 15)) return false;
            while (!(i5 >> lg & 1)) lg++;
            M m = v_lane(lg, 0, rn, i5 >> (lg + 1));
            if (m.base >= 0) {
                v_load(lg, rd, m);
            } else {
                v_keep(lg, t, (u32)m.index);
                vfin(rd, t);
                zero_d |= BIT32(rd);
                if (lg < 3) zero_s |= BIT32(rd);
            }
            return true;
        }
        if ((i & 0x01200400) == 0x00200400) return op >= 24 ? (op == 28 || op == 29 || (op == 26 && i >> 29 & i >> 23 & 1)) && fp_same(j, true) : sz == 3 && op != 3 && op != 23 && op != 2 && three_same(j);
        if ((i & 0x013E0C00) == 0x00200800) {
            op = i >> 12 & 31;
            return op > 20 || (sz > 1 && op >= 12 && op <= 15) ? fp_misc(j, true) : sz == 3 && (op == 8 || op == 9 || op == 10 || (op == 11 && i >> 29 & 1)) && two_misc(j);
        }
        if ((i & 0xFFFFFC00) == 0x5EF1B800) {
            u32 a = vr(rn, 1);
            v_shuf(0, R(a), 0x4E);
            v_op(1, 1, 0xD4, t, 0, R(a));
            vfin_q(rd, t, false);
            return true;
        }
        if ((i & 0xFFBFFC00) == 0x7E30D800) {
            u32 dbl = i >> 22 & 1, a = vr(rn, 1);
            v_shuf(0, R(a), dbl ? 0x4E : 0xB1);
            v_op(2 + dbl, 1, 0x58, 0, a, R(0));
            vfin_s(rd, 0, dbl, false);
            return true;
        }
        if ((i & 0x01800400) == 0x01000400) return i >> 22 & 1 && (op == 0 || op == 2 || op == 10) && shift_imm(j);
        if ((i & 0x01000400) == 0x01000000) return by_element(j, true);
        return false;
    }
    if ((i & 0xFF3E0C00) == 0x4E280800) return crypto(i);
    if ((i & 0x9F200400) == 0x0E200400) return three_same(i);
    if ((i & 0x9F200C00) == 0x0E200000) return three_diff(i);
    if ((i & 0x9F3E0C00) == 0x0E300800) return across(i);
    if ((i & 0x9F000400) == 0x0F000000) return by_element(i, false);
    if ((i & 0x9FE08400) == 0x0E000400) return copy(i);
    if ((i & 0x9FF80400) == 0x0F000400) {
        u32 cm = i >> 12 & 15;
        if (i >> 11 & 1) return false;
        bool merge = cm & 1 && cm < 12, clear = merge && i >> 29 & 1;
        Cpu c = {};
        if (clear) c.v[rd].d[0] = c.v[rd].d[1] = ~0ull;
        if (!simd_step(&c, i)) return false;
        V v = c.v[rd];
        if (merge) {
            imm(RAX, v.d[0]);
            vex(1, 1, true, 0, 0x6E, 0, 0, R(RAX));
            if (q) v_op(1, 1, 0x6C, 0, 0, R(0));
            v_op(1, 1, clear ? 0xDB : 0xEB, t, 0, vm(rd));
            vfin_q(rd, t, q);
            return true;
        }
        if (!v.d[0]) {
            v_zero(t);
        } else if (v.d[0] == ~0ull && q) {
            v_ones(t);
        } else {
            imm(RAX, v.d[0]);
            vex(1, 1, true, 0, 0x6E, t, 0, R(RAX));
            if (q) v_op(1, 1, 0x6C, t, t, R(t));
        }
        vfin(rd, t);
        if (!v.d[1]) zero_d |= BIT32(rd);
        if (!v.d[1] && !(v.d[0] >> 32)) zero_s |= BIT32(rd);
        return true;
    }
    if ((i & 0x9F800400) == 0x0F000400) return shift_imm(i);
    if ((i & 0x9F3E0C00) == 0x0E200800) return two_misc(i);
    if ((i & 0xBFE08400) == 0x2E000000) {
        u32 by = i >> 11 & 15;
        if (q) {
            v_imm(0x0F, t, vr(rm, 1), vm(rn), by);
        } else {
            v_op(1, 1, 0x6C, 0, vr(rn, 1), vm(rm));
            v_shift(0x73, 3, t, 0, by);
        }
        vfin_q(rd, t, q);
        return true;
    }
    if ((i & 0xBF208C00) == 0x0E000800) return permute(i);
    if ((i & 0xBFE0FC00) == 0x0E000000) {
        v_mov(0, ST(k[K_TABLE]));
        v_op(1, 1, 0xDC, 0, 0, vm(rm));
        v_op(1, 2, 0, t, vr(rn, 1), R(0));
        vfin_q(rd, t, q);
        return true;
    }
    if ((i & 0xBFE0FC00) == 0x0E002000) {
        u32 s = vr(rm, 2);
        v_op(1, 1, 0xDC, 0, s, ST(k[K_TABLE]));
        v_op(1, 2, 0, 0, vr(rn, 1), R(0));
        v_op(1, 1, 0xEF, 3, s, ST(k[K_SIXTEEN]));
        v_op(1, 1, 0xDC, 3, 3, ST(k[K_TABLE]));
        v_op(1, 2, 0, 3, vr((rn + 1) & 31, 1), R(3));
        v_op(1, 1, 0xEB, t, 0, R(3));
        vfin_q(rd, t, q);
        return true;
    }
    return false;
}

static void jump_to(u64 to, u8 *from)
{
    u32 k = (u32)((to - B->pc) / 4);
    if (label(to)) edge(k, to);
    if ((label(to) || to == B->pc) && at_label[k]) patch32(from, at_label[k]);
    else tail(from, to, X_LINK);
}

static void poll(void)
{
    alu_i(CMP, false, ST(irq), 0);
    tail(jcc(CC_NE), pc, X_POLL);
}

static void branch_if(u32 cc, u64 to)
{
    pad(2);
    u8 *from = jcc(cc);
    if (to <= pc && !label(to)) tail(from, to, X_BACK);
    else jump_to(to, from);
}

static void jump(u64 to)
{
    if (to <= pc && !label(to)) poll();
    if (to == pc + 4 && label(to)) return;
    open = false;
    pad(1);
    jump_to(to, jmp());
}

static void push_return(u32 t)
{
    alu(CMP, true, RSP, ST(host_limit));
    tail(jcc(CC_B), pc, X_RESET);
    imm(t, pc + 4);
    store(true, ST(x[30]), t);
    e8(0x50 | t);
}

static void pop_return(void)
{
    u64 ret = pc + 4;
    lea(true, RSP, AT(RSP, 8));
    if (ret - B->pc < UNIT * 4) at_label[(ret - B->pc) / 4] = p;
    zero_d = zero_s = 0;
}

static bool system_op(u32 i)
{
    u32 rt = i & 31;
    if ((i & 0xFFFFF01F) == 0xD503201F) return true;
    if ((i & 0xFFFFF000) == 0xD5033000) {
        u32 op = i >> 5 & 7;
        if (op == 6) return true;
        if (op == 2) store_i(true, ST(ex_addr), -1);
        if (op != 4 && op != 5) return op == 2;
        if ((i >> 8 & 3) == 3 || !(i >> 8 & 3)) {
            clobber();
            e8(0xF0);
            alu_i(OR, false, AT(RSP, 0), 0);
        }
        return true;
    }
    u32 reg = i >> 5 & 0x7FFF;
    if ((i & 0xFFF00000) == 0xD5300000 && (reg == 0x5F02 || reg == 0x5F06) && rt != 31) {
        u32 t = dst(rt);
        e8(0x0F), e8(0x31);
        rorx(true, RDX, R(RDX), 32);
        lea(true, RDX, ATX(RDX, RAX, 0, 0));
        imm(RCX, tick_scale);
        vex(3, 2, true, 0, 0xF6, t, RCX, R(RCX));
        fin(rt, t);
        return true;
    }
    if ((i & 0xFFF00000) == 0xD5300000 && (reg == 0x5E82 || reg == 0x5E83)) {
        u32 t = dst(rt);
        mov(true, t, reg == 0x5E82 ? ST(tpidr) : ST(tpidrro));
        fin(rt, t);
        return true;
    }
    return false;
}

static bool branch(u32 i)
{
    u32 rt = i & 31, rn = i >> 5 & 31;
    if ((i & 0xFC000000) == 0x14000000) {
        u64 to = pc + (u64)offset26(i);
        sync_flags(to, false);
        jump(to);
        return true;
    }
    if ((i & 0xFC000000) == 0x94000000) {
        save_flags(false);
        push_return(RAX);
        pad(1);
        e8(0xE8), e32(0);
        jump_to(pc + (u64)offset26(i), p);
        pop_return();
        return true;
    }
    if ((i & 0xFF000000) == 0x54000000) {
        u64 to = pc + (u64)offset19(i);
        u32 extra, cond = i & 15;
        if (cond >= 14) {
            sync_flags(to, false);
            jump(to);
            return true;
        }
        if (fl != F_SAVED && flags_used(to, 2, false)) save_flags(true);
        crossed = true;
        u32 cc = cc_for(cond, &extra);
        if (extra == AND_ORDERED) {
            u8 *skip = short_jcc(CC_P);
            branch_if(cc, to);
            land8(skip);
        } else {
            branch_if(cc, to);
            if (extra) branch_if(CC_P, to);
        }
        return true;
    }
    if ((i & 0x7C000000) == 0x34000000) {
        bool w = i >> 31, bit = i >> 25 & 1, set = i >> 24 & 1;
        u64 to = pc + (u64)(bit ? offset14(i) : offset19(i));
        u32 cc = set ? CC_NE : CC_E;
        crossed = true;
        if (!bit) {
            M m = gm(rt, RAX);
            if (m.base < 0) test(w, (u32)m.index, m);
            else alu_i(CMP, w, m, 0);
        } else {
            u32 n = (i >> 31 << 5) | (i >> 19 & 31);
            M m = gm(rt, RAX);
            if (m.base >= 0) m.disp += n / 8, clobber(), ins(0, false, B8 | 0xF6, 0, m), e8(1u << (n & 7));
            else if (n < 32) test_i(false, m, 1u << n);
            else clobber(), ins(0, true, 0x0FBA, 4, m), e8(n), cc = set ? CC_B : CC_AE;
        }
        branch_if(cc, to);
        return true;
    }
    if ((i & 0xFE1F0000) == 0xD61F0000) {
        u32 op = i >> 21 & 15;
        if ((op & 7) > 2) return false;
        if (op == 2 && i >> 11 & 1) rn = 30;
        save_flags(false);
        if ((op & 7) == 1) {
            mov(true, RAX, gm(rn, RAX));
            table_load();
            push_return(RDX);
            ins(0, false, 0xFF, 2, R(RCX));
            pop_return();
            return true;
        }
        open = false;
        if (!(op & 7)) poll();
        mov(true, RAX, gm(rn, RAX));
        if (rn == 30) {
            alu(CMP, true, RAX, AT(RSP, 8));
            patch32(jcc(CC_NE), thunks[T_RET]);
            e8(0xC3);
        } else {
            table_jump();
        }
        return true;
    }
    if ((i & 0xFFE0001F) == 0xD4000001) {
        save_flags(false);
        imm(RAX, pc + 4);
        call_thunk(T_SVC);
        zero_d = zero_s = 0;
        return true;
    }
    return (i & 0xFF000000) == 0xD5000000 && system_op(i);
}

static bool translate(u32 i)
{
    switch (i >> 25 & 15) {
    case 8: case 9: return dp_imm(i);
    case 10: case 11: return branch(i);
    case 4: case 6: case 12: case 14: return mem(i);
    case 5: case 13: return dp_reg(i);
    case 7: case 15: return simd(i);
    }
    return false;
}

static u32 scan(void)
{
    u64 far_at = B->pc, at = B->pc;
    u32 n = 0;
    memset(labels, 0, sizeof labels);
    for (; n < UNIT && at < B->hi; at += 4, n++) {
        u32 i = code_at(at);
        u64 to = 0;
        bool end = false;
        if ((i & 0xFC000000) == 0x14000000) to = at + (u64)offset26(i), end = true;
        else if ((i & 0xFF000000) == 0x54000000) to = at + (u64)offset19(i), end = (i & 15) >= 14;
        else if ((i & 0x7C000000) == 0x34000000) to = at + (u64)(i >> 25 & 1 ? offset14(i) : offset19(i));
        else if ((i & 0xFE000000) == 0xD6000000) end = (i >> 21 & 7) != 1;
        else if ((i & 0xFFE0001F) == 0xD4200000 || !(i >> 16)) end = true;
        if (to - B->pc < UNIT * 4) {
            labels[(to - B->pc) / 4] |= to <= at ? 2 : 1;
            if (to > far_at) far_at = to;
        }
        if (end && far_at <= at) {
            n++;
            break;
        }
    }
    for (u32 k = n; k < UNIT; k++) labels[k] = 0;
    return n;
}

static void emit_tails(void)
{
    for (u32 k = 0; k < ntails; k++) {
        Tail *t = &tails[k];
        if (t->kind == X_LINK) {
            u32 n = (u32)((t->pc - B->pc) / 4);
            if (label(t->pc) && at_label[n]) {
                patch32(t->from, at_label[n]);
                continue;
            }
            B->links[B->nlinks++] = (Jump){t->from, p, t->pc};
        }
        patch32(t->from, p);
        if (t->kind == X_BACK) {
            alu_i(CMP, false, ST(irq), 0);
            tail(jcc(CC_NE), t->pc, X_POLL);
            pad(1);
            jump_to(t->pc, jmp());
            continue;
        }
        if (t->kind == X_RESET) {
            mov(true, RSP, ST(host_sp));
        } else {
            imm(RAX, t->pc);
            call_thunk(t->kind == X_LINK ? T_LINK : t->kind == X_POLL ? T_POLL : T_STEP);
            if (t->kind == X_LINK) {
                e32((u32)(t->from - p));
                continue;
            }
        }
        patch32(jmp(), t->resume);
    }
}

void jit_translate(Block *b, u8 *at)
{
    static Jump links[EXITS];
    B = b;
    b->links = links;
    b->n = scan();
    memset(lost, 0, b->n * sizeof *lost);
    u32 tries = 0;
again:
    memset(arriving, 255, b->n * sizeof *arriving);
    memset(assumed, 0, sizeof assumed);
    memset(at_label, 0, sizeof at_label);
    again = false;
    b->nlinks = 0;
    p = at;
    ntails = 0;
    used_at = 0;
    zero_d = zero_s = 0;
    open = true;
    last = b->pc + b->n * 4;
    fl = F_SAVED;
    for (pc = b->pc; pc < last; pc += 4) {
        u32 k = (u32)((pc - b->pc) / 4), first = k, steps = ntails;
        u64 start = pc;
        bool falls = open;
        open = true;
        if (ntails > EXITS / 4) break;
        if (labels[k] || !k) {
            sync_flags(pc, false);
            entry(k, falls);
            if (labels[k] & 2) poll();
        }
        if (fl && !flags_used(pc, 3, !crossed)) fl = F_SAVED;
        u8 *from = p;
        u32 i = code_at(pc), live = fl, t0 = ntails, d0 = zero_d, s0 = zero_s;
        hit = false;
        bool ok = translate(i);
        if (ok && hit) {
            p = from, fl = live, ntails = t0, zero_d = d0, zero_s = s0, pc = start;
            save_flags(false);
            live = F_SAVED;
            from = p;
            ok = translate(i);
        }
        if (!ok) {
            p = from, fl = live, ntails = t0, pc = start;
            fallback();
        }
        for (; steps < ntails; steps++)
            if (tails[steps].kind == X_STEP) tails[steps].resume = p;
        for (; first <= (pc - b->pc) / 4; first++) b->marks[first] = (u32)(from - at) << 3 | live;
    }
    if (again) {
        if (++tries > 3) memset(lost, 255, sizeof lost);
        b->n = (u32)((last - b->pc) / 4);
        goto again;
    }
    b->n = (u32)((pc - b->pc) / 4);
    if (b->n < UNIT) at_label[b->n] = nullptr;
    if (open) {
        sync_flags(pc, false);
        pc -= 4;
        pad(1);
        jump_to(pc + 4, jmp());
    }
    emit_tails();
    for (u32 k = 0; k < UNIT; k++) b->entries[k] = assumed[k].d ? nullptr : at_label[k];
    b->end = p;
}

static void save_all(void)
{
    for (u32 n = 0; n < 32; n++) {
        if (gmap[n]) store(true, ST(x[n]), (u32)gmap[n]);
        if (vmap[n]) v_op(2, 1, 0x7F, (u32)vmap[n], 0, ST(v[n]));
    }
}

static void load_all(void)
{
    ins(0, false, 0x0FAE, 2, ST(mxcsr));
    for (u32 n = 0; n < 32; n++) {
        if (gmap[n]) mov(true, (u32)gmap[n], ST(x[n]));
        if (vmap[n]) v_mov((u32)vmap[n], ST(v[n]));
    }
}

u8 *jit_thunks(u8 *at, u8 *(*const fn[THUNKS])(Cpu *))
{
    p = at;
    for (u32 k = 0; k < THUNKS; k++) {
        while ((u64)p & 15) e8(0x90);
        thunks[k] = p;
        if (k == T_ENTER) {
            lea(true, R15, AT(RCX, 128));
            mov(true, RAX, R(RDX));
            mov(true, RSP, ST(host_sp));
            load_all();
            ins(0, false, 0xFF, 4, R(RAX));
            continue;
        }
        if (k == T_RET) {
            for (i32 n = 1; n <= 8; n++) {
                alu(CMP, true, RAX, AT(RSP, 8 + 16 * n));
                u8 *no = short_jcc(CC_NE);
                lea(true, RSP, AT(RSP, 16 * n));
                e8(0xC3);
                land8(no);
            }
            table_jump();
            continue;
        }
        if (k == T_MISS || k == T_RETRY) e8(0x50);
        store(true, ST(pc), RAX);
        if (k == T_LINK) mov(true, RCX, AT(RSP, 0)), store(true, ST(link), RCX);
        save_all();
        ins(0, false, 0x0FAE, 2, ST(host_mxcsr));
        alu_i(SUB, true, R(RSP), FRAME - 8);
        store(true, ST(host_at), RSP);
        lea(true, RCX, AT(R15, -128));
        imm(RAX, (u64)fn[k]);
        ins(0, false, 0xFF, 2, R(RAX));
        test(true, RAX, R(RAX));
        u8 *go = jcc(CC_NE);
        load_all();
        alu_i(ADD, true, R(RSP), FRAME - 8);
        e8(0xC3);
        patch32(go, p);
        load_all();
        alu_i(ADD, true, R(RSP), FRAME);
        ins(0, false, 0xFF, 4, R(RAX));
    }
    return p;
}

void jit_context(Cpu *c, const CONTEXT *x, u32 flags)
{
    const u64 *g = &x->Rax;
    for (u32 n = 0; n < 32; n++) {
        if (gmap[n]) c->x[n] = g[gmap[n]];
        if (vmap[n]) memcpy(&c->v[n], &x->FltSave.XmmRegisters[vmap[n]], 16);
    }
    u32 e = x->EFlags, cf = e & 1, pf = e >> 2 & 1, zf = e >> 6 & 1, sf = e >> 7 & 1, of = e >> 11 & 1;
    if (flags == F_SUB) c->nzcv = sf << 3 | zf << 2 | !cf << 1 | of;
    else if (flags == F_LOGIC) c->nzcv = sf << 3 | zf << 2;
    else if (flags) c->nzcv = (flags == F_FLOAT ? 0x30060082 : 0x30060028) >> ((cf | pf << 1 | zf << 2) * 4) & 15;
}

void jit_constants(Cpu *c)
{
    static const V k[K_SHL] = {
        [K_SIGN1] = {.d = {1ull << 63}}, [K_ABS1] = {.d = {~0ull >> 1}}, [K_SIGN1S] = {.d = {1ull << 31}}, [K_ABS1S] = {.d = {0x7FFFFFFF}},
        [K_ABS_D] = {.d = {~0ull >> 1, ~0ull >> 1}}, [K_ABS_S] = {.s = {0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF}},
        [K_SIGN_D] = {.d = {1ull << 63, 1ull << 63}}, [K_SIGN_S] = {.s = {1u << 31, 1u << 31, 1u << 31, 1u << 31}},
        [K_LOW_D] = {.d = {0x4330000000000000, 0x4330000000000000}}, [K_HIGH_U] = {.d = {0x4530000000000000, 0x4530000000000000}},
        [K_BOTH_U] = {.d = {0x4530000000100000, 0x4530000000100000}}, [K_HIGH_S] = {.d = {0x4530000080000000, 0x4530000080000000}},
        [K_BOTH_S] = {.d = {0x4530000080100000, 0x4530000080100000}}, [K_LOW_F] = {.s = {0x4B000000, 0x4B000000, 0x4B000000, 0x4B000000}},
        [K_HIGH_F] = {.s = {0x53000000, 0x53000000, 0x53000000, 0x53000000}}, [K_BOTH_F] = {.s = {0x53000080, 0x53000080, 0x53000080, 0x53000080}},
        [K_ONES] = {.d = {0x0101010101010101, 0x0101010101010101}}, [K_SIXTEEN] = {.d = {0x1010101010101010, 0x1010101010101010}},
        [K_LOW8] = {.d = {0x0E0C0A0806040200, ~0ull}}, [K_LOW16] = {.d = {0x0D0C090805040100, ~0ull}}, [K_LOW32] = {.d = {0x0B0A090803020100, ~0ull}},
        [K_NIBBLE] = {.d = {0x0F0F0F0F0F0F0F0F, 0x0F0F0F0F0F0F0F0F}}, [K_COUNT] = {.d = {0x0302020102010100, 0x0403030203020201}},
        [K_REV64] = {.d = {0x0001020304050607, 0x08090A0B0C0D0E0F}},
        [K_REV32] = {.d = {0x0405060700010203, 0x0C0D0E0F08090A0B}},
        [K_REV16] = {.d = {0x0607040502030001, 0x0E0F0C0D0A0B0809}},
        [K_REV64H] = {.d = {0x0100030205040706, 0x09080B0A0D0C0F0E}},
        [K_REV32H] = {.d = {0x0504070601000302, 0x0D0C0F0E09080B0A}},
        [K_TABLE] = {.d = {0x7070707070707070, 0x7070707070707070}},
        [K_BITS] = {.d = {0x8040201008040201, 0x8040201008040201}},
        [K_HALF_D] = {.d = {0x3FDFFFFFFFFFFFFF, 0x3FDFFFFFFFFFFFFF}}, [K_HALF_S] = {.s = {0x3EFFFFFF, 0x3EFFFFFF, 0x3EFFFFFF, 0x3EFFFFFF}},
    };
    memcpy(c->k, k, sizeof k);
    for (u32 n = 0; n < 8; n++)
        for (u32 b = 0; b < 8; b++) {
            u8 left = b >= n ? 1 << (b - n) : 0, right = b + n + 1 < 8 ? 1 << (b + n + 1) : 0;
            for (u32 h = 7 - b; h < 16; h += 8) c->k[K_SHL + n].b[h] = left, c->k[K_SHR + n].b[h] = right, c->k[K_SAR + n].b[h] = right ? right : 0x80;
        }
    c->address_mask = ~0ull >> 8;
    c->host_mxcsr = 0x1F80;
    set_fpcr(c, c->fpcr);
}

void jit_patch(u8 *from, const u8 *to) { patch32(from, to); }
