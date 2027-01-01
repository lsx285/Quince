#include "jit.h"

u64 bitmask_imm(u32 n, u32 immr, u32 imms, u32 width)
{
    u32 len = 31 - _lzcnt_u32(n << 6 | (~imms & 63)), size = 1u << len;
    u32 s = imms & (size - 1), r = immr & (size - 1);
    u64 mask = size == 64 ? ~0ull : (1ull << size) - 1;
    u64 v = s == 63 ? ~0ull : (1ull << (s + 1)) - 1;
    if (r) v = (v >> r | v << (size - r)) & mask;
    for (u32 k = size; k < width; k *= 2) v |= v << k;
    return v;
}

static u64 add_flags(Cpu *c, u64 a, u64 b, u32 carry, bool sf)
{
    u64 r;
    u32 f;
    if (sf) {
        r = a + b + carry;
        f = (r >> 63 ? FN : 0) | (r ? 0 : FZ) | ((carry ? r <= a : r < a) ? FC : 0) | ((~(a ^ b) & (a ^ r)) >> 63 ? FV : 0);
    } else {
        u64 w = (u64)(u32)a + (u32)b + carry;
        r = (u32)w;
        f = (r >> 31 ? FN : 0) | (r ? 0 : FZ) | (w >> 32 ? FC : 0) | ((~(a ^ b) & (a ^ r)) >> 31 & 1 ? FV : 0);
    }
    c->nzcv = f;
    return r;
}

static void logic_flags(Cpu *c, u64 r, bool sf)
{
    c->nzcv = (r >> (sf ? 63 : 31) & 1 ? FN : 0) | (r ? 0 : FZ);
}

static u64 shift(u64 v, u32 type, u32 n, bool sf)
{
    if (sf) return type == 0 ? v << n : type == 1 ? v >> n : type == 2 ? (u64)((i64)v >> n) : _rotr64(v, n);
    u32 w = (u32)v;
    return type == 0 ? w << n : type == 1 ? w >> n : type == 2 ? (u32)((i32)w >> n) : _rotr(w, n);
}

static u64 extend(u64 v, u32 opt, u32 sh)
{
    u32 bits = 8u << (opt & 3);
    if (bits < 64) v = opt & 4 ? (u64)sext(v, bits) : v & ((1ull << bits) - 1);
    return v << sh;
}

static u32 crc32b(u32 crc, u64 v, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        crc ^= (u8)(v >> i * 8);
        for (u32 k = 0; k < 8; k++) crc = crc >> 1 ^ (0xEDB88320 & (0 - (crc & 1)));
    }
    return crc;
}

static u64 crc32cb(u32 crc, u64 v, u32 n)
{
    return n == 1 ? _mm_crc32_u8(crc, (u8)v) : n == 2 ? _mm_crc32_u16(crc, (u16)v) : n == 4 ? _mm_crc32_u32(crc, (u32)v) : (u32)_mm_crc32_u64(crc, v);
}

