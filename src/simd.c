#include "cpu.h"
#include <math.h>

static inline u64 get(const V *v, u32 sz, u32 i)
{
    switch (sz) {
    case 0: return v->b[i];
    case 1: return v->h[i];
    case 2: return v->s[i];
    default: return v->d[i];
    }
}

static inline i64 sget(const V *v, u32 sz, u32 i) { return sext(get(v, sz, i), 8u << sz); }

static inline void put(V *v, u32 sz, u32 i, u64 x)
{
    switch (sz) {
    case 0: v->b[i] = (u8)x; break;
    case 1: v->h[i] = (u16)x; break;
    case 2: v->s[i] = (u32)x; break;
    default: v->d[i] = x;
    }
}

static inline u64 ones(u32 sz) { return sz == 3 ? ~0ull : (1ull << (8u << sz)) - 1; }

static double f64(u64 v, u32 sz)
{
    if (sz == 3) return _mm_cvtsd_f64(_mm_castsi128_pd(_mm_cvtsi64_si128((i64)v)));
    __m128 f = sz == 2 ? _mm_castsi128_ps(_mm_cvtsi32_si128((i32)v)) : _mm_cvtph_ps(_mm_cvtsi32_si128((i32)v));
    return _mm_cvtsd_f64(_mm_cvtss_sd(_mm_setzero_pd(), f));
}

static u16 half(double v)
{
    u64 b;
    memcpy(&b, &v, 8);
    u32 s = b >> 48 & 0x8000;
    i32 e = (i32)(b >> 52 & 2047) - 1023;
    u64 m = b & 0xFFFFFFFFFFFFF;
    if (e == 1024) return (u16)(s | 0x7C00 | (m ? 0x200 | m >> 42 : 0));
    if (e > 15) return (u16)(s | 0x7C00);
    if (e < -25) return (u16)s;
    m |= 1ull << 52;
    u32 sh = e < -14 ? 42 + (u32)(-14 - e) : 42;
    u64 q = m >> sh, r = m & ((1ull << sh) - 1), h = 1ull << (sh - 1);
    q += r > h || (r == h && q & 1);
    return (u16)(s | (e < -14 ? q : ((u64)(e + 14) << 10) + q));
}

static u64 fbits(double v, u32 sz)
{
    if (sz == 3) return (u64)_mm_cvtsi128_si64(_mm_castpd_si128(_mm_set_sd(v)));
    if (sz == 2) return (u32)_mm_cvtsi128_si32(_mm_castps_si128(_mm_cvtsd_ss(_mm_setzero_ps(), _mm_set_sd(v))));
    return half(v);
}

static u64 sign_bit(u32 sz) { return 1ull << ((8u << sz) - 1); }
static u64 qnan(u32 sz) { return sz == 3 ? 0x7FF8000000000000 : sz == 2 ? 0x7FC00000 : 0x7E00; }
static u64 inf(u32 sz) { return sz == 3 ? 0x7FF0000000000000 : sz == 2 ? 0x7F800000 : 0x7C00; }
static bool is_nan(u64 v, u32 sz) { return (v & ~sign_bit(sz) & ones(sz)) > inf(sz); }
static u64 quiet(u64 v, u32 sz) { return v | (qnan(sz) ^ inf(sz)); }
static bool is_snan(u64 v, u32 sz) { return is_nan(v, sz) && !(v & (qnan(sz) ^ inf(sz))); }

static bool nan2(u64 a, u64 b, u32 sz, u64 *r)
{
    if (is_snan(a, sz)) return *r = quiet(a, sz), true;
    if (is_snan(b, sz)) return *r = quiet(b, sz), true;
    if (is_nan(a, sz)) return *r = a, true;
    if (is_nan(b, sz)) return *r = b, true;
    return false;
}

enum { F_ADD, F_SUB, F_MUL, F_DIV, F_MAX, F_MIN, F_MAXNM, F_MINNM, F_MULX, F_ABD, F_RECPS, F_RSQRTS };

static u64 dflt(u64 v, u32 sz) { return is_nan(v, sz) ? qnan(sz) : v; }

static u64 fma_(u64 a, u64 n, u64 m, u32 sz)
{
    u64 r;
    if (is_snan(a, sz)) return quiet(a, sz);
    if (is_snan(n, sz)) return quiet(n, sz);
    if (is_snan(m, sz)) return quiet(m, sz);
    bool bad = (f64(n, sz) == 0 && (m & ~sign_bit(sz)) == inf(sz)) || (f64(m, sz) == 0 && (n & ~sign_bit(sz)) == inf(sz));
    if (is_nan(a, sz)) return bad ? qnan(sz) : a;
    if (nan2(n, m, sz, &r)) return r;
    if (sz == 2) {
        __m128 x = _mm_fmadd_ss(_mm_castsi128_ps(_mm_cvtsi32_si128((i32)n)), _mm_castsi128_ps(_mm_cvtsi32_si128((i32)m)), _mm_castsi128_ps(_mm_cvtsi32_si128((i32)a)));
        return dflt((u32)_mm_cvtsi128_si32(_mm_castps_si128(x)), sz);
    }
    return dflt(fbits(_mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(f64(n, sz)), _mm_set_sd(f64(m, sz)), _mm_set_sd(f64(a, sz)))), sz), sz);
}

static u64 fop(u32 op, u64 a, u64 b, u32 sz)
{
    u64 r, sb = sign_bit(sz);
    if (op == F_MAXNM || op == F_MINNM) {
        if (is_nan(a, sz) && !is_nan(b, sz) && !is_snan(a, sz)) return b;
        if (is_nan(b, sz) && !is_nan(a, sz) && !is_snan(b, sz)) return a;
        op -= 2;
    }
    if (op == F_RECPS || op == F_RSQRTS) {
        u64 n = a ^ sb;
        if (nan2(n, b, sz, &r)) return r;
        double x = f64(n, sz), y = f64(b, sz);
        if ((isinf(x) && y == 0) || (isinf(y) && x == 0)) return fbits(op == F_RECPS ? 2.0 : 1.5, sz);
        if (op == F_RECPS) return dflt(fma_(fbits(2, sz), n, b, sz), sz);
        if (isinf(x) || isinf(y)) return fbits(x * y, sz);
        if (sz == 3) return dflt(fbits(fma(x / 2, y, 1.5), sz), sz);
        return dflt(fbits((3 + x * y) / 2, sz), sz);
    }
    if (nan2(a, b, sz, &r)) return op == F_ABD ? r & ~sb : r;
    double x = f64(a, sz), y = f64(b, sz);
    switch (op) {
    case F_MAX: return x == y ? a & b : x > y ? a : b;
    case F_MIN: return x == y ? a | b : x < y ? a : b;
    case F_MULX:
        if ((x == 0 && isinf(y)) || (y == 0 && isinf(x))) return fbits(2, sz) | ((a ^ b) & sb);
        op = F_MUL;
    }
    if (sz == 2) {
        float p = (float)x, q = (float)y, v = op == F_ADD ? p + q : op == F_MUL ? p * q : op == F_DIV ? p / q : p - q;
        r = (u32)_mm_cvtsi128_si32(_mm_castps_si128(_mm_set_ss(v)));
    } else {
        r = fbits(op == F_ADD ? x + y : op == F_MUL ? x * y : op == F_DIV ? x / y : x - y, sz);
    }
    r = dflt(r, sz);
    return op == F_ABD ? r & ~sb : r;
}

static u64 fsqrt_(u64 a, u32 sz)
{
    if (is_nan(a, sz)) return quiet(a, sz);
    if (sz == 2) return dflt((u32)_mm_cvtsi128_si32(_mm_castps_si128(_mm_sqrt_ss(_mm_castsi128_ps(_mm_cvtsi32_si128((i32)a))))), sz);
    return dflt(fbits(sqrt(f64(a, sz)), sz), sz);
}

enum { R_N, R_P, R_M, R_Z, R_A };

static double round_mode(double v, u32 mode)
{
    switch (mode) {
    case R_N: return _mm_cvtsd_f64(_mm_round_sd(_mm_setzero_pd(), _mm_set_sd(v), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC));
    case R_P: return ceil(v);
    case R_M: return floor(v);
    case R_Z: return trunc(v);
    default: return round(v);
    }
}

static u64 to_int(double v, u32 mode, bool uns, u32 bits, u32 frac)
{
    if (isnan(v)) return 0;
    v = round_mode(frac ? ldexp(v, (i32)frac) : v, mode);
    u64 m = bits == 64 ? ~0ull : (1ull << bits) - 1;
    if (uns) return v <= 0 ? 0 : v >= ldexp(1, (i32)bits) ? m : (u64)v;
    double lim = ldexp(1, (i32)bits - 1);
    if (v >= lim) return m >> 1;
    if (v <= -lim) return (m >> 1) + 1;
    return (u64)(i64)v & m;
}

