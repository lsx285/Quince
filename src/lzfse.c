#include "base.h"

typedef struct {
    i8 k;
    u8 symbol;
    i16 delta;
} Lit;

typedef struct {
    u8 total, value;
    i16 delta;
    i32 base;
} Val;

typedef struct {
    u64 acc;
    i32 n;
    const u8 *p;
} In;

static inline u64 mask(u64 v, u32 n) { return _bzhi_u64(v, n); }

static inline void in_init(In *s, i32 bits, const u8 *end)
{
    if (bits) *s = (In){rd64(end - 8), bits + 64, end - 8};
    else *s = (In){rd64(end - 8) >> 8, 56, end - 7};
}

static inline void in_flush(In *s)
{
    u32 n = (63 - s->n) & ~7;
    s->p -= n / 8;
    s->acc = (n ? s->acc << n : s->acc) | mask(rd64(s->p), n);
    s->n += n;
}

static inline u64 in_pull(In *s, u32 n)
{
    s->n -= n;
    u64 v = s->acc >> s->n;
    s->acc = mask(s->acc, s->n);
    return v;
}

static bool lit_table(Lit *t, u32 states, const u16 *freq, u32 n)
{
    u32 sum = 0, lz = _lzcnt_u32(states);
    for (u32 i = 0; i < n; i++) {
        i32 f = freq[i];
        if (!f) continue;
        if ((sum += f) > states) return false;
        i32 k = _lzcnt_u32(f) - lz, j0 = ((2 * states) >> k) - f;
        for (i32 j = 0; j < f; j++)
            *t++ = j < j0 ? (Lit){(i8)k, (u8)i, (i16)(((f + j) << k) - states)} : (Lit){(i8)(k - 1), (u8)i, (i16)((j - j0) << (k - 1))};
    }
    return sum == states;
}

static bool val_table(Val *t, u32 states, const u16 *freq, u32 n, const u8 *extra)
{
    u32 sum = 0, lz = _lzcnt_u32(states);
    i32 base = 0;
    for (u32 i = 0; i < n; base += 1 << extra[i++]) {
        i32 f = freq[i];
        if (!f) continue;
        if ((sum += f) > states) return false;
        i32 k = _lzcnt_u32(f) - lz, j0 = ((2 * states) >> k) - f;
        for (i32 j = 0; j < f; j++) {
            i32 b = j < j0 ? k : k - 1, d = j < j0 ? ((f + j) << k) - (i32)states : (j - j0) << (k - 1);
            *t++ = (Val){(u8)(b + extra[i]), extra[i], (i16)d, base};
        }
    }
    return !sum || sum == states;
}

static inline i32 val_get(In *in, u16 *state, const Val *t)
{
    Val e = t[*state];
    u32 v = (u32)in_pull(in, e.total);
    *state = (u16)(e.delta + (v >> e.value));
    return e.base + (i32)mask(v, e.value);
}

typedef struct {
    u32 raw, literals, matches, lit_bytes, lmd_bytes, header;
    i32 lit_bits, lmd_bits;
    u16 lit_state[4], l, m, d;
    u16 freq[360];
} Block;

static bool read_v2(const u8 *s, const u8 *end, Block *b)
{
    static const u8 nbits[16] = {2,3,2,5,2,3,2,8,2,3,2,5,2,3,2,14};
    static const u8 value[32] = {0,2,1,4,0,3,1,0,0,2,1,5,0,3,1,0,0,2,1,6,0,3,1,0,0,2,1,7,0,3,1,0};
    if (end - s < 32) return false;
    u64 a = rd64(s + 8), c = rd64(s + 16), e = rd64(s + 24);
    *b = (Block){rd32(s + 4), a & 0xFFFFF, a >> 40 & 0xFFFFF, a >> 20 & 0xFFFFF, c >> 40 & 0xFFFFF, (u32)e,
                 (i32)(a >> 60 & 7) - 7, (i32)(c >> 60 & 7) - 7,
                 {c & 1023, c >> 10 & 1023, c >> 20 & 1023, c >> 30 & 1023}, e >> 32 & 1023, e >> 42 & 1023, e >> 52 & 1023};
    if (b->header < 32 || b->header > (u64)(end - s)) return false;
    if (b->header == 32) return true;
    const u8 *p = s + 32, *q = s + b->header;
    u32 acc = 0, n = 0;
    for (u32 i = 0; i < 360; i++) {
        while (p < q && n + 8 <= 32) {
            acc |= (u32)*p++ << n;
            n += 8;
        }
        u32 k = nbits[acc & 15];
        if (k > n) return false;
        b->freq[i] = (u16)(k == 8 ? 8 + (acc >> 4 & 15) : k == 14 ? 24 + (acc >> 4 & 1023) : value[acc & 31]);
        acc >>= k;
        n -= k;
    }
    return true;
}