static bool dp_imm(Cpu *c, u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31;
    bool sf = i >> 31;
    u64 m = sf ? ~0ull : 0xFFFFFFFF;
    switch (i >> 23 & 7) {
    case 0: case 1: {
        i64 imm = sext((i >> 5 & 0x7FFFF) << 2 | (i >> 29 & 3), 21);
        set_zr(c, rd, sf ? (c->pc & ~0xFFFull) + (imm << 12) : c->pc + imm);
        return true;
    }
    case 2: {
        u64 imm = (u64)(i >> 10 & 0xFFF) << (i >> 22 & 1 ? 12 : 0), a = c->x[rn];
        bool sub = i >> 30 & 1;
        if (i >> 29 & 1) set_zr(c, rd, add_flags(c, a, sub ? ~imm : imm, sub, sf));
        else c->x[rd] = (sub ? a - imm : a + imm) & m;
        return true;
    }
    case 4: {
        u64 r = zr(c, rn), imm = bitmask_imm(i >> 22 & 1, i >> 16 & 63, i >> 10 & 63, 64);
        u32 op = i >> 29 & 3;
        r = (op == 1 ? r | imm : op == 2 ? r ^ imm : r & imm) & m;
        if (op == 3) logic_flags(c, r, sf), set_zr(c, rd, r);
        else c->x[rd] = r;
        return true;
    }
    case 5: {
        u32 sh = (i >> 21 & 3) * 16, op = i >> 29 & 3;
        u64 imm = (u64)(i >> 5 & 0xFFFF) << sh;
        if (op == 1 || (!sf && sh > 16)) return false;
        set_zr(c, rd, (op == 0 ? ~imm : op == 2 ? imm : (zr(c, rd) & ~(0xFFFFull << sh)) | imm) & m);
        return true;
    }
    case 6: {
        u32 r = i >> 16 & 63, s = i >> 10 & 63, op = i >> 29 & 3, w = sf ? 64 : 32;
        u64 v = zr(c, rn) & m, out;
        if (op == 3 || (!sf && (r | s) > 31)) return false;
        u32 len = s >= r ? s - r + 1 : s + 1, at = s >= r ? 0 : w - r;
        u64 f = (s >= r ? v >> r : v) & (len == 64 ? ~0ull : (1ull << len) - 1), mask = (len == 64 ? ~0ull : (1ull << len) - 1) << at;
        out = op == 0 ? (u64)sext(f, len) << at : op == 1 ? (zr(c, rd) & ~mask) | f << at : f << at;
        set_zr(c, rd, out & m);
        return true;
    }
    case 7: {
        u32 s = i >> 10 & 63;
        u64 hi = zr(c, rn), lo = zr(c, i >> 16 & 31);
        set_zr(c, rd, sf ? __shiftright128(lo, hi, (u8)s) : (u32)(((u64)(u32)hi << 32 | (u32)lo) >> (s & 31)));
        return true;
    }
    }
    return false;
}