static u64 from_int(u64 v, bool uns, u32 bits, u32 frac, u32 sz)
{
    i64 s = sext(v, bits);
    if (bits < 64) v &= (1ull << bits) - 1;
    if (sz == 2) {
        float f = uns ? (float)v : (float)s;
        return fbits(ldexp(f, -(i32)frac), 2);
    }
    if (sz == 1 && bits == 64) {
        u64 a = uns || s >= 0 ? v : 0 - v;
        if (a >> 53) a = a >> 11 << 11 | !!(a & 2047);
        double d = ldexp((double)a, -(i32)frac);
        return fbits(uns || s >= 0 ? d : -d, 1);
    }
    return fbits(ldexp(uns ? (double)v : (double)s, -(i32)frac), sz);
}

static u64 frint(u64 a, u32 mode, u32 sz)
{
    if (is_nan(a, sz)) return quiet(a, sz);
    double v = f64(a, sz);
    return fbits(isinf(v) ? v : copysign(round_mode(v, mode), v), sz);
}

static u64 fconv(u64 a, u32 from, u32 to)
{
    if (is_nan(a, from)) {
        u32 mf = from == 3 ? 52 : from == 2 ? 23 : 10, mt = to == 3 ? 52 : to == 2 ? 23 : 10;
        u64 frac = a & ((1ull << mf) - 1), s = a & sign_bit(from) ? sign_bit(to) : 0;
        return s | qnan(to) | (mt > mf ? frac << (mt - mf) : frac >> (mf - mt));
    }
    return fbits(f64(a, from), to);
}

static u32 recip_est(u32 a)
{
    a = a * 2 + 1;
    u32 b = (1u << 19) / a;
    return (b + 1) / 2;
}

static u32 rsqrt_est(u32 a)
{
    if (a < 256) a = a * 2 + 1;
    else a = (a >> 1 << 1) + 1, a *= 2;
    u32 b = 512;
    while ((u64)a * (b + 1) * (b + 1) < 1u << 28) b++;
    return (b + 1) / 2;
}

static u64 frecpe(u64 a, u32 sz)
{
    if (is_nan(a, sz)) return quiet(a, sz);
    u64 s = a & sign_bit(sz), v = a ^ s;
    if (v == inf(sz)) return s;
    if (!v) return s | inf(sz);
    u32 mb = sz == 3 ? 52 : sz == 2 ? 23 : 10;
    i32 bias = sz == 3 ? 1023 : sz == 2 ? 127 : 15, e = (i32)(v >> mb);
    u64 frac = (v & ((1ull << mb) - 1)) << (52 - mb);
    if (!e) {
        if (v < 1ull << (mb - 2)) return s | inf(sz);
        if (!(frac >> 51)) e = -1, frac <<= 2;
        else frac <<= 1;
        frac &= (1ull << 52) - 1;
    }
    i32 re = 2 * bias - 1 - e;
    u64 f = (u64)(recip_est(256 | (u32)(frac >> 44)) & 255) << 44;
    if (re == 0) f = 1ull << 51 | f >> 1;
    else if (re == -1) f = 1ull << 50 | f >> 2, re = 0;
    return s | (u64)re << mb | f >> (52 - mb);
}

static u64 frsqrte(u64 a, u32 sz)
{
    if (is_nan(a, sz)) return quiet(a, sz);
    u64 s = a & sign_bit(sz);
    if (a == s) return s | inf(sz);
    if (s) return qnan(sz);
    if (a == inf(sz)) return 0;
    u32 mb = sz == 3 ? 52 : sz == 2 ? 23 : 10;
    i32 bias = sz == 3 ? 1023 : sz == 2 ? 127 : 15, e = (i32)(a >> mb);
    u64 frac = (a & ((1ull << mb) - 1)) << (52 - mb);
    if (!e) {
        while (!(frac >> 51)) frac <<= 1, e--;
        frac = (frac << 1) & ((1ull << 52) - 1);
    }
    u32 in = e & 1 ? 128 | (u32)(frac >> 45) : 256 | (u32)(frac >> 44);
    i32 re = (3 * bias - 1 - e) >> 1;
    return (u64)re << mb | (u64)(rsqrt_est(in) & 255) << (mb - 8);
}

static void fcmp_flags(Cpu *c, u64 a, u64 b, u32 sz)
{
    if (is_nan(a, sz) || is_nan(b, sz)) {
        c->nzcv = FC | FV;
        return;
    }
    double x = f64(a, sz), y = f64(b, sz);
    c->nzcv = x == y ? FZ | FC : x < y ? FN : FC;
}

static u64 fcm(u32 op, u64 a, u64 b, u32 sz)
{
    if (is_nan(a, sz) || is_nan(b, sz)) return 0;
    double x = f64(a, sz), y = f64(b, sz);
    bool r = op == 0 ? x == y : op == 1 ? x >= y : op == 2 ? x > y : op == 3 ? fabs(x) >= fabs(y) : fabs(x) > fabs(y);
    return r ? ones(sz) : 0;
}

static u64 sat(Cpu *c, __int128 v, u32 bits, bool uns)
{
    __int128 hi = uns ? ((__int128)1 << bits) - 1 : ((__int128)1 << (bits - 1)) - 1, lo = uns ? 0 : -((__int128)1 << (bits - 1));
    if (v > hi || v < lo) c->fpsr |= 1u << 27, v = v > hi ? hi : lo;
    return (u64)v;
}

static u64 shl_var(Cpu *c, u64 a, i8 n, u32 sz, bool uns, bool satur, bool rnd)
{
    u32 bits = 8u << sz;
    __int128 v = uns ? (__int128)(a & ones(sz)) : (__int128)sext(a, bits);
    if (n >= 0) {
        if (satur) return sat(c, n >= (i8)bits ? (v ? (v < 0 ? -((__int128)1 << 100) : (__int128)1 << 100) : 0) : v << n, bits, uns);
        return n >= (i32)bits ? 0 : (u64)(v << n);
    }
    u32 r = (u32)-n;
    if (r > bits) return rnd || uns || v >= 0 ? 0 : ~0ull;
    if (rnd) v += (__int128)1 << (r - 1);
    return (u64)(v >> r);
}

static u64 poly8(u64 a, u64 b)
{
    u64 r = 0;
    for (u32 k = 0; k < 8; k++) if (b >> k & 1) r ^= a << k;
    return r;
}

static u64 fmlal(u64 d, u16 n, u16 m, bool sub)
{
    if (sub) n ^= 0x8000;
    if (!is_snan(d, 2) && !is_snan(n, 1) && is_snan(m, 1)) return fconv(m, 1, 2);
    if (!is_snan(d, 2) && is_snan(n, 1)) return fconv(n, 1, 2);
    return fma_(d, fconv(n, 1, 2), fconv(m, 1, 2), 2);
}

