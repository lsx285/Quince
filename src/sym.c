#include "kern.h"

#define SIMULATOR_CACHE 0x1C0000000ull

typedef struct {
    u64 best, notes;
    char *name;
} Hit;

static void scan(const u8 *list, u32 n, const char *strings, u64 slide, u64 at, Hit *hit)
{
    for (u32 i = 0; i < n; i++) {
        const u8 *e = list + i * 16;
        u64 v = rd64(e + 8) + slide;
        if (e[4] & 0xE0 || (e[4] & 0xE) != 0xE || v > at || v < hit->best) continue;
        hit->best = v;
        hit->name = (char *)strings + rd32(e);
    }
}

static bool in_image(u64 base, u64 at, Hit *hit)
{
    const u8 *h = (const u8 *)base, *c = h + 32, *symtab = nullptr;
    if (rd32(h) != 0xFEEDFACF) return false;
    u64 text = 0, size = 0, link = 0, link_off = 0, notes = 0;
    for (u32 i = 0; i < rd32(h + 16); i++, c += rd32(c + 4)) {
        if (rd32(c) == 2) symtab = c;
        if (rd32(c) != 0x19) continue;
        if (!memcmp(c + 8, "__TEXT", 7)) text = rd64(c + 24), size = rd64(c + 32);
        if (!memcmp(c + 8, "__LINKEDIT", 11)) link = rd64(c + 24), link_off = rd64(c + 40);
        for (const u8 *s = c + 72, *end = s + rd32(c + 64) * 80; s < end; s += 80)
            if (!memcmp(s, "__crash_info", 13)) notes = rd64(s + 32);
    }
    if (at - base >= size) return false;
    hit->best = base;
    hit->name = "image";
    if (notes) hit->notes = notes + base - text;
    if (!symtab) return true;
    u64 slide = base - text, edit = link + slide - link_off;
    scan((const u8 *)edit + rd32(symtab + 8), rd32(symtab + 12), (const char *)edit + rd32(symtab + 16), slide, at, hit);
    return true;
}

u64 symbol(u64 at, char *out, size_t cap)
{
    Hit hit = {};
    const char *image = exec_path;
    *out = 0;
    Region r;
    if (!vm_query(at, &r) || r.start > at) return 0;
    u64 cache = at >= SIMULATOR_CACHE && !memcmp((void *)SIMULATOR_CACHE, "dyld_v1", 7) ? SIMULATOR_CACHE : cache_base;
    if (at >= cache && at < cache + 0x180000000) {
        const u8 *h = (const u8 *)cache;
        for (u32 i = 0; i < rd32(h + 0x1C4); i++) {
            const u8 *e = h + rd32(h + 0x1C0) + i * 32;
            if (!in_image(rd64(e), at, &hit)) continue;
            image = (const char *)h + rd32(e + 24);
            break;
        }
    } else {
        for (u64 p = page_down(at); p >= ARENA_LO && at - p < 1ull << 30; p -= PAGE) {
            if (!vm_query(p, &r) || r.start > p || !r.prot) return 0;
            if (rd32((void *)p) != 0xFEEDFACF) continue;
            if (!in_image(p, at, &hit)) return 0;
            break;
        }
    }
    const char *leaf = strrchr(image, '/');
    if (hit.name) snprintf(out, cap, "%s`%s + %llu", leaf ? leaf + 1 : image, hit.name, at - hit.best);
    return hit.notes;
}

const char *crash_note(u64 notes, u32 which)
{
    u64 at = rd64((const void *)(notes + (which ? 32 : 8))) & (1ull << 47) - 1;
    Region r;
    return at && vm_query(at, &r) && r.start <= at && r.prot ? (const char *)at : nullptr;
}