static bool dp_reg(Cpu *c, u32 i)
{
    u32 rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    bool sf = i >> 31;
    u64 m = sf ? ~0ull : 0xFFFFFFFF, a = zr(c, rn), b = zr(c, rm), r;
    if ((i & 0x1F000000) == 0x0A000000) {
        b = shift(b, i >> 22 & 3, i >> 10 & 63, sf);
        if (i >> 21 & 1) b = ~b;
        u32 op = i >> 29 & 3;
        r = (op == 1 ? a | b : op == 2 ? a ^ b : a & b) & m;
        if (op == 3) logic_flags(c, r, sf);
        set_zr(c, rd, r);
        return true;
    }
    if ((i & 0x1F000000) == 0x0B000000) {
        bool ext = i >> 21 & 1, sub = i >> 30 & 1, flags = i >> 29 & 1;
        if (ext) {
            a = c->x[rn];
            b = extend(b, i >> 13 & 7, i >> 10 & 7);
        } else {
            b = shift(b, i >> 22 & 3, i >> 10 & 63, sf);
        }
        r = flags ? add_flags(c, a, sub ? ~b : b, sub, sf) : (sub ? a - b : a + b) & m;
        if (ext && !flags) c->x[rd] = r;
        else set_zr(c, rd, r);
        return true;
    }
    if ((i & 0x1F000000) == 0x1B000000) {
        u64 ra = zr(c, i >> 10 & 31);
        bool neg = i >> 15 & 1;
        switch (i >> 21 & 7) {
        case 0: r = a * b; r = (neg ? ra - r : ra + r) & m; break;
        case 1: r = (u64)((i64)(i32)a * (i32)b); r = neg ? ra - r : ra + r; break;
        case 2: r = (u64)__mulh((i64)a, (i64)b); break;
        case 5: r = (u64)(u32)a * (u32)b; r = neg ? ra - r : ra + r; break;
        case 6: r = __umulh(a, b); break;
        default: return false;
        }
        set_zr(c, rd, r);
        return true;
    }
    switch (i >> 21 & 0xFF) {
    case 0xD0:
        if ((i >> 10 & 63) == 0) {
            u32 carry = c->nzcv >> 1 & 1;
            if (i >> 30 & 1) b = ~b;
            set_zr(c, rd, i >> 29 & 1 ? add_flags(c, a, b, carry, sf) : (a + b + carry) & m);
            return true;
        }
        if ((i >> 10 & 31) == 1) {
            u32 f = (u32)_rotr64(a, i >> 15 & 63) & 15, k = i & 15;
            c->nzcv = (c->nzcv & ~k) | (f & k);
            return true;
        }
        if ((i >> 10 & 15) == 2) {
            u32 w = i >> 14 & 1 ? 16 : 8;
            u64 t = a & ((1ull << w) - 1);
            c->nzcv = (c->nzcv & FC) | (t >> (w - 1) ? FN : 0) | (t ? 0 : FZ) | ((a >> w ^ a >> (w - 1)) & 1 ? FV : 0);
            return true;
        }
        return false;
    case 0xD2: {
        if (i >> 11 & 1) b = rm;
        if (cond_holds(c->nzcv, i >> 12 & 15)) {
            bool sub = i >> 30 & 1;
            add_flags(c, a, sub ? ~b : b, sub, sf);
        } else {
            c->nzcv = i & 15;
        }
        return true;
    }
    case 0xD4: {
        if (!cond_holds(c->nzcv, i >> 12 & 15)) {
            a = i >> 30 & 1 ? ~b : b;
            if (i >> 10 & 1) a++;
        }
        set_zr(c, rd, a & m);
        return true;
    }
    case 0xD6:
        if (i >> 30 & 1) {
            a &= m;
            if (rm == 1) return true;
            switch (i >> 10 & 63) {
            case 0:
                r = ((a >> 1) & 0x5555555555555555) | ((a & 0x5555555555555555) << 1);
                r = ((r >> 2) & 0x3333333333333333) | ((r & 0x3333333333333333) << 2);
                r = ((r >> 4) & 0x0F0F0F0F0F0F0F0F) | ((r & 0x0F0F0F0F0F0F0F0F) << 4);
                r = _byteswap_uint64(r) >> (sf ? 0 : 32);
                break;
            case 1: r = ((a >> 8) & 0x00FF00FF00FF00FF) | ((a & 0x00FF00FF00FF00FF) << 8); break;
            case 2: r = sf ? _rotr64(_byteswap_uint64(a), 32) : _byteswap_ulong((u32)a); break;
            case 3: r = _byteswap_uint64(a); break;
            case 4: r = sf ? _lzcnt_u64(a) : _lzcnt_u32((u32)a); break;
            case 5: r = sf ? _lzcnt_u64(a ^ (u64)((i64)a >> 63)) - 1 : _lzcnt_u32((u32)a ^ (u32)((i32)a >> 31)) - 1; break;
            default: return false;
            }
            set_zr(c, rd, r);
            return true;
        }
        if (i >> 29 & 1) return false;
        switch (i >> 10 & 63) {
        case 2: r = sf ? (b ? a / b : 0) : (u32)b ? (u32)a / (u32)b : 0; break;
        case 3:
            if (sf) r = !b ? 0 : b == ~0ull ? 0 - a : (u64)((i64)a / (i64)b);
            else r = !(u32)b ? 0 : (u32)b == ~0u ? 0 - (u32)a : (u32)((i32)a / (i32)b);
            break;
        case 8: case 9: case 10: case 11: r = shift(a, i >> 10 & 3, (u32)b & (sf ? 63 : 31), sf); break;
        case 12: {
            u64 h = (a ^ _rotl64(rm == 31 ? c->x[31] : b, 23)) * 0x9E3779B97F4A7C15;
            r = (h ^ h >> 29) & 0xFFFFFFFF00000000;
            break;
        }
        case 16: case 17: case 18: case 19: r = crc32b((u32)a, b, 1u << (i >> 10 & 3)); break;
        case 20: case 21: case 22: case 23: r = crc32cb((u32)a, b, 1u << (i >> 10 & 3)); break;
        default: return false;
        }
        set_zr(c, rd, r);
        return true;
    }
    return false;
}

#define AT(a) ((a) & 0xFFFFFFFFFFFFFF)

static u64 load(u64 a, u32 sz)
{
    switch (sz) {
    case 0: return *(volatile u8 *)AT(a);
    case 1: return *(volatile u16 *)AT(a);
    case 2: return *(volatile u32 *)AT(a);
    default: return *(volatile u64 *)AT(a);
    }
}

static void store(u64 a, u32 sz, u64 v)
{
    switch (sz) {
    case 0: *(volatile u8 *)AT(a) = (u8)v; break;
    case 1: *(volatile u16 *)AT(a) = (u16)v; break;
    case 2: *(volatile u32 *)AT(a) = (u32)v; break;
    default: *(volatile u64 *)AT(a) = v;
    }
}