static bool read_v1(const u8 *s, const u8 *end, Block *b)
{
    if (end - s < 772) return false;
    *b = (Block){rd32(s + 4), rd32(s + 12), rd32(s + 16), rd32(s + 20), rd32(s + 24), 772, (i32)rd32(s + 28), (i32)rd32(s + 40)};
    memcpy(b->lit_state, s + 32, 8);
    memcpy(&b->l, s + 44, 6);
    memcpy(b->freq, s + 50, 720);
    return true;
}

static size_t block_decode(const Block *b, const u8 *p, const u8 *start, const u8 *end, u8 *dst, size_t o, size_t cap)
{
    static const u8 lx[20] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,5,8};
    static const u8 mx[20] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,5,8,11};
    static const u8 dx[64] = {0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,6,6,6,6,7,7,7,7,
                              8,8,8,8,9,9,9,9,10,10,10,10,11,11,11,11,12,12,12,12,13,13,13,13,14,14,14,14,15,15,15,15};
    Lit lt[1024] = {};
    Val l[64] = {}, m[64] = {}, d[256] = {};
    u8 lits[40000 + 64];
    u16 st[4] = {b->lit_state[0], b->lit_state[1], b->lit_state[2], b->lit_state[3]}, ls = b->l, ms = b->m, ds = b->d;
    if (b->literals > 40000 || (u64)b->lit_bytes + b->lmd_bytes > (u64)(end - p) || o + b->raw > cap || (ls | ms) > 63 || ds > 255) return 0;
    if (!val_table(l, 64, b->freq, 20, lx) || !val_table(m, 64, b->freq + 20, 20, mx) || !val_table(d, 256, b->freq + 40, 64, dx)) return 0;
    if (b->literals && !lit_table(lt, 1024, b->freq + 104, 256)) return 0;
    In in;
    p += b->lit_bytes;
    in_init(&in, b->lit_bits, p);
    for (u32 i = 0; i < b->literals; i += 4) {
        if (in.p < start) return 0;
        in_flush(&in);
        for (u32 j = 0; j < 4; j++) {
            Lit e = lt[st[j] & 1023];
            st[j] = (u16)(e.delta + in_pull(&in, e.k));
            lits[i + j] = e.symbol;
        }
    }
    p += b->lmd_bytes;
    in_init(&in, b->lmd_bits, p);
    const u8 *lit = lits, *lend = lits + b->literals;
    size_t lim = o + b->raw, dist = 0;
    for (u32 i = 0; i < b->matches; i++) {
        if (in.p < start) return 0;
        in_flush(&in);
        u32 ll = val_get(&in, &ls, l), ml = val_get(&in, &ms, m), nd = val_get(&in, &ds, d);
        if (nd) dist = nd;
        if (ll > (size_t)(lend - lit) || o + ll + ml > lim || (ml && (!dist || dist > o + ll))) return 0;
        memcpy(dst + o, lit, ll);
        lit += ll;
        o += ll;
        if (dist >= ml) memcpy(dst + o, dst + o - dist, ml);
        else for (u32 k = 0; k < ml; k++) dst[o + k] = dst[o + k - dist];
        o += ml;
    }
    size_t rest = lend - lit;
    if (o + rest < lim) return 0;
    memcpy(dst + o, lit, lim - o);
    return lim;
}

size_t lzvn_decode(const u8 *s, size_t n, u8 *dst, size_t cap)
{
    const u8 *end = s + n;
    size_t o = 0, dist = 0;
    while (s < end) {
        u32 op = *s, l = 0, m = 0;
        if (op == 6) return o;
        if (op == 0x0E || op == 0x16) {
            s++;
            continue;
        }
        if (op >= 0xF0) {
            m = op & 15;
            s++;
            if (!m) m = *s++ + 16;
        } else if (op >= 0xE0) {
            l = op & 15;
            s++;
            if (!l) l = *s++ + 16;
        } else if ((op & 0xF0) == 0x70 || (op & 0xF0) == 0xD0) {
            return 0;
        } else if ((op & 0xE0) == 0xA0) {
            u32 v = rd16(s + 1);
            l = op >> 3 & 3;
            m = ((op & 7) << 2 | (v & 3)) + 3;
            dist = v >> 2;
            s += 3;
        } else {
            l = op >> 6;
            m = (op >> 3 & 7) + 3;
            if ((op & 7) == 7) {
                dist = rd16(s + 1);
                s += 3;
            } else if ((op & 7) == 6) {
                if (!l) return 0;
                s++;
            } else {
                dist = (op & 7) << 8 | s[1];
                s += 2;
            }
        }
        if (s + l > end) return 0;
        size_t c = min((size_t)l, cap - o);
        memcpy(dst + o, s, c);
        s += l;
        o += c;
        if (o == cap) return o;
        if (m) {
            if (!dist || dist > o) return 0;
            m = (u32)min((size_t)m, cap - o);
            for (u32 i = 0; i < m; i++) dst[o + i] = dst[o + i - dist];
            o += m;
        }
    }
    return o;
}