static bool three_same(Cpu *c, u32 i, bool scalar)
{
    u32 q = scalar ? 0 : i >> 30 & 1, u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 11 & 31;
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], r = {}, *rd = &c->v[i & 31];
    if (op >= 24) {
        u32 fs = 2 + (sz & 1), hi = sz >> 1, k = u << 4 | hi << 3 | (op & 7), cnt = scalar ? 1 : (q ? 16 : 8) >> fs;
        if (!scalar && (u ? op == 25 : op == 29)) {
            u32 half_n = q ? 4 : 2, base = u ? half_n : 0;
            for (u32 e = 0; e < half_n; e++)
                r.s[e] = (u32)fmlal(rd->s[e], n.h[e + base], m.h[e + base], hi);
            *rd = r;
            return true;
        }
        if (!scalar && u && (op == 24 || op == 30 || (op == 26 && !hi))) {
            u32 f = op == 26 ? F_ADD : op == 24 ? (hi ? F_MINNM : F_MAXNM) : hi ? F_MIN : F_MAX;
            for (u32 e = 0; e < cnt / 2; e++) {
                put(&r, fs, e, fop(f, get(&n, fs, 2 * e), get(&n, fs, 2 * e + 1), fs));
                put(&r, fs, e + cnt / 2, fop(f, get(&m, fs, 2 * e), get(&m, fs, 2 * e + 1), fs));
            }
            *rd = r;
            return true;
        }
        for (u32 e = 0; e < cnt; e++) {
            u64 a = get(&n, fs, e), b = get(&m, fs, e), d = get(rd, fs, e), x;
            switch (k) {
            case 0x00: x = fop(F_MAXNM, a, b, fs); break;
            case 0x01: x = fma_(d, a, b, fs); break;
            case 0x02: x = fop(F_ADD, a, b, fs); break;
            case 0x03: x = fop(F_MULX, a, b, fs); break;
            case 0x04: x = fcm(0, a, b, fs); break;
            case 0x06: x = fop(F_MAX, a, b, fs); break;
            case 0x07: x = fop(F_RECPS, a, b, fs); break;
            case 0x08: x = fop(F_MINNM, a, b, fs); break;
            case 0x09: x = fma_(d, a ^ sign_bit(fs), b, fs); break;
            case 0x0A: x = fop(F_SUB, a, b, fs); break;
            case 0x0E: x = fop(F_MIN, a, b, fs); break;
            case 0x0F: x = fop(F_RSQRTS, a, b, fs); break;
            case 0x13: x = fop(F_MUL, a, b, fs); break;
            case 0x14: x = fcm(1, a, b, fs); break;
            case 0x15: x = fcm(3, a, b, fs); break;
            case 0x17: x = fop(F_DIV, a, b, fs); break;
            case 0x1A: x = fop(F_ABD, a, b, fs); break;
            case 0x1C: x = fcm(2, a, b, fs); break;
            case 0x1D: x = fcm(4, a, b, fs); break;
            default: return false;
            }
            put(&r, fs, e, x);
        }
        *rd = r;
        return true;
    }
    if (op == 3) {
        u64 w = q ? 2 : 1;
        for (u32 e = 0; e < w; e++) {
            u64 a = n.d[e], b = m.d[e], d = rd->d[e];
            switch (u << 2 | sz) {
            case 0: r.d[e] = a & b; break;
            case 1: r.d[e] = a & ~b; break;
            case 2: r.d[e] = a | b; break;
            case 3: r.d[e] = a | ~b; break;
            case 4: r.d[e] = a ^ b; break;
            case 5: r.d[e] = (a & d) | (b & ~d); break;
            case 6: r.d[e] = (a & b) | (d & ~b); break;
            case 7: r.d[e] = (a & ~b) | (d & b); break;
            }
        }
        *rd = r;
        return true;
    }
    u32 cnt = scalar ? 1 : (q ? 16 : 8) >> sz, bits = 8u << sz;
    u64 mk = ones(sz);
    if (op == 20 || op == 21 || (op == 23 && !u)) {
        for (u32 e = 0; e < cnt; e++) {
            const V *s = e < cnt / 2 ? &n : &m;
            u32 k = e % (cnt / 2) * 2;
            u64 a = get(s, sz, k), b = get(s, sz, k + 1);
            i64 sa = sext(a, bits), sb = sext(b, bits);
            put(&r, sz, e, op == 23 ? a + b : op == 20 ? (u ? max(a, b) : (u64)max(sa, sb)) : u ? min(a, b) : (u64)min(sa, sb));
        }
        *rd = r;
        return true;
    }
    for (u32 e = 0; e < cnt; e++) {
        u64 a = get(&n, sz, e), b = get(&m, sz, e), d = get(rd, sz, e), x;
        i64 sa = sext(a, bits), sb = sext(b, bits);
        __int128 wa = u ? (__int128)a : sa, wb = u ? (__int128)b : sb;
        switch (op) {
        case 0: x = (u64)((wa + wb) >> 1); break;
        case 1: x = sat(c, wa + wb, bits, u); break;
        case 2: x = (u64)((wa + wb + 1) >> 1); break;
        case 4: x = (u64)((wa - wb) >> 1); break;
        case 5: x = sat(c, wa - wb, bits, u); break;
        case 6: x = wa > wb ? mk : 0; break;
        case 7: x = wa >= wb ? mk : 0; break;
        case 8: case 9: case 10: case 11: x = shl_var(c, a, (i8)b, sz, u, op & 1, op & 2); break;
        case 12: x = wa > wb ? a : b; break;
        case 13: x = wa < wb ? a : b; break;
        case 14: x = (u64)(wa > wb ? wa - wb : wb - wa); break;
        case 15: x = d + (u64)(wa > wb ? wa - wb : wb - wa); break;
        case 16: x = u ? a - b : a + b; break;
        case 17: x = u ? (a == b ? mk : 0) : a & b ? mk : 0; break;
        case 18: x = u ? d - a * b : d + a * b; break;
        case 19: x = u ? poly8(a, b) : a * b; break;
        case 22: x = sat(c, ((__int128)sa * sb * 2 + (u ? (__int128)1 << (bits - 1) : 0)) >> bits, bits, false); break;
        default: return false;
        }
        put(&r, sz, e, x);
    }
    *rd = r;
    return true;
}

static bool three_same_fp16(Cpu *c, u32 i, bool scalar)
{
    u32 k = (i >> 29 & 1) << 4 | (i >> 23 & 1) << 3 | (i >> 11 & 7), cnt = scalar ? 1 : i >> 30 & 1 ? 8 : 4;
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], r = {}, *rd = &c->v[i & 31];
    u32 pair = k == 0x10 ? F_MAXNM : k == 0x12 ? F_ADD : k == 0x16 ? F_MAX : k == 0x18 ? F_MINNM : k == 0x1E ? F_MIN : 99;
    if (pair != 99 && !scalar) {
        for (u32 e = 0; e < cnt / 2; e++) {
            r.h[e] = (u16)fop(pair, n.h[2 * e], n.h[2 * e + 1], 1);
            r.h[e + cnt / 2] = (u16)fop(pair, m.h[2 * e], m.h[2 * e + 1], 1);
        }
        *rd = r;
        return true;
    }
    for (u32 e = 0; e < cnt; e++) {
        u64 a = n.h[e], b = m.h[e], d = rd->h[e], x;
        switch (k) {
        case 0x00: x = fop(F_MAXNM, a, b, 1); break;
        case 0x01: x = fma_(d, a, b, 1); break;
        case 0x02: x = fop(F_ADD, a, b, 1); break;
        case 0x03: x = fop(F_MULX, a, b, 1); break;
        case 0x04: x = fcm(0, a, b, 1); break;
        case 0x06: x = fop(F_MAX, a, b, 1); break;
        case 0x07: x = fop(F_RECPS, a, b, 1); break;
        case 0x08: x = fop(F_MINNM, a, b, 1); break;
        case 0x09: x = fma_(d, a ^ 0x8000, b, 1); break;
        case 0x0A: x = fop(F_SUB, a, b, 1); break;
        case 0x0E: x = fop(F_MIN, a, b, 1); break;
        case 0x0F: x = fop(F_RSQRTS, a, b, 1); break;
        case 0x13: x = fop(F_MUL, a, b, 1); break;
        case 0x14: x = fcm(1, a, b, 1); break;
        case 0x15: x = fcm(3, a, b, 1); break;
        case 0x17: x = fop(F_DIV, a, b, 1); break;
        case 0x1A: x = fop(F_ABD, a, b, 1); break;
        case 0x1C: x = fcm(2, a, b, 1); break;
        case 0x1D: x = fcm(4, a, b, 1); break;
        default: return false;
        }
        r.h[e] = (u16)x;
    }
    *rd = r;
    return true;
}

static bool fp_misc(Cpu *c, u32 i, bool scalar, u32 fs)
{
    u32 q = i >> 30 & 1, k = (i >> 29 & 1) << 6 | (i >> 23 & 1) << 5 | (i >> 12 & 31), cnt = scalar ? 1 : (q ? 16 : 8) >> fs, bits = 8u << fs;
    V n = c->v[i >> 5 & 31], r = {};
    u32 rm = c->fpcr >> 22 & 3;
    for (u32 e = 0; e < cnt; e++) {
        u64 a = get(&n, fs, e), x;
        double v = f64(a, fs);
        switch (k) {
        case 0x18: x = frint(a, R_N, fs); break;
        case 0x19: x = frint(a, R_M, fs); break;
        case 0x1A: x = to_int(v, R_N, false, bits, 0); break;
        case 0x1B: x = to_int(v, R_M, false, bits, 0); break;
        case 0x1C: x = to_int(v, R_A, false, bits, 0); break;
        case 0x1D: x = from_int(a, false, bits, 0, fs); break;
        case 0x2C: x = fcm(2, a, 0, fs); break;
        case 0x2D: x = fcm(0, a, 0, fs); break;
        case 0x2E: x = fcm(2, 0, a, fs); break;
        case 0x2F: x = a & ~sign_bit(fs); break;
        case 0x38: x = frint(a, R_P, fs); break;
        case 0x39: x = frint(a, R_Z, fs); break;
        case 0x3A: x = to_int(v, R_P, false, bits, 0); break;
        case 0x3B: x = to_int(v, R_Z, false, bits, 0); break;
        case 0x3D: x = frecpe(a, fs); break;
        case 0x3F: {
            if (!scalar) return false;
            u32 mb = fs == 3 ? 52 : fs == 2 ? 23 : 10;
            u64 ex = a & inf(fs);
            x = is_nan(a, fs) ? quiet(a, fs) : (a & sign_bit(fs)) | (ex ? ~ex & inf(fs) : inf(fs) - (1ull << mb));
            break;
        }
        case 0x58: x = frint(a, R_A, fs); break;
        case 0x59: x = frint(a, rm, fs); break;
        case 0x5A: x = to_int(v, R_N, true, bits, 0); break;
        case 0x5B: x = to_int(v, R_M, true, bits, 0); break;
        case 0x5C: x = to_int(v, R_A, true, bits, 0); break;
        case 0x5D: x = from_int(a, true, bits, 0, fs); break;
        case 0x6C: x = fcm(1, a, 0, fs); break;
        case 0x6D: x = fcm(1, 0, a, fs); break;
        case 0x6F: x = a ^ sign_bit(fs); break;
        case 0x79: x = frint(a, rm, fs); break;
        case 0x7A: x = to_int(v, R_P, true, bits, 0); break;
        case 0x7B: x = to_int(v, R_Z, true, bits, 0); break;
        case 0x7D: x = frsqrte(a, fs); break;
        case 0x7F: x = fsqrt_(a, fs); break;
        default: return false;
        }
        put(&r, fs, e, x);
    }
    c->v[i & 31] = r;
    return true;
}