static u64 cas(u64 a, u32 sz, u64 old, u64 new)
{
    switch (sz) {
    case 0: return (u8)_InterlockedCompareExchange8((char *)AT(a), (char)new, (char)old);
    case 1: return (u16)_InterlockedCompareExchange16((short *)AT(a), (short)new, (short)old);
    case 2: return (u32)_InterlockedCompareExchange((long *)AT(a), (long)new, (long)old);
    default: return (u64)_InterlockedCompareExchange64((i64 *)AT(a), (i64)new, (i64)old);
    }
}

static void vload(Cpu *c, u32 r, u64 a, u32 lg)
{
    V v = {};
    memcpy(&v, (void *)AT(a), 1u << lg);
    c->v[r] = v;
}

static void vstore(Cpu *c, u32 r, u64 a, u32 lg)
{
    memcpy((void *)AT(a), &c->v[r], 1u << lg);
}

static bool mem_exclusive(Cpu *c, u32 i)
{
    u32 sz = i >> 30, rs = i >> 16 & 31, t2 = i >> 10 & 31, rn = i >> 5 & 31, rt = i & 31;
    bool o2 = i >> 23 & 1, l = i >> 22 & 1, o1 = i >> 21 & 1;
    u64 a = c->x[rn];
    if (o2 && o1) {
        set_zr(c, rs, cas(a, sz, zr(c, rs), zr(c, rt)));
        return true;
    }
    if (o2) {
        if (l) {
            set_zr(c, rt, load(a, sz));
            _ReadWriteBarrier();
        } else {
            store(a, sz, zr(c, rt));
            _mm_mfence();
        }
        return true;
    }
    if (o1 && sz < 2) {
        u64 old[2], new[2];
        if (sz) {
            old[0] = zr(c, rs), old[1] = zr(c, rs + 1), new[0] = zr(c, rt), new[1] = zr(c, rt + 1);
            _InterlockedCompareExchange128((i64 *)AT(a), (i64)new[1], (i64)new[0], (i64 *)old);
            set_zr(c, rs, old[0]);
            set_zr(c, rs + 1, old[1]);
        } else {
            u64 o = (u32)zr(c, rs) | zr(c, rs + 1) << 32, n = (u32)zr(c, rt) | zr(c, rt + 1) << 32;
            o = cas(a, 3, o, n);
            set_zr(c, rs, (u32)o);
            set_zr(c, rs + 1, o >> 32);
        }
        return true;
    }
    if (l) {
        c->ex_addr = a;
        if (!o1) {
            set_zr(c, rt, c->ex_val[0] = load(a, sz));
        } else if (sz == 2) {
            u64 v = c->ex_val[0] = load(a, 3);
            set_zr(c, rt, (u32)v);
            set_zr(c, t2, v >> 32);
        } else {
            i64 v[2] = {};
            _InterlockedCompareExchange128((i64 *)AT(a), 0, 0, v);
            set_zr(c, rt, c->ex_val[0] = (u64)v[0]);
            set_zr(c, t2, c->ex_val[1] = (u64)v[1]);
        }
        return true;
    }
    bool ok = c->ex_addr == a;
    if (ok) {
        if (!o1) ok = cas(a, sz, c->ex_val[0], zr(c, rt)) == (c->ex_val[0] & ~0ull >> (64 - (8 << sz)));
        else if (sz == 2) ok = cas(a, 3, c->ex_val[0], (u32)zr(c, rt) | zr(c, t2) << 32) == c->ex_val[0];
        else ok = _InterlockedCompareExchange128((i64 *)AT(a), (i64)zr(c, t2), (i64)zr(c, rt), (i64 *)c->ex_val);
    }
    c->ex_addr = ~0ull;
    set_zr(c, rs, !ok);
    return true;
}

static bool mem_atomic(Cpu *c, u32 i)
{
    u32 sz = i >> 30, rs = i >> 16 & 31, op = i >> 12 & 15, rt = i & 31, bits = 8u << sz;
    u64 a = c->x[i >> 5 & 31], v = zr(c, rs), old = load(a, sz);
    if (op == 12) {
        set_zr(c, rt, old);
        return true;
    }
    if (op > 8) return false;
    for (;;) {
        u64 n;
        i64 so = sext(old, bits), sv = sext(v, bits);
        u64 m = bits == 64 ? ~0ull : (1ull << bits) - 1, uv = v & m;
        switch (op) {
        case 0: n = old + v; break;
        case 1: n = old & ~v; break;
        case 2: n = old ^ v; break;
        case 3: n = old | v; break;
        case 4: n = so > sv ? old : v; break;
        case 5: n = so < sv ? old : v; break;
        case 6: n = old > uv ? old : v; break;
        case 7: n = old < uv ? old : v; break;
        default: n = v;
        }
        u64 got = cas(a, sz, old, n & m);
        if (got == old) break;
        old = got;
    }
    set_zr(c, rt, old);
    return true;
}