size_t lzfse_decode(const u8 *src, size_t n, u8 *dst, size_t cap)
{
    const u8 *s = src, *end = src + n;
    size_t o = 0;
    while (end - s >= 4) {
        u32 magic = rd32(s);
        if (magic == '$xvb') return o;
        if (end - s < 12) return 0;
        u32 raw = rd32(s + 4);
        if (o + raw > cap) return 0;
        if (magic == '-xvb') {
            if (raw + 8ull > (u64)(end - s)) return 0;
            memcpy(dst + o, s + 8, raw);
            o += raw;
            s += 8 + raw;
        } else if (magic == 'nxvb') {
            u32 size = rd32(s + 8);
            if (size + 12ull > (u64)(end - s) || lzvn_decode(s + 12, size, dst + o, raw) != raw) return 0;
            o += raw;
            s += 12 + size;
        } else if (magic == '2xvb' || magic == '1xvb') {
            Block b;
            if (!(magic == '2xvb' ? read_v2(s, end, &b) : read_v1(s, end, &b))) return 0;
            size_t r = block_decode(&b, s + b.header, src, end, dst, o, cap);
            if (r != o + raw) return 0;
            o = r;
            s += b.header + b.lit_bytes + b.lmd_bytes;
        } else {
            return 0;
        }
    }
    return 0;
}

static inline u32 rd24(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16; }

size_t lzbitmap_decode(const u8 *src, size_t n, u8 *dst, size_t cap)
{
    const u8 *s = src + 4, *end = src + n;
    size_t o = 0;
    if (n < 10 || memcmp(src, "ZBM\x09", 4)) return 0;
    while (end - s >= 6) {
        u32 len = rd24(s), raw = rd24(s + 3);
        if (len < 6 || len > (size_t)(end - s) || raw > cap - o) return 0;
        if (!raw) return o;
        if (len == raw + 6) {
            memcpy(dst + o, s + 6, raw);
            o += raw;
            s += len;
            continue;
        }
        const u8 *lim = s + len, *data = s + 15;
        if (len < 32 || rd24(s + 6) >= len || rd24(s + 9) >= len || rd24(s + 12) >= len) return 0;
        const u8 *dist = s + rd24(s + 6), *maps = s + rd24(s + 9), *ops = s + rd24(s + 12);
        u16 table[16];
        for (u32 i = 0; i < 12; i++) table[i + 3] = rd16(lim - 17 + i * 10 / 8) >> i * 10 % 8 & 1023;
        u32 nib = 0, period = 8;
        size_t stop = o + raw;
#define NIBBLE(at) (ops[(at) >> 1] >> (((at) & 1) * 4) & 15)
        while (o < stop) {
            if (ops + (nib >> 1) >= lim) return 0;
            u32 op = NIBBLE(nib), rep = 1;
            nib++;
            if (op == 15) return 0;
            if (stop - o > 8 && ops + (nib >> 1) < lim && NIBBLE(nib) == 15) {
                u32 v;
                rep = 4;
                nib++;
                do {
                    if (ops + (nib >> 1) >= lim) return 0;
                    v = NIBBLE(nib);
                    nib++;
                    rep += v;
                } while (v == 15);
            }
            for (; rep && o < stop; rep--) {
                u32 e = op;
                if (op > 2) {
                    e = table[op];
                } else {
                    if (maps >= lim) return 0;
                    e = *maps++ | op << 8;
                }
                u32 pn = e >> 8, map = e & 255, cnt = (u32)min(stop - o, 8ull);
                if (pn) {
                    if (pn > 2 || dist + pn > lim) return 0;
                    period = pn == 2 ? rd16(dist) : *dist;
                    dist += pn;
                }
                if (!period || (map != 255 && period > o + 7) || data + _mm_popcnt_u32(map) > end) return 0;
                if (cnt == 8 && period >= 8 && period <= o && end - data >= 8) {
                    u64 pick = _pdep_u64(map, 0x0101010101010101) * 255;
                    u64 v = _pdep_u64(rd64(data), pick) | (rd64(dst + o - period) & ~pick);
                    memcpy(dst + o, &v, 8);
                    data += _mm_popcnt_u32(map);
                } else {
                    for (u32 i = 0; i < cnt; i++) {
                        if (map >> i & 1) dst[o + i] = *data++;
                        else if (period > o + i) return 0;
                        else dst[o + i] = dst[o + i - period];
                    }
                }
                o += cnt;
            }
        }
        s = lim;
    }
    return 0;
}