static bool two_misc(Cpu *c, u32 i, bool scalar)
{
    u32 q = i >> 30 & 1, u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 12 & 31;
    V n = c->v[i >> 5 & 31], r = {}, *rd = &c->v[i & 31];
    u32 cnt = scalar ? 1 : (q ? 16 : 8) >> sz, bits = 8u << sz, up = scalar ? 0 : q;
    u64 mk = ones(sz);
    if (op == 22 || op == 23) {
        u32 hi = sz >> 1, w = sz & 1;
        if (hi) return false;
        if (op == 22) {
            u32 to = 1 + w, k = 8 >> to;
            if (up) r.d[0] = rd->d[0];
            if (scalar) k = 1;
            for (u32 e = 0; e < k; e++) {
                u64 a = get(&n, to + 1, e), x;
                if (u) {
                    x = fconv(a, 3, 2);
                    double d = f64(a, 3);
                    if (!is_nan(a, 3)) {
                        float f = (float)d;
                        u32 b;
                        memcpy(&b, &f, 4);
                        if ((double)f != d && !(b & 1)) b += fabs((double)f) < fabs(d) ? 1 : -1;
                        else if (isinf(f) && !isinf(d)) b--;
                        x = b;
                    }
                } else {
                    x = fconv(a, to + 1, to);
                }
                put(&r, to, e + (up ? k : 0), x);
            }
        } else {
            u32 from = 1 + w, k = 8 >> from;
            for (u32 e = 0; e < k; e++) put(&r, from + 1, e, fconv(get(&n, from, e + (up ? k : 0)), from, from + 1));
        }
        *rd = r;
        return true;
    }
    if (op >= 24 || (op >= 12 && op <= 15)) {
        u32 fs = 2 + (sz & 1);
        if (op == 28 && sz >> 1) {
            for (u32 e = 0; e < (q ? 4u : 2u); e++) {
                u32 a = n.s[e];
                if (u) r.s[e] = a >> 30 ? rsqrt_est(a >> 23) << 23 : ~0u;
                else r.s[e] = a >> 31 ? recip_est(a >> 23) << 23 : ~0u;
            }
            *rd = r;
            return true;
        }
        if (op == 30 || (op == 31 && !(sz >> 1))) {
            if (scalar) return false;
            for (u32 e = 0; e < (q ? 16u : 8u) >> fs; e++) {
                u64 a = get(&n, fs, e);
                double v = is_nan(a, fs) ? 0 : round_mode(f64(a, fs), u ? c->fpcr >> 22 & 3 : R_Z), lim = op == 30 ? 2147483648.0 : 9223372036854775808.0;
                bool bad = is_nan(a, fs) || v >= lim || v < -lim;
                put(&r, fs, e, bad ? fbits(-lim, fs) : fbits(copysign(v, f64(a, fs)), fs));
            }
            *rd = r;
            return true;
        }
        return fp_misc(c, i, scalar, fs);
    }
    if (op == 18 || op == 20) {
        if (sz == 3) return false;
        u32 k = scalar ? 1 : 8 >> sz;
        if (op == 18 && u == 0 && scalar) return false;
        if (up) r.d[0] = rd->d[0];
        for (u32 e = 0; e < k; e++) {
            u64 a = get(&n, sz + 1, e);
            i64 s = sext(a, bits * 2);
            put(&r, sz, e + (up ? k : 0), op == 18 ? (u ? sat(c, s, bits, true) : a) : u ? sat(c, a, bits, true) : sat(c, s, bits, false));
        }
        *rd = r;
        return true;
    }
    if (op == 19) {
        u32 k = 8 >> sz;
        for (u32 e = 0; e < k; e++) put(&r, sz + 1, e, get(&n, sz, e + (up ? k : 0)) << bits);
        *rd = r;
        return true;
    }
    if (op == 2 || op == 6) {
        for (u32 e = 0; e < cnt / 2; e++) {
            u64 x = u ? get(&n, sz, 2 * e) + get(&n, sz, 2 * e + 1) : (u64)(sget(&n, sz, 2 * e) + sget(&n, sz, 2 * e + 1));
            put(&r, sz + 1, e, op == 6 ? x + get(rd, sz + 1, e) : x);
        }
        *rd = r;
        return true;
    }
    if (op == 0 || (op == 1 && !u)) {
        u32 grp = (op ? 2 : u ? 4 : 8) >> sz;
        for (u32 e = 0; e < cnt; e++) put(&r, sz, e, get(&n, sz, e ^ (grp - 1)));
        *rd = r;
        return true;
    }
    if (op == 5) {
        for (u32 e = 0; e < (q ? 16u : 8u); e++) {
            u32 a = n.b[e];
            if (!u) a = _mm_popcnt_u32(a);
            else if (!sz) a = ~a;
            else a = (a * 0x0202020202ull & 0x010884422010ull) % 1023;
            r.b[e] = (u8)a;
        }
        *rd = r;
        return true;
    }
    for (u32 e = 0; e < cnt; e++) {
        u64 a = get(&n, sz, e), d = get(rd, sz, e), x;
        i64 s = sext(a, bits);
        switch (op) {
        case 3: x = u ? sat(c, (__int128)d + s, bits, true) : sat(c, (__int128)sext(d, bits) + a, bits, false); break;
        case 4: {
            u64 t = u ? a : a ^ (u64)(s >> 63 & (i64)mk);
            x = _lzcnt_u64(t << (64 - bits));
            x = min(x, (u64)bits) - !u;
            break;
        }
        case 7: x = sat(c, u ? -(__int128)s : s < 0 ? -(__int128)s : s, bits, false); break;
        case 8: x = (u ? s >= 0 : s > 0) ? mk : 0; break;
        case 9: x = (u ? s <= 0 : s == 0) ? mk : 0; break;
        case 10: x = s < 0 ? mk : 0; break;
        case 11: x = u ? 0 - a : (u64)(s < 0 ? -(u64)s : (u64)s); break;
        default: return false;
        }
        put(&r, sz, e, x);
    }
    *rd = r;
    return true;
}

static bool across(Cpu *c, u32 i)
{
    u32 q = i >> 30 & 1, u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 12 & 31, cnt = (q ? 16 : 8) >> sz;
    V n = c->v[i >> 5 & 31], r = {};
    if (op == 12 || op == 15) {
        u32 fs = u ? 2 : 1, f = op == 12 ? (sz >> 1 ? F_MINNM : F_MAXNM) : sz >> 1 ? F_MIN : F_MAX, k = u ? 4 : q ? 8 : 4;
        u64 t[8];
        for (u32 e = 0; e < k; e++) t[e] = get(&n, fs, e);
        for (; k > 1; k /= 2) for (u32 e = 0; e < k / 2; e++) t[e] = fop(f, t[2 * e], t[2 * e + 1], fs);
        put(&r, fs, 0, t[0]);
        c->v[i & 31] = r;
        return true;
    }
    u64 a = u ? get(&n, sz, 0) : (u64)sget(&n, sz, 0);
    for (u32 e = 1; e < cnt; e++) {
        u64 b = u ? get(&n, sz, e) : (u64)sget(&n, sz, e);
        switch (op) {
        case 3: case 27: a += b; break;
        case 10: a = u ? max(a, b) : (u64)max((i64)a, (i64)b); break;
        case 26: a = u ? min(a, b) : (u64)min((i64)a, (i64)b); break;
        default: return false;
        }
    }
    put(&r, op == 3 ? sz + 1 : sz, 0, a);
    c->v[i & 31] = r;
    return true;
}