static bool mem_simd_struct(Cpu *c, u32 i)
{
    u32 rt = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, q = i >> 30 & 1;
    bool l = i >> 22 & 1, post = i >> 23 & 1, single = i >> 24 & 1;
    u64 a = c->x[rn], start = a;
    if (!single) {
        static const u8 regs[16] = {4, 0, 4, 0, 3, 0, 3, 1, 2, 0, 2}, sel[16] = {4, 0, 1, 0, 3, 0, 1, 1, 2, 0, 1};
        u32 op = i >> 12 & 15, sz = i >> 10 & 3, n = regs[op], st = sel[op], lanes = (q ? 16 : 8) >> sz;
        if (!n) return false;
        if (st == 1) {
            for (u32 k = 0; k < n; k++, a += q ? 16 : 8) {
                if (l) vload(c, (rt + k) & 31, a, q + 3);
                else vstore(c, (rt + k) & 31, a, q + 3);
            }
        } else {
            V t[4] = {};
            if (!l) for (u32 k = 0; k < n; k++) t[k] = c->v[(rt + k) & 31];
            for (u32 e = 0; e < lanes; e++)
                for (u32 k = 0; k < n; k++, a += 1u << sz) {
                    if (l) memcpy(&t[k].b[e << sz], (void *)AT(a), 1u << sz);
                    else memcpy((void *)AT(a), &t[k].b[e << sz], 1u << sz);
                }
            if (l) for (u32 k = 0; k < n; k++) c->v[(rt + k) & 31] = t[k];
        }
    } else {
        u32 op = i >> 13 & 7, s = i >> 12 & 1, sz = i >> 10 & 3, n = ((op & 1) << 1 | (i >> 21 & 1)) + 1, lg = op >> 1, e;
        if (lg == 3) {
            if (!l) return false;
            for (u32 k = 0; k < n; k++, a += 1u << sz) {
                V v = {};
                for (u32 j = 0; j < (q ? 16u : 8u) >> sz; j++) memcpy(&v.b[j << sz], (void *)AT(a), 1u << sz);
                c->v[(rt + k) & 31] = v;
            }
        } else {
            if (lg == 2 && sz & 1) lg = 3, e = q;
            else e = (q << 3 | s << 2 | sz) >> lg;
            for (u32 k = 0; k < n; k++, a += 1u << lg) {
                V *v = &c->v[(rt + k) & 31];
                if (l) memcpy(&v->b[e << lg], (void *)AT(a), 1u << lg);
                else memcpy((void *)AT(a), &v->b[e << lg], 1u << lg);
            }
        }
    }
    if (post) c->x[rn] = start + (rm == 31 ? a - start : c->x[rm]);
    return true;
}

static void mem_one(Cpu *c, u32 i, u64 a)
{
    u32 sz = i >> 30, op = i >> 22 & 3, rt = i & 31;
    if (i >> 26 & 1) {
        u32 lg = op & 2 ? 4 : sz;
        if (op & 1) vload(c, rt, a, lg);
        else vstore(c, rt, a, lg);
    } else if (op == 0) {
        store(a, sz, zr(c, rt));
    } else if (op == 1) {
        set_zr(c, rt, load(a, sz));
    } else if (sz != 3) {
        u64 v = (u64)sext(load(a, sz), 8u << sz);
        set_zr(c, rt, op == 3 ? (u32)v : v);
    }
}

