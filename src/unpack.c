#include "base.h"

typedef struct {
    u16 count[16], sym[288];
} Huff;

typedef struct {
    const u8 *p, *end;
    u64 bits;
    u32 n;
} Bits;

static void huff_build(Huff *h, const u8 *len, u32 n)
{
    u16 off[16] = {};
    memset(h->count, 0, sizeof h->count);
    for (u32 i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    for (u32 i = 1; i < 16; i++) off[i] = off[i - 1] + h->count[i - 1];
    for (u32 i = 0; i < n; i++) if (len[i]) h->sym[off[len[i]]++] = (u16)i;
}

static inline void bits_fill(Bits *b)
{
    while (b->n <= 56) {
        b->bits |= (u64)(b->p < b->end ? *b->p : 0) << b->n;
        b->p++;
        b->n += 8;
    }
}

static inline u32 bits_get(Bits *b, u32 n)
{
    bits_fill(b);
    u32 v = (u32)(b->bits & ((1ull << n) - 1));
    b->bits >>= n;
    b->n -= n;
    return v;
}

static inline i32 huff_get(Bits *b, const Huff *h)
{
    bits_fill(b);
    i32 code = 0, first = 0, index = 0;
    for (u32 i = 1; i < 16; i++) {
        code |= (i32)(b->bits & 1);
        b->bits >>= 1;
        b->n--;
        i32 c = h->count[i];
        if (code - c < first) return h->sym[index + code - first];
        index += c;
        first = (first + c) << 1;
        code <<= 1;
    }
    return -1;
}

size_t inflate_zlib(const u8 *src, size_t n, u8 *dst, size_t cap)
{
    static const u16 lbase[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const u8 lext[] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const u16 dbase[] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const u8 dext[] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const u8 order[] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    if (n < 2) return 0;
    Bits b = {src + 2, src + n};
    size_t o = 0;
    u32 last;
    do {
        last = bits_get(&b, 1);
        u32 type = bits_get(&b, 2);
        if (type == 0) {
            bits_get(&b, b.n & 7);
            u32 len = bits_get(&b, 16);
            bits_get(&b, 16);
            b.p -= b.n / 8;
            b.n = 0;
            b.bits = 0;
            if (b.p + len > b.end || o + len > cap) return 0;
            memcpy(dst + o, b.p, len);
            b.p += len;
            o += len;
            continue;
        }
        if (type == 3) return 0;
        Huff hl, hd;
        u8 len[320];
        if (type == 1) {
            memset(len, 8, 144);
            memset(len + 144, 9, 112);
            memset(len + 256, 7, 24);
            memset(len + 280, 8, 8);
            huff_build(&hl, len, 288);
            memset(len, 5, 30);
            huff_build(&hd, len, 30);
        } else {
            u32 nl = bits_get(&b, 5) + 257, nd = bits_get(&b, 5) + 1, nc = bits_get(&b, 4) + 4;
            memset(len, 0, 19);
            for (u32 i = 0; i < nc; i++) len[order[i]] = (u8)bits_get(&b, 3);
            huff_build(&hl, len, 19);
            for (u32 i = 0; i < nl + nd;) {
                i32 s = huff_get(&b, &hl);
                if (s < 0) return 0;
                if (s < 16) {
                    len[i++] = (u8)s;
                    continue;
                }
                if (s == 16 && !i) return 0;
                u8 v = s == 16 ? len[i - 1] : 0;
                u32 rep = s == 16 ? 3 + bits_get(&b, 2) : s == 17 ? 3 + bits_get(&b, 3) : 11 + bits_get(&b, 7);
                if (i + rep > nl + nd) return 0;
                memset(len + i, v, rep);
                i += rep;
            }
            huff_build(&hl, len, nl);
            huff_build(&hd, len + nl, nd);
        }
        for (;;) {
            i32 s = huff_get(&b, &hl);
            if (s < 0 || b.p > b.end + 8) return 0;
            if (s < 256) {
                if (o == cap) return 0;
                dst[o++] = (u8)s;
                continue;
            }
            if (s == 256) break;
            s -= 257;
            if (s >= 29) return 0;
            u32 l = lbase[s] + bits_get(&b, lext[s]);
            i32 d = huff_get(&b, &hd);
            if (d < 0 || d >= 30) return 0;
            u32 dist = dbase[d] + bits_get(&b, dext[d]);
            if (dist > o || o + l > cap) return 0;
            for (u32 i = 0; i < l; i++, o++) dst[o] = dst[o - dist];
        }
    } while (!last);
    return o;
}

typedef struct {
    u16 is_match[12][16], is_rep[12], is_rep0[12], is_rep1[12], is_rep2[12], is_rep0_long[12][16];
    u16 slot[4][64], spec[115], align[16];
    u16 len_choice[2][2], len_low[2][16][8], len_mid[2][16][8], len_high[2][256];
    u16 lit[16][0x300];
} Probs;

typedef struct {
    const u8 *p, *end;
    u32 range, code;
} Rc;

static inline u32 rc_bit(Rc *rc, u16 *prob)
{
    if (rc->range < 1u << 24) {
        rc->range <<= 8;
        rc->code = rc->code << 8 | (rc->p < rc->end ? *rc->p : 0);
        rc->p++;
    }
    u32 bound = (rc->range >> 11) * *prob;
    if (rc->code < bound) {
        rc->range = bound;
        *prob += (2048 - *prob) >> 5;
        return 0;
    }
    rc->range -= bound;
    rc->code -= bound;
    *prob -= *prob >> 5;
    return 1;
}

static inline u32 rc_tree(Rc *rc, u16 *p, u32 bits)
{
    u32 m = 1;
    for (u32 i = 0; i < bits; i++) m = m << 1 | rc_bit(rc, p + m);
    return m - (1u << bits);
}

static inline u32 rc_rtree(Rc *rc, u16 *p, u32 bits)
{
    u32 m = 1, v = 0;
    for (u32 i = 0; i < bits; i++) {
        u32 b = rc_bit(rc, p + m);
        m = m << 1 | b;
        v |= b << i;
    }
    return v;
}

static u32 rc_len(Rc *rc, Probs *p, u32 k, u32 ps)
{
    if (!rc_bit(rc, &p->len_choice[k][0])) return 2 + rc_tree(rc, p->len_low[k][ps], 3);
    if (!rc_bit(rc, &p->len_choice[k][1])) return 10 + rc_tree(rc, p->len_mid[k][ps], 3);
    return 18 + rc_tree(rc, p->len_high[k], 8);
}

static size_t lzma2_decode(const u8 **src, const u8 *end, u8 *dst, size_t cap)
{
    thread_local static Probs pr;
    const u8 *s = *src;
    size_t o = 0;
    u32 rep[4] = {}, state = 0, lc = 0, lp = 0, pb = 0;
    while (s < end && *s) {
        u32 c = *s++;
        if (c < 0x80) {
            if (c > 2 || s + 2 > end) return 0;
            u32 n = be16(s) + 1;
            s += 2;
            if (s + n > end || o + n > cap) return 0;
            memcpy(dst + o, s, n);
            s += n;
            o += n;
            continue;
        }
        if (s + 5 > end) return 0;
        size_t lim = o + ((c & 31) << 16 | be16(s)) + 1;
        u32 packed = be16(s + 2) + 1, mode = c >> 5 & 3;
        s += 4;
        if (mode >= 2) {
            u32 d = *s++;
            lc = d % 9;
            d /= 9;
            lp = d % 5;
            pb = d / 5;
            if (lc + lp > 4 || pb > 4) return 0;
        }
        if (mode >= 1) {
            u16 *q = (u16 *)&pr;
            for (size_t i = 0; i < sizeof pr / 2; i++) q[i] = 1024;
            memset(rep, 0, sizeof rep);
            state = 0;
        }
        if (s + packed > end || packed < 5 || lim > cap) return 0;
        Rc rc = {s + 5, s + packed, ~0u, be32(s + 1)};
        u32 pm = (1u << pb) - 1, lm = (1u << lp) - 1;
        while (o < lim) {
            u32 ps = o & pm, len;
            if (!rc_bit(&rc, &pr.is_match[state][ps])) {
                u32 prev = o ? dst[o - 1] : 0, m = 1;
                u16 *lit = pr.lit[(o & lm) << lc | prev >> (8 - lc)];
                if (state >= 7) {
                    if (rep[0] >= o) return 0;
                    u32 mb = dst[o - rep[0] - 1];
                    do {
                        u32 mbit = mb >> 7 & 1;
                        mb <<= 1;
                        u32 b = rc_bit(&rc, lit + ((1 + mbit) << 8) + m);
                        m = m << 1 | b;
                        if (mbit != b) break;
                    } while (m < 0x100);
                }
                while (m < 0x100) m = m << 1 | rc_bit(&rc, lit + m);
                dst[o++] = (u8)m;
                state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                continue;
            }
            if (!rc_bit(&rc, &pr.is_rep[state])) {
                rep[3] = rep[2];
                rep[2] = rep[1];
                rep[1] = rep[0];
                len = rc_len(&rc, &pr, 0, ps);
                u32 slot = rc_tree(&rc, pr.slot[min(len - 2, 3u)], 6);
                if (slot < 4) {
                    rep[0] = slot;
                } else {
                    u32 nb = (slot >> 1) - 1, d = (2 | (slot & 1)) << nb;
                    if (slot < 14) {
                        d += rc_rtree(&rc, pr.spec + d - slot, nb);
                    } else {
                        for (u32 i = nb - 4; i; i--) {
                            if (rc.range < 1u << 24) {
                                rc.range <<= 8;
                                rc.code = rc.code << 8 | (rc.p < rc.end ? *rc.p : 0);
                                rc.p++;
                            }
                            rc.range >>= 1;
                            u32 b = rc.code >= rc.range;
                            rc.code -= rc.range & (0 - b);
                            d += b << (i + 3);
                        }
                        d += rc_rtree(&rc, pr.align, 4);
                    }
                    rep[0] = d;
                }
                state = state < 7 ? 7 : 10;
            } else {
                if (!rc_bit(&rc, &pr.is_rep0[state])) {
                    if (!rc_bit(&rc, &pr.is_rep0_long[state][ps])) {
                        if (rep[0] >= o) return 0;
                        dst[o] = dst[o - rep[0] - 1];
                        o++;
                        state = state < 7 ? 9 : 11;
                        continue;
                    }
                } else {
                    u32 d;
                    if (!rc_bit(&rc, &pr.is_rep1[state])) {
                        d = rep[1];
                    } else {
                        if (!rc_bit(&rc, &pr.is_rep2[state])) {
                            d = rep[2];
                        } else {
                            d = rep[3];
                            rep[3] = rep[2];
                        }
                        rep[2] = rep[1];
                    }
                    rep[1] = rep[0];
                    rep[0] = d;
                }
                len = rc_len(&rc, &pr, 1, ps);
                state = state < 7 ? 8 : 11;
            }
            size_t dist = (size_t)rep[0] + 1;
            if (dist > o || o + len > lim) return 0;
            if (dist >= len) memcpy(dst + o, dst + o - dist, len);
            else for (u32 i = 0; i < len; i++) dst[o + i] = dst[o + i - dist];
            o += len;
        }
        s += packed;
    }
    *src = s + 1;
    return o;
}

size_t xz_decode(const u8 *src, size_t n, u8 *dst, size_t cap)
{
    const u8 *p = src + 12, *end = src + n;
    if (n < 24 || memcmp(src, "\xFD" "7zXZ", 6)) return 0;
    static const u8 check_size[16] = {0,4,4,4,8,8,8,16,16,16,32,32,32,64,64,64};
    u32 check = check_size[src[7] & 15];
    size_t o = 0;
    while (p < end && *p) {
        const u8 *q = p + 2;
        u32 hdr = (*p + 1) * 4, flags = p[1];
        if (flags & 3) return 0;
        for (u32 k = 0; k < (flags >> 6 & 1) + (flags >> 7); k++) while (*q++ & 0x80);
        if (q[0] != 0x21) return 0;
        p += hdr;
        const u8 *start = p;
        size_t got = lzma2_decode(&p, end, dst + o, cap - o);
        if (!got) return 0;
        o += got;
        p += -(p - start) & 3;
        p += check;
    }
    return o;
}