static bool three_diff(Cpu *c, u32 i, bool scalar)
{
    u32 q = scalar ? 0 : i >> 30 & 1, u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 12 & 15, bits = 8u << sz, k = scalar ? 1 : 8 >> sz, h = q ? 8 >> sz : 0;
    if (scalar && (u || op < 9 || !(op & 1))) return false;
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], r = {}, *rd = &c->v[i & 31];
    if (op == 14 && !u) {
        if (sz == 0) for (u32 e = 0; e < 8; e++) r.h[e] = (u16)poly8(n.b[e + h], m.b[e + h]);
        else if (sz == 3) r.m = q ? _mm_clmulepi64_si128(n.m, m.m, 0x11) : _mm_clmulepi64_si128(n.m, m.m, 0);
        else return false;
        *rd = r;
        return true;
    }
    if (sz == 3) return false;
    if (op == 4 || op == 6) {
        if (q) r.d[0] = rd->d[0];
        for (u32 e = 0; e < k; e++) {
            u64 a = get(&n, sz + 1, e), b = get(&m, sz + 1, e), x = op == 4 ? a + b : a - b;
            if (u) x += 1ull << (bits - 1);
            put(&r, sz, e + h, x >> bits);
        }
        *rd = r;
        return true;
    }
    for (u32 e = 0; e < k; e++) {
        u64 a = u ? get(&n, sz, e + h) : (u64)sget(&n, sz, e + h), b = u ? get(&m, sz, e + h) : (u64)sget(&m, sz, e + h);
        u64 d = get(rd, sz + 1, e), w = get(&n, sz + 1, e), ab = (i64)a > (i64)b ? a - b : b - a, x;
        i64 sd = sext(d, bits * 2);
        switch (op) {
        case 0: x = a + b; break;
        case 1: x = w + b; break;
        case 2: x = a - b; break;
        case 3: x = w - b; break;
        case 5: x = d + ab; break;
        case 7: x = ab; break;
        case 8: x = d + a * b; break;
        case 9: x = sat(c, (__int128)sd + (i64)sat(c, (__int128)(i64)a * (i64)b * 2, bits * 2, false), bits * 2, false); break;
        case 10: x = d - a * b; break;
        case 11: x = sat(c, (__int128)sd - (i64)sat(c, (__int128)(i64)a * (i64)b * 2, bits * 2, false), bits * 2, false); break;
        case 12: x = a * b; break;
        case 13: x = sat(c, (__int128)(i64)a * (i64)b * 2, bits * 2, false); break;
        default: return false;
        }
        put(&r, sz + 1, e, x);
    }
    *rd = r;
    return true;
}

static u64 rdmlah(Cpu *c, i64 d, i64 a, i64 b, u32 bits, bool sub)
{
    __int128 p = (__int128)a * b * 2, t = ((__int128)d << bits) + (sub ? -p : p) + ((__int128)1 << (bits - 1));
    return sat(c, t >> bits, bits, false);
}

static void fcmla(V *rd, const V *n, const V *m, u32 rot, u32 fs, u32 cnt, i32 idx)
{
    V r = *rd;
    u64 sb = sign_bit(fs);
    for (u32 e = 0; e < cnt / 2; e++) {
        u32 k = idx < 0 ? e : (u32)idx;
        u64 nr = get(n, fs, 2 * e), ni = get(n, fs, 2 * e + 1), mr = get(m, fs, 2 * k), mi = get(m, fs, 2 * k + 1);
        u64 e1 = rot == 0 ? mr : rot == 1 ? mi ^ sb : rot == 2 ? mr ^ sb : mi, e3 = rot == 0 ? mi : rot == 1 ? mr : rot == 2 ? mi ^ sb : mr ^ sb;
        u64 e2 = rot & 1 ? ni : nr;
        put(&r, fs, 2 * e, fma_(get(rd, fs, 2 * e), e2, e1, fs));
        put(&r, fs, 2 * e + 1, fma_(get(rd, fs, 2 * e + 1), e2, e3, fs));
    }
    *rd = r;
}

static bool three_extra(Cpu *c, u32 i, bool scalar)
{
    u32 q = i >> 30 & 1, u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 11 & 15, cnt = scalar ? 1 : (q ? 16 : 8) >> sz;
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], *rd = &c->v[i & 31], r = {};
    if (op < 2 && u) {
        for (u32 e = 0; e < cnt; e++) put(&r, sz, e, rdmlah(c, sget(rd, sz, e), sget(&n, sz, e), sget(&m, sz, e), 8u << sz, op));
    } else if (op == 2 && sz == 2) {
        for (u32 e = 0; e < (q ? 4u : 2u); e++) {
            u32 t = rd->s[e];
            for (u32 k = e * 4; k < e * 4 + 4; k++) t += u ? (u32)n.b[k] * m.b[k] : (u32)(n.sb[k] * m.sb[k]);
            r.s[e] = t;
        }
    } else if (op >= 8 && op < 12 && u) {
        if (!q) rd->d[1] = 0;
        fcmla(rd, &n, &m, op & 3, sz, cnt, -1);
        return true;
    } else if ((op == 12 || op == 14) && u) {
        u64 sb = sign_bit(sz);
        for (u32 e = 0; e < cnt / 2; e++) {
            u64 a = get(&m, sz, 2 * e + 1), b = get(&m, sz, 2 * e);
            put(&r, sz, 2 * e, fop(F_ADD, get(&n, sz, 2 * e), op == 12 ? a ^ sb : a, sz));
            put(&r, sz, 2 * e + 1, fop(F_ADD, get(&n, sz, 2 * e + 1), op == 12 ? b : b ^ sb, sz));
        }
    } else {
        return false;
    }
    *rd = r;
    return true;
}

static bool copy(Cpu *c, u32 i)
{
    u32 q = i >> 30 & 1, op = i >> 29 & 1, imm5 = i >> 16 & 31, imm4 = i >> 11 & 15, rd = i & 31, rn = i >> 5 & 31;
    if (!(imm5 & 15)) return false;
    u32 sz = _tzcnt_u32(imm5), e = imm5 >> (sz + 1);
    V r = {};
    if (op) {
        put(&c->v[rd], sz, e, get(&c->v[rn], sz, imm4 >> sz));
        return true;
    }
    switch (imm4) {
    case 0: case 1: {
        u64 v = imm4 ? zr(c, rn) : get(&c->v[rn], sz, e);
        for (u32 k = 0; k < (q ? 16u : 8u) >> sz; k++) put(&r, sz, k, v);
        c->v[rd] = r;
        return true;
    }
    case 3: put(&c->v[rd], sz, e, zr(c, rn)); return true;
    case 5: {
        u64 v = (u64)sget(&c->v[rn], sz, e);
        set_zr(c, rd, q ? v : (u32)v);
        return true;
    }
    case 7: set_zr(c, rd, get(&c->v[rn], sz, e)); return true;
    }
    return false;
}

static u64 fp_imm(u32 imm8, u32 sz)
{
    u64 s = imm8 >> 7, b = imm8 >> 6 & 1, lo = imm8 & 63;
    if (sz == 3) return s << 63 | (b ? 0x3FC0000000000000 : 0x4000000000000000) | lo << 48;
    if (sz == 2) return s << 31 | (b ? 0x3E000000 : 0x40000000) | lo << 19;
    return s << 15 | (b ? 0x3000 : 0x4000) | lo << 6;
}

static bool mod_imm(Cpu *c, u32 i)
{
    u32 q = i >> 30 & 1, op = i >> 29 & 1, cm = i >> 12 & 15, o2 = i >> 11 & 1, rd = i & 31, imm8 = (i >> 16 & 7) << 5 | (i >> 5 & 31);
    u64 v;
    if (o2) {
        if (cm != 15 || op) return false;
        v = fp_imm(imm8, 1) * 0x0001000100010001;
    } else if (cm < 8) {
        v = ((u64)imm8 << (cm >> 1) * 8) * 0x0000000100000001;
    } else if (cm < 12) {
        v = ((u64)imm8 << (cm >> 1 & 1) * 8) * 0x0001000100010001;
    } else if (cm < 14) {
        v = (cm & 1 ? (u64)imm8 << 16 | 0xFFFF : (u64)imm8 << 8 | 0xFF) * 0x0000000100000001;
    } else if (cm == 14) {
        v = op ? _pdep_u64(imm8, 0x0101010101010101) * 255 : imm8 * 0x0101010101010101;
    } else {
        v = op ? fp_imm(imm8, 3) : fp_imm(imm8, 2) * 0x0000000100000001;
    }
    V r = {.d = {v, q ? v : 0}}, d = c->v[rd];
    if (cm < 12 && cm & 1) {
        for (u32 k = 0; k <= q; k++) r.d[k] = op ? d.d[k] & ~v : d.d[k] | v;
    } else if (op && cm < 14) {
        r.d[0] = ~v;
        r.d[1] = q ? ~v : 0;
    }
    c->v[rd] = r;
    return true;
}