static bool mem(Cpu *c, u32 i)
{
    u32 rn = i >> 5 & 31, rt = i & 31;
    if ((i & 0x3F000000) == 0x08000000) return mem_exclusive(c, i);
    if ((i & 0xBE000000) == 0x0C000000) return mem_simd_struct(c, i);
    if ((i & 0x3B000000) == 0x18000000) {
        u64 a = c->pc + sext((i >> 5 & 0x7FFFF) << 2, 21);
        u32 op = i >> 30;
        if (i >> 26 & 1) vload(c, rt, a, op + 2);
        else if (op < 2) set_zr(c, rt, load(a, op + 2));
        else if (op == 2) set_zr(c, rt, (u64)(i32)load(a, 2));
        return true;
    }
    if ((i & 0x3A000000) == 0x28000000) {
        u32 op = i >> 30, t2 = i >> 10 & 31, mode = i >> 23 & 3;
        bool v = i >> 26 & 1, l = i >> 22 & 1;
        if (v && op == 3) return false;
        u32 lg = v ? op + 2 : op & 2 ? 3 : 2;
        i64 off = sext(i >> 15 & 127, 7) * (1 << lg);
        u64 a = c->x[rn] + (mode == 1 ? 0 : off);
        if (v) {
            if (l) {
                vload(c, rt, a, lg);
                vload(c, t2, a + (1u << lg), lg);
            } else {
                vstore(c, rt, a, lg);
                vstore(c, t2, a + (1u << lg), lg);
            }
        } else if (l) {
            u64 p = load(a, lg), q = load(a + (1u << lg), lg);
            if (op == 1) p = (u64)(i32)p, q = (u64)(i32)q;
            set_zr(c, rt, p);
            set_zr(c, t2, q);
        } else {
            u64 p = zr(c, rt), q = zr(c, t2);
            store(a, lg, p);
            store(a + (1u << lg), lg, q);
        }
        if (mode & 1) c->x[rn] += off;
        return true;
    }
    if ((i & 0x3F200C00) == 0x19000000) {
        mem_one(c, i, c->x[rn] + sext(i >> 12 & 511, 9));
        _mm_mfence();
        return true;
    }
    if ((i & 0x3B000000) == 0x39000000) {
        u32 sz = i >> 26 & 1 && i >> 23 & 1 ? 4 : i >> 30;
        mem_one(c, i, c->x[rn] + ((u64)(i >> 10 & 0xFFF) << sz));
        return true;
    }
    if ((i & 0x3B000000) != 0x38000000) return false;
    if (!(i >> 21 & 1)) {
        u32 mode = i >> 10 & 3;
        i64 off = sext(i >> 12 & 511, 9);
        u64 a = c->x[rn];
        if (mode == 1) {
            u64 next = a + off;
            mem_one(c, i, a);
            c->x[rn] = next;
        } else {
            mem_one(c, i, a + off);
            if (mode == 3) c->x[rn] = a + off;
        }
        return true;
    }
    if ((i >> 10 & 3) == 2) {
        u32 sz = i >> 26 & 1 && i >> 23 & 1 ? 4 : i >> 30;
        mem_one(c, i, c->x[rn] + extend(zr(c, i >> 16 & 31), i >> 13 & 7, i >> 12 & 1 ? sz : 0));
        return true;
    }
    if (i >> 26 & 1) return false;
    if ((i >> 10 & 3) == 0) return mem_atomic(c, i);
    if (i >> 30 != 3) return false;
    u64 a = c->x[rn] + (sext((i >> 22 & 1) << 9 | (i >> 12 & 511), 10) * 8), v = load(a, 3);
    if (i >> 11 & 1) c->x[rn] = a;
    set_zr(c, rt, v);
    return true;
}