static bool shift_imm(Cpu *c, u32 i, bool scalar)
{
    u32 q = scalar ? 0 : i >> 30 & 1, u = i >> 29 & 1, hb = i >> 16 & 127, op = i >> 11 & 31;
    V n = c->v[i >> 5 & 31], r = {}, *rd = &c->v[i & 31];
    if (!(hb >> 3)) return false;
    u32 sz = 31 - _lzcnt_u32(hb >> 3), bits = 8u << sz, cnt = scalar ? 1 : (q ? 16 : 8) >> sz, rs = 2 * bits - hb, ls = hb - bits;
    u64 mk = ones(sz);
    if (op >= 16 && op <= 19) {
        u32 k = scalar ? 1 : 8 >> sz, h = q ? 8 >> sz : 0;
        if (sz == 3) return false;
        if (q) r.d[0] = rd->d[0];
        for (u32 e = 0; e < k; e++) {
            u64 a = get(&n, sz + 1, e);
            i64 s = sext(a, bits * 2);
            __int128 rnd = op & 1 ? (__int128)1 << (rs - 1) : 0, x = u && op >= 18 ? ((__int128)a + rnd) >> rs : ((__int128)s + rnd) >> rs;
            put(&r, sz, e + h, op < 18 ? (u ? sat(c, x, bits, true) : (u64)x) : sat(c, x, bits, u));
        }
        *rd = r;
        return true;
    }
    if (op == 20) {
        u32 k = 8 >> sz, h = q ? k : 0;
        if (sz == 3) return false;
        for (u32 e = 0; e < k; e++) put(&r, sz + 1, e, (u ? get(&n, sz, e + h) : (u64)sget(&n, sz, e + h)) << ls);
        *rd = r;
        return true;
    }
    for (u32 e = 0; e < cnt; e++) {
        u64 a = get(&n, sz, e), d = get(rd, sz, e), x;
        i64 s = sext(a, bits);
        __int128 w = u ? (__int128)a : s;
        switch (op) {
        case 0: x = (u64)(w >> rs); break;
        case 2: x = d + (u64)(w >> rs); break;
        case 4: x = (u64)((w + ((__int128)1 << (rs - 1))) >> rs); break;
        case 6: x = d + (u64)((w + ((__int128)1 << (rs - 1))) >> rs); break;
        case 8: {
            if (!u) return false;
            u64 t = rs == 64 ? 0 : a >> rs, keep = rs == bits ? mk : mk & ~(mk >> rs);
            x = (d & keep) | t;
            break;
        }
        case 10: x = u ? (d & ((1ull << ls) - 1)) | a << ls : a << ls; break;
        case 12: if (!u) return false; x = sat(c, (__int128)s << ls, bits, true); break;
        case 14: x = sat(c, w << ls, bits, u); break;
        case 28: x = from_int(a, u, bits, rs, sz); break;
        case 31: x = to_int(f64(a, sz), R_Z, u, bits, rs); break;
        default: return false;
        }
        put(&r, sz, e, x);
    }
    *rd = r;
    return true;
}

static bool by_element(Cpu *c, u32 i, bool scalar)
{
    u32 q = scalar ? 0 : i >> 30 & 1, u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 12 & 15, l = i >> 21 & 1, mb = i >> 20 & 1, h = i >> 11 & 1;
    V n = c->v[i >> 5 & 31], r = {}, *rd = &c->v[i & 31];
    u32 k = u << 4 | op;
    bool fp = k == 1 || k == 5 || k == 9 || k == 0x19, cm = u && (op & 9) == 1;
    if (cm) {
        V m = c->v[i >> 16 & 31];
        u32 cnt = (q ? 16 : 8) >> sz;
        if (sz != 1 && sz != 2) return false;
        if (!q) rd->d[1] = 0;
        fcmla(rd, &n, &m, op >> 1 & 3, sz, cnt, sz == 1 ? (i32)(h << 1 | l) : (i32)h);
        return true;
    }
    if (k == 14 || k == 0x1E) {
        V m = c->v[i >> 16 & 31];
        u32 w = m.s[h << 1 | l];
        for (u32 e = 0; e < (q ? 4u : 2u); e++) {
            u32 t = rd->s[e];
            for (u32 b = 0; b < 4; b++) t += u ? (u32)n.b[e * 4 + b] * (u8)(w >> b * 8) : (u32)(n.sb[e * 4 + b] * (i8)(w >> b * 8));
            r.s[e] = t;
        }
        *rd = r;
        return true;
    }
    if (sz == 2 && !scalar && (u ? op == 8 || op == 12 : op == 0 || op == 4)) {
        u32 half_n = q ? 4 : 2, base = u ? half_n : 0;
        u16 m = c->v[i >> 16 & 15].h[h << 2 | l << 1 | mb];
        for (u32 e = 0; e < half_n; e++) r.s[e] = (u32)fmlal(rd->s[e], n.h[e + base], m, op & 4);
        *rd = r;
        return true;
    }
    u32 es = fp ? (sz == 0 ? 1 : sz) : sz;
    if (es < 1 || (es == 3 && !fp)) return false;
    u32 idx = es == 1 ? h << 2 | l << 1 | mb : es == 2 ? h << 1 | l : h, rm = es == 1 ? i >> 16 & 15 : i >> 16 & 31, bits = 8u << es;
    u64 b = get(&c->v[rm], es, idx);
    i64 sb = sext(b, bits);
    u32 cnt = scalar ? 1 : (q ? 16 : 8) >> es;
    bool wide = op == 2 || op == 3 || op == 6 || op == 7 || op == 10 || op == 11;
    if (wide) {
        u32 half_n = scalar ? 1 : 8 >> es, base = q ? half_n : 0;
        for (u32 e = 0; e < half_n; e++) {
            u64 a = get(&n, es, e + base), d = get(rd, es + 1, e), x;
            i64 sa = sext(a, bits), sd = sext(d, bits * 2);
            u64 p = u ? a * b : (u64)(sa * sb);
            switch (op) {
            case 2: x = d + p; break;
            case 6: x = d - p; break;
            case 10: x = p; break;
            case 3: x = sat(c, (__int128)sd + (i64)sat(c, (__int128)sa * sb * 2, bits * 2, false), bits * 2, false); break;
            case 7: x = sat(c, (__int128)sd - (i64)sat(c, (__int128)sa * sb * 2, bits * 2, false), bits * 2, false); break;
            default: x = sat(c, (__int128)sa * sb * 2, bits * 2, false);
            }
            put(&r, es + 1, e, x);
        }
        *rd = r;
        return true;
    }
    for (u32 e = 0; e < cnt; e++) {
        u64 a = get(&n, es, e), d = get(rd, es, e), x;
        i64 sa = sext(a, bits);
        switch (k) {
        case 0x01: x = fma_(d, a, b, es); break;
        case 0x05: x = fma_(d, a ^ sign_bit(es), b, es); break;
        case 0x09: x = fop(F_MUL, a, b, es); break;
        case 0x19: x = fop(F_MULX, a, b, es); break;
        case 0x10: x = d + a * b; break;
        case 0x14: x = d - a * b; break;
        case 0x08: x = a * b; break;
        case 0x0C: case 0x0D: x = sat(c, ((__int128)sa * sb * 2 + (op & 1 ? (__int128)1 << (bits - 1) : 0)) >> bits, bits, false); break;
        case 0x1D: case 0x1F: x = rdmlah(c, sext(d, bits), sa, sb, bits, op == 15); break;
        default: return false;
        }
        put(&r, es, e, x);
    }
    *rd = r;
    return true;
}

static bool permute(Cpu *c, u32 i)
{
    u32 q = i >> 30 & 1, sz = i >> 22 & 3, op = i >> 12 & 7, cnt = (q ? 16 : 8) >> sz, p = op >> 2;
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], r = {};
    for (u32 e = 0; e < cnt; e++) {
        u64 x;
        switch (op & 3) {
        case 1: x = e < cnt / 2 ? get(&n, sz, 2 * e + p) : get(&m, sz, 2 * (e - cnt / 2) + p); break;
        case 2: x = get(e & 1 ? &m : &n, sz, (e & ~1u) + p); break;
        case 3: x = get(e & 1 ? &m : &n, sz, e / 2 + (p ? cnt / 2 : 0)); break;
        default: return false;
        }
        put(&r, sz, e, x);
    }
    c->v[i & 31] = r;
    return true;
}

static bool table_lookup(Cpu *c, u32 i)
{
    u32 q = i >> 30 & 1, len = (i >> 13 & 3) + 1, rn = i >> 5 & 31;
    V t[4], m = c->v[i >> 16 & 31], r = {}, *rd = &c->v[i & 31];
    for (u32 k = 0; k < len; k++) t[k] = c->v[(rn + k) & 31];
    for (u32 e = 0; e < (q ? 16u : 8u); e++) r.b[e] = m.b[e] < len * 16 ? ((u8 *)t)[m.b[e]] : i >> 12 & 1 ? rd->b[e] : 0;
    *rd = r;
    return true;
}

static bool aes(Cpu *c, u32 i)
{
    V n = c->v[i >> 5 & 31], *rd = &c->v[i & 31];
    const __m128i z = _mm_setzero_si128();
    switch (i >> 12 & 31) {
    case 4: rd->m = _mm_aesenclast_si128(_mm_xor_si128(rd->m, n.m), z); return true;
    case 5: rd->m = _mm_aesdeclast_si128(_mm_xor_si128(rd->m, n.m), z); return true;
    case 6: rd->m = _mm_aesenc_si128(_mm_aesdeclast_si128(n.m, z), z); return true;
    case 7: rd->m = _mm_aesimc_si128(n.m); return true;
    }
    return false;
}

static u32 sha_ch(u32 x, u32 y, u32 z) { return ((y ^ z) & x) ^ z; }
static u32 sha_maj(u32 x, u32 y, u32 z) { return (x & y) | ((x | y) & z); }

static bool sha(Cpu *c, u32 i)
{
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], *rd = &c->v[i & 31], d = *rd, r = d;
    if ((i & 0xFF3E0C00) == 0x5E280800) {
        switch (i >> 12 & 31) {
        case 0: r = (V){.s = {_rotl(n.s[0], 30)}}; break;
        case 1: {
            V t = {.s = {d.s[0] ^ n.s[1], d.s[1] ^ n.s[2], d.s[2] ^ n.s[3], d.s[3]}};
            for (u32 e = 0; e < 4; e++) r.s[e] = _rotl(t.s[e], 1);
            r.s[3] ^= _rotl(t.s[0], 2);
            break;
        }
        case 2:
            for (u32 e = 0; e < 4; e++) {
                u32 t = e < 3 ? d.s[e + 1] : n.s[0];
                r.s[e] = d.s[e] + (_rotr(t, 7) ^ _rotr(t, 18) ^ t >> 3);
            }
            break;
        default: return false;
        }
        *rd = r;
        return true;
    }
    u32 op = i >> 12 & 7;
    if (op < 3) {
        u32 y = n.s[0];
        for (u32 e = 0; e < 4; e++) {
            u32 f = op == 0 ? sha_ch(r.s[1], r.s[2], r.s[3]) : op == 1 ? r.s[1] ^ r.s[2] ^ r.s[3] : sha_maj(r.s[1], r.s[2], r.s[3]);
            u32 t = y + _rotl(r.s[0], 5) + f + m.s[e];
            y = r.s[3];
            r = (V){.s = {t, r.s[0], _rotl(r.s[1], 30), r.s[2]}};
        }
    } else if (op == 3) {
        r = (V){.s = {d.s[2] ^ d.s[0] ^ m.s[0], d.s[3] ^ d.s[1] ^ m.s[1], n.s[0] ^ d.s[2] ^ m.s[2], n.s[1] ^ d.s[3] ^ m.s[3]}};
    } else if (op == 4 || op == 5) {
        V x = op == 4 ? d : n, y = op == 4 ? n : d;
        for (u32 e = 0; e < 4; e++) {
            u32 t = y.s[3] + (_rotr(y.s[0], 6) ^ _rotr(y.s[0], 11) ^ _rotr(y.s[0], 25)) + sha_ch(y.s[0], y.s[1], y.s[2]) + m.s[e];
            u32 x3 = x.s[3] + t, y3 = t + (_rotr(x.s[0], 2) ^ _rotr(x.s[0], 13) ^ _rotr(x.s[0], 22)) + sha_maj(x.s[0], x.s[1], x.s[2]);
            V ox = x;
            x = (V){.s = {y3, ox.s[0], ox.s[1], ox.s[2]}};
            y = (V){.s = {x3, y.s[0], y.s[1], y.s[2]}};
        }
        r = op == 4 ? x : y;
    } else if (op == 6) {
        u32 t0[4] = {n.s[1], n.s[2], n.s[3], m.s[0]};
        for (u32 e = 0; e < 4; e++) {
            u32 t = e < 2 ? m.s[e + 2] : r.s[e - 2];
            r.s[e] = d.s[e] + t0[e] + (_rotr(t, 17) ^ _rotr(t, 19) ^ t >> 10);
        }
    } else {
        return false;
    }
    *rd = r;
    return true;
}

static bool sha512(Cpu *c, u32 i)
{
    V n = c->v[i >> 5 & 31], m = c->v[i >> 16 & 31], a = c->v[i >> 10 & 31], *rd = &c->v[i & 31], d = *rd, r;
#define R64 _rotr64
    if ((i & 0xFFE08000) == 0xCE000000) r = (V){.d = {n.d[0] ^ m.d[0] ^ a.d[0], n.d[1] ^ m.d[1] ^ a.d[1]}};
    else if ((i & 0xFFE08000) == 0xCE200000) r = (V){.d = {n.d[0] ^ (m.d[0] & ~a.d[0]), n.d[1] ^ (m.d[1] & ~a.d[1])}};
    else if ((i & 0xFFE0FC00) == 0xCE608C00) r = (V){.d = {n.d[0] ^ R64(m.d[0], 63), n.d[1] ^ R64(m.d[1], 63)}};
    else if ((i & 0xFFE00000) == 0xCE800000) r = (V){.d = {R64(n.d[0] ^ m.d[0], i >> 10 & 63), R64(n.d[1] ^ m.d[1], i >> 10 & 63)}};
    else if ((i & 0xFFE0FC00) == 0xCE608000) {
        u64 s1 = R64(m.d[1], 14) ^ R64(m.d[1], 18) ^ R64(m.d[1], 41);
        r.d[1] = ((m.d[1] & n.d[0]) ^ (~m.d[1] & n.d[1])) + s1 + d.d[1];
        u64 t = r.d[1] + m.d[0], s2 = R64(t, 14) ^ R64(t, 18) ^ R64(t, 41);
        r.d[0] = ((t & m.d[1]) ^ (~t & n.d[0])) + s2 + d.d[0];
    } else if ((i & 0xFFE0FC00) == 0xCE608400) {
        u64 x = n.d[0], s1 = R64(m.d[0], 28) ^ R64(m.d[0], 34) ^ R64(m.d[0], 39);
        r.d[1] = ((m.d[1] & x) ^ (m.d[1] & m.d[0]) ^ (x & m.d[0])) + s1 + d.d[1];
        u64 s2 = R64(r.d[1], 28) ^ R64(r.d[1], 34) ^ R64(r.d[1], 39);
        r.d[0] = ((r.d[1] & m.d[0]) ^ (r.d[1] & m.d[1]) ^ (m.d[1] & m.d[0])) + s2 + d.d[0];
    } else if ((i & 0xFFE0FC00) == 0xCE608800) {
        r.d[0] = d.d[0] + m.d[0] + (R64(n.d[0], 19) ^ R64(n.d[0], 61) ^ n.d[0] >> 6);
        r.d[1] = d.d[1] + m.d[1] + (R64(n.d[1], 19) ^ R64(n.d[1], 61) ^ n.d[1] >> 6);
    } else if ((i & 0xFFFFFC00) == 0xCEC08000) {
        r.d[0] = d.d[0] + (R64(d.d[1], 1) ^ R64(d.d[1], 8) ^ d.d[1] >> 7);
        r.d[1] = d.d[1] + (R64(n.d[0], 1) ^ R64(n.d[0], 8) ^ n.d[0] >> 7);
    } else {
        return false;
    }
#undef R64
    *rd = r;
    return true;
}

static bool scalar_pair(Cpu *c, u32 i)
{
    u32 u = i >> 29 & 1, sz = i >> 22 & 3, op = i >> 12 & 31;
    V n = c->v[i >> 5 & 31], r = {};
    if (op == 27 && !u) {
        r.d[0] = n.d[0] + n.d[1];
    } else {
        u32 fs = u ? 2 + (sz & 1) : 1, f = op == 12 ? (sz >> 1 ? F_MINNM : F_MAXNM) : op == 13 ? F_ADD : op == 15 ? (sz >> 1 ? F_MIN : F_MAX) : 99;
        if (f == 99) return false;
        put(&r, fs, 0, fop(f, get(&n, fs, 0), get(&n, fs, 1), fs));
    }
    c->v[i & 31] = r;
    return true;
}