static bool system_op(Cpu *c, u32 i)
{
    u32 rt = i & 31;
    if ((i & 0xFFFFF01F) == 0xD503201F) return true;
    if ((i & 0xFFFFF000) == 0xD5033000) {
        u32 op = i >> 5 & 7;
        if (op == 2) c->ex_addr = ~0ull;
        else if (op == 4 || op == 5) _mm_mfence();
        return true;
    }
    if ((i & 0xFFF8F01F) == 0xD500401F) {
        u32 f = c->nzcv;
        switch (i >> 5 & 7) {
        case 0: c->nzcv = f ^ FC; return true;
        case 1:
            c->nzcv = (!(f & FC) && !(f & FZ) ? FN : 0) | (f & FZ && f & FC ? FZ : 0) | (f & (FC | FZ) ? FC : 0) | (!(f & FC) && f & FZ ? FV : 0);
            return true;
        case 2: c->nzcv = (f & (FZ | FV) ? FZ : 0) | (f & FC && !(f & FV) ? FC : 0); return true;
        }
        return true;
    }
    u32 reg = i >> 5 & 0x7FFF;
    if ((i & 0xFFF00000) == 0xD5300000) {
        u64 v;
        switch (reg) {
        case 0x5A10: v = (u64)c->nzcv << 28; break;
        case 0x5A15: v = 0; break;
        case 0x5A20: v = c->fpcr; break;
        case 0x5A21: v = c->fpsr; break;
        case 0x5E82: v = c->tpidr; break;
        case 0x5E83: v = c->tpidrro; break;
        case 0x5F00: v = 1000000000; break;
        case 0x5F01: case 0x5F02: case 0x5F05: case 0x5F06: case 0x67D6: v = mach_time(); break;
        case 0x5807: v = 4; break;
        case 0x5801: v = 0x8444C004; break;
        default: return false;
        }
        set_zr(c, rt, v);
        return true;
    }
    if ((i & 0xFFF00000) == 0xD5100000) {
        u64 v = zr(c, rt);
        switch (reg) {
        case 0x5A10: c->nzcv = v >> 28 & 15; return true;
        case 0x5A15: return true;
        case 0x5A20: set_fpcr(c, (u32)v); return true;
        case 0x5A21: c->fpsr = (u32)v; return true;
        case 0x5E82: c->tpidr = v; return true;
        }
        return false;
    }
    if ((i & 0xFFFFFFE0) == 0xD50B7420) {
        memset((void *)(AT(zr(c, rt)) & ~63ull), 0, 64);
        return true;
    }
    if ((i & 0xFFFFFFE0) == 0xD50B7520) {
        jit_flush(zr(c, rt) & ~63ull, (zr(c, rt) & ~63ull) + 64);
        return true;
    }
    return (i & 0xFFF80000) == 0xD5080000;
}

static bool branch(Cpu *c, u32 i, u64 *next)
{
    u32 rt = i & 31, rn = i >> 5 & 31;
    if ((i & 0x7C000000) == 0x14000000) {
        *next = c->pc + sext((u64)(i & 0x3FFFFFF) << 2, 28);
        if (i >> 31) c->x[30] = c->pc + 4;
        return true;
    }
    if ((i & 0xFF000000) == 0x54000000) {
        if (cond_holds(c->nzcv, i & 15)) *next = c->pc + sext((i >> 5 & 0x7FFFF) << 2, 21);
        return true;
    }
    if ((i & 0x7E000000) == 0x34000000) {
        u64 v = zr(c, rt);
        if (!(i >> 31)) v = (u32)v;
        if (!v ^ (i >> 24 & 1)) *next = c->pc + sext((i >> 5 & 0x7FFFF) << 2, 21);
        return true;
    }
    if ((i & 0x7E000000) == 0x36000000) {
        u32 bit = i >> 31 << 5 | (i >> 19 & 31);
        if ((zr(c, rt) >> bit & 1) == (i >> 24 & 1)) *next = c->pc + sext((i >> 5 & 0x3FFF) << 2, 16);
        return true;
    }
    if ((i & 0xFE1F0000) == 0xD61F0000) {
        u32 op = i >> 21 & 15;
        if ((op & 7) > 2) return false;
        u64 t = op == 2 && i >> 11 & 1 ? c->x[30] : c->x[rn];
        if ((op & 7) == 1) c->x[30] = c->pc + 4;
        *next = t;
        return true;
    }
    if ((i & 0xFFE0001F) == 0xD4000001) {
        c->stop = STOP_SVC;
        return true;
    }
    if ((i & 0xFFE0001F) == 0xD4200000) {
        c->stop = STOP_BRK;
        *next = c->pc;
        return true;
    }
    if ((i & 0xFF000000) == 0xD5000000) return system_op(c, i);
    return false;
}

u32 cpu_step(Cpu *c)
{
    u32 i = *(const u32 *)c->pc;
    u64 next = c->pc + 4;
    bool ok;
    switch (i >> 25 & 15) {
    case 8: case 9: ok = dp_imm(c, i); break;
    case 10: case 11: ok = branch(c, i, &next); break;
    case 4: case 6: case 12: case 14: ok = mem(c, i); break;
    case 5: case 13: ok = dp_reg(c, i); break;
    case 7: case 15: ok = simd_step(c, i); break;
    default: ok = false;
    }
    if (!ok) {
        c->stop = STOP_UNDEF;
        return c->stop;
    }
    c->pc = next;
    return c->stop;
}