static bool fp_scalar(Cpu *c, u32 i)
{
    static const u8 sizes[4] = {2, 3, 0, 1};
    u32 ty = i >> 22 & 3, fs = sizes[ty], rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    bool sf = i >> 31;
    u32 bits = sf ? 64 : 32;
    if (i >> 24 & 1) {
        if (!fs) return false;
        u64 a = get(&c->v[i >> 10 & 31], fs, 0), n = get(&c->v[rn], fs, 0), m = get(&c->v[rm], fs, 0), sb = sign_bit(fs);
        bool o1 = i >> 21 & 1, o0 = i >> 15 & 1;
        V r = {};
        put(&r, fs, 0, fma_(o1 ? a ^ sb : a, o0 ^ o1 ? n ^ sb : n, m, fs));
        c->v[rd] = r;
        return true;
    }
    if (!(i >> 21 & 1)) {
        if (!fs) return false;
        u32 op = i >> 16 & 7, frac = 64 - (i >> 10 & 63);
        if ((i >> 19 & 3) == 3) {
            set_zr(c, rd, to_int(f64(get(&c->v[rn], fs, 0), fs), R_Z, op & 1, bits, frac));
        } else {
            V r = {};
            put(&r, fs, 0, from_int(zr(c, rn), op & 1, bits, frac, fs));
            c->v[rd] = r;
        }
        return true;
    }
    V r = {};
    if ((i >> 10 & 63) == 0) {
        u32 op = i >> 16 & 7, rmode = i >> 19 & 3;
        if (op >= 6) {
            if (rmode == 3) {
                u64 a = c->v[rn].d[0];
                double v = f64(a, 3);
                u64 x = 0;
                if (!isnan(v) && !isinf(v)) {
                    double t = trunc(v), w = fmod(t, 4294967296.0);
                    x = (u32)(i64)w;
                    c->nzcv = t == (double)(i32)x && !(v == 0 && signbit(v)) && t == v ? FZ : 0;
                } else {
                    c->nzcv = 0;
                }
                set_zr(c, rd, (u32)x);
                return true;
            }
            if (ty == 2) {
                if (op == 6) set_zr(c, rd, c->v[rn].d[1]);
                else c->v[rd].d[1] = zr(c, rn);
                return true;
            }
            if (!fs) return false;
            if (op == 6) {
                set_zr(c, rd, get(&c->v[rn], fs, 0));
            } else {
                put(&r, fs, 0, zr(c, rn));
                c->v[rd] = r;
            }
            return true;
        }
        if (!fs) return false;
        if (op == 2 || op == 3) {
            put(&r, fs, 0, from_int(zr(c, rn), op & 1, bits, 0, fs));
            c->v[rd] = r;
            return true;
        }
        set_zr(c, rd, to_int(f64(get(&c->v[rn], fs, 0), fs), op >= 4 ? R_A : rmode, op & 1, bits, 0));
        return true;
    }
    if (!fs) return false;
    u64 n = get(&c->v[rn], fs, 0), m = get(&c->v[rm], fs, 0);
    u32 lo = i >> 10 & 3;
    if (lo == 1 || lo == 3) {
        bool hold = cond_holds(c->nzcv, i >> 12 & 15);
        if (lo == 3) {
            put(&r, fs, 0, hold ? n : m);
            c->v[rd] = r;
        } else if (hold) {
            fcmp_flags(c, n, m, fs);
        } else {
            c->nzcv = i & 15;
        }
        return true;
    }
    if (lo == 2) {
        static const u8 map[] = {F_MUL, F_DIV, F_ADD, F_SUB, F_MAX, F_MIN, F_MAXNM, F_MINNM, F_MUL};
        u32 op = i >> 12 & 15;
        if (op > 8) return false;
        u64 x = fop(map[op], n, m, fs);
        put(&r, fs, 0, op == 8 ? x ^ sign_bit(fs) : x);
        c->v[rd] = r;
        return true;
    }
    if ((i >> 10 & 7) == 4) {
        put(&r, fs, 0, fp_imm(i >> 13 & 255, fs));
        c->v[rd] = r;
        return true;
    }
    if ((i >> 10 & 15) == 8) {
        fcmp_flags(c, n, i >> 3 & 1 ? 0 : m, fs);
        return true;
    }
    if ((i >> 10 & 31) != 16) return false;
    u32 op = i >> 15 & 63, to = fs;
    u64 x;
    switch (op) {
    case 0: x = n; break;
    case 1: x = n & ~sign_bit(fs); break;
    case 2: x = n ^ sign_bit(fs); break;
    case 3: x = fsqrt_(n, fs); break;
    case 4: case 5: case 7: to = op == 4 ? 2 : op == 5 ? 3 : 1; x = fconv(n, fs, to); break;
    case 8: x = frint(n, R_N, fs); break;
    case 9: x = frint(n, R_P, fs); break;
    case 10: x = frint(n, R_M, fs); break;
    case 11: x = frint(n, R_Z, fs); break;
    case 12: x = frint(n, R_A, fs); break;
    case 14: case 15: x = frint(n, c->fpcr >> 22 & 3, fs); break;
    case 16: case 17: case 18: case 19: {
        double v = is_nan(n, fs) ? 0 : round_mode(f64(n, fs), op & 1 ? c->fpcr >> 22 & 3 : R_Z), lim = op < 18 ? 2147483648.0 : 9223372036854775808.0;
        x = is_nan(n, fs) || v >= lim || v < -lim ? fbits(-lim, fs) : fbits(copysign(v, f64(n, fs)), fs);
        break;
    }
    default: return false;
    }
    put(&r, to, 0, x);
    c->v[rd] = r;
    return true;
}

bool simd_step(Cpu *c, u32 i)
{
    if ((i & 0x7E000000) == 0x1E000000) return fp_scalar(c, i);
    if ((i & 0xFF3E0C00) == 0x4E280800) return aes(c, i);
    if ((i & 0xFF3E0C00) == 0x5E280800 || (i & 0xFFE08C00) == 0x5E000000) return sha(c, i);
    if (i >> 24 == 0xCE) return sha512(c, i);
    bool scalar = i >> 28 & 1;
    if (scalar ? !(i >> 30 & 1) : i >> 31) return false;
    if ((i & 0x0F000000) == 0x0F000000) {
        if (i >> 10 & 1 && !(i >> 23 & 1)) return !(i >> 19 & 15) ? !scalar && mod_imm(c, i) : shift_imm(c, i, scalar);
        return !(i >> 10 & 1) && by_element(c, i, scalar);
    }
    if (i >> 21 & 1) {
        if (i >> 10 & 1) return three_same(c, i, scalar);
        if (!(i >> 11 & 1)) return three_diff(c, i, scalar);
        switch (i >> 17 & 15) {
        case 0: return two_misc(c, i, scalar);
        case 8: return scalar ? scalar_pair(c, i) : across(c, i);
        case 12: return fp_misc(c, i, scalar, 1);
        }
        return false;
    }
    if (i >> 15 & 1 && i >> 10 & 1) return three_extra(c, i, scalar);
    if ((i & 0x00E08400) == 0x00000400) {
        if (!scalar) return copy(c, i);
        u32 imm5 = i >> 16 & 31;
        if (!(imm5 & 15) || i >> 11 & 15) return false;
        u32 sz = _tzcnt_u32(imm5);
        V r = {};
        put(&r, sz, 0, get(&c->v[i >> 5 & 31], sz, imm5 >> (sz + 1)));
        c->v[i & 31] = r;
        return true;
    }
    if ((i & 0x0060C400) == 0x00400400) return three_same_fp16(c, i, scalar);
    if (scalar) return false;
    if (!(i >> 15 & 1) && !(i >> 10 & 1)) {
        if (i >> 29 & 1) {
            u32 q = i >> 30 & 1, at = i >> 11 & 15;
            V t[2], r = {};
            if (!q && at > 7) return false;
            t[0] = c->v[i >> 5 & 31];
            t[1] = c->v[i >> 16 & 31];
            if (!q) t[0].d[1] = t[1].d[0];
            memcpy(&r, (u8 *)t + at, q ? 16 : 8);
            c->v[i & 31] = r;
            return true;
        }
        if (i >> 11 & 1) return permute(c, i);
        return !(i >> 22 & 3) && table_lookup(c, i);
    }
    return false;
}
