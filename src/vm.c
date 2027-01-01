#include "guest.h"

#pragma comment(lib, "onecore.lib")

static Region *regions;
static u32 count, cap;
static const u64 zones[][2] = {{ARENA_LO, ARENA_HI}, {ARENA_HI, 0x5F0000000000}, {0x600000000000, GUEST_HI}};
static SRWLOCK lock = SRWLOCK_INIT;

static DWORD win_prot(u32 prot, u32 kind)
{
    if (prot & PROT_W) return kind == R_FILE ? PAGE_WRITECOPY : PAGE_READWRITE;
    return prot ? PAGE_READONLY : PAGE_NOACCESS;
}

static u32 find(u64 at)
{
    u32 lo = 0, hi = count;
    while (lo < hi) {
        u32 m = (lo + hi) / 2;
        if (regions[m].end <= at) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static void insert(u32 i, Region r)
{
    if (count == cap) regions = realloc(regions, (cap = cap ? cap * 2 : 1024) * sizeof *regions);
    memmove(regions + i + 1, regions + i, (count - i) * sizeof *regions);
    regions[i] = r;
    count++;
}

static void erase(u32 i)
{
    count--;
    memmove(regions + i, regions + i + 1, (count - i) * sizeof *regions);
}

static const u64 *zone_of(u64 at)
{
    for (u32 i = 0; i < countof(zones); i++)
        if (at >= zones[i][0] && at < zones[i][1]) return zones[i];
    return nullptr;
}

static void gap_around(u64 at, u64 *ga, u64 *ge)
{
    u32 i = find(at);
    const u64 *z = zone_of(at);
    *ga = z[0];
    *ge = z[1];
    if (i && regions[i - 1].end > *ga) *ga = regions[i - 1].end;
    if (i < count && regions[i].start < *ge) *ge = regions[i].start;
}

static void carve(u64 at, u64 size)
{
    u64 ga, ge;
    gap_around(at, &ga, &ge);
    if (ga == at && ge == at + size) return;
    if (!VirtualFree((void *)at, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) die("vm: cannot carve %llx+%llx (%lu)", at, size, GetLastError());
}

static void join(u64 at, u64 size)
{
    u64 ga, ge;
    gap_around(at, &ga, &ge);
    if (ga == at && ge == at + size) return;
    if (!VirtualFree((void *)ga, ge - ga, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) die("vm: cannot join %llx+%llx (%lu)", ga, ge - ga, GetLastError());
}

static bool back(Region *r)
{
    HANDLE me = GetCurrentProcess();
    void *at = (void *)r->start, *p;
    u64 size = r->end - r->start;
    if (r->kind == R_ANON || r->kind == R_LAZY)
        p = VirtualAlloc2(me, at, size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | (r->kind == R_ANON ? MEM_COMMIT : 0), win_prot(r->prot, r->kind), nullptr, 0);
    else
        p = MapViewOfFile3(r->section, me, at, r->off, size, MEM_REPLACE_PLACEHOLDER, r->kind == R_FILE ? PAGE_WRITECOPY : PAGE_READWRITE, nullptr, 0);
    if (p && r->kind >= R_FILE && r->prot != (PROT_R | PROT_W)) {
        DWORD old;
        VirtualProtect(at, size, win_prot(r->prot, r->kind), &old);
    }
    return p;
}

static void detach(Region *r, u64 a, u64 e)
{
    HANDLE me = GetCurrentProcess();
    if (r->kind <= R_LAZY) {
        if (!VirtualFree((void *)a, e - a, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) die("vm: cannot free %llx-%llx (%lu)", a, e, GetLastError());
        return;
    }
    if (!UnmapViewOfFile2(me, (void *)r->start, MEM_PRESERVE_PLACEHOLDER)) die("vm: cannot unmap %llx (%lu)", r->start, GetLastError());
}

static void split_view(u32 i, u64 at)
{
    Region r = regions[i];
    if (at <= r.start || at >= r.end) return;
    Region lo = r, hi = r;
    lo.end = hi.start = at;
    if (r.kind >= R_FILE) {
        u64 size = r.end - r.start;
        void *save = nullptr;
        if (r.kind == R_FILE) {
            DWORD old;
            if (!(r.prot & PROT_R)) VirtualProtect((void *)r.start, size, PAGE_READONLY, &old);
            save = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            memcpy(save, (void *)r.start, size);
        }
        hi.off += at - r.start;
        detach(&r, r.start, r.end);
        erase(i);
        carve(lo.start, lo.end - lo.start);
        insert(i, lo);
        bool ok = back(&lo);
        insert(i + 1, hi);
        ok = ok && back(&hi);
        if (!ok) die("vm: cannot split view at %llx (%lu)", at, GetLastError());
        if (save) {
            DWORD old;
            for (u64 o = 0; o < size; o += 4096) {
                void *d = (void *)(r.start + o), *s = (u8 *)save + o;
                if (!(r.prot & PROT_R)) VirtualProtect(d, 4096, PAGE_READONLY, &old);
                if (!memcmp(d, s, 4096)) continue;
                VirtualProtect(d, 4096, PAGE_WRITECOPY, &old);
                memcpy(d, s, 4096);
                VirtualProtect(d, 4096, win_prot(r.prot, r.kind), &old);
            }
            VirtualFree(save, 0, MEM_RELEASE);
        }
        return;
    }
    if (!VirtualFree((void *)at, hi.end - at, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) die("vm: split failed");
    (void)lo;
}

static void drop_section(HANDLE s)
{
    for (u32 i = 0; i < count; i++)
        if (regions[i].section == s) return;
    CloseHandle(s);
}

static void unmap_locked(u64 a, u64 e)
{
    for (;;) {
        u32 i = find(a);
        if (i == count || regions[i].start >= e) return;
        Region r = regions[i];
        u64 from = max(a, r.start), to = min(e, r.end);
        if (r.kind >= R_FILE && (from > r.start || to < r.end)) {
            split_view(i, from > r.start ? from : to);
            continue;
        }
        detach(&r, from, to);
        erase(i);
        if (to < r.end) {
            Region hi = r;
            hi.start = to;
            insert(i, hi);
        }
        if (from > r.start) {
            Region lo = r;
            lo.end = from;
            insert(i, lo);
        }
        join(from, to - from);
        if (r.kind >= R_FILE) drop_section(r.section);
    }
}

static u64 find_free(u64 lo, u64 hi, u64 size)
{
    u64 at = lo;
    for (u32 i = find(lo); i < count && regions[i].start < hi; i++) {
        if (regions[i].start > at && regions[i].start - at >= size) return at;
        at = max(at, regions[i].end);
    }
    return hi - at >= size && at < hi ? at : 0;
}

static bool range_free(u64 a, u64 e)
{
    u32 i = find(a);
    return i == count || regions[i].start >= e;
}

static bool in_arena(u64 a, u64 size)
{
    const u64 *z = zone_of(a);
    return z && size <= z[1] - a;
}

static bool add(u64 at, u64 size, u32 prot, u32 kind, HANDLE section, u64 off, u8 tag)
{
    Region r = {at, at + size, off, section, (u8)prot, PROT_R | PROT_W | PROT_X, (u8)kind, tag};
    carve(at, size);
    if (!back(&r)) {
        if (trace) tracef("  vm: %llx+%llx kind %u prot %u off %llx failed (%lu)\n", at, size, kind, prot, off, GetLastError());
        u64 ga, ge;
        gap_around(at, &ga, &ge);
        if (ga != at || ge != at + size) VirtualFree((void *)ga, ge - ga, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
        return false;
    }
    insert(find(at), r);
    return true;
}

u64 vm_map(u64 at, u64 size, u32 prot, u32 flags, HANDLE section, u64 off, u64 limit, u8 tag)
{
    size = page_up(size);
    if (!size || size > GUEST_HI) return 0;
    AcquireSRWLockExclusive(&lock);
    bool ok = in_arena(at, size) && !(at & (PAGE - 1));
    if (flags & VM_FIXED) {
        if (ok && flags & VM_OVERWRITE) unmap_locked(at, at + size);
        ok = ok && range_free(at, at + size);
        if (!ok) at = 0;
    } else if (!ok || !range_free(at, at + size)) {
        at = ok ? find_free(at, zone_of(at)[1], size) : 0;
        if (!at && size <= 4ull << 30) at = find_free(ARENA_ANY, ARENA_HI, size);
        for (u32 i = 1; !at && i < countof(zones); i++) at = find_free(zones[i][0], zones[i][1], size);
    }
    if (at && section) {
        u64 mapped = limit > off ? min(size, limit - off) : 0, whole = page_down(mapped);
        u32 kind = flags & VM_SHARED ? R_SHARED : R_FILE;
        if (whole && !add(at, whole, prot, kind, section, off, tag)) at = 0;
        if (at && whole < size) {
            if (!add(at + whole, size - whole, PROT_R | PROT_W, R_ANON, nullptr, 0, tag)) at = 0;
            else if (mapped > whole) {
                void *v = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
                if (!v) v = MapViewOfFile(section, FILE_MAP_COPY, 0, 0, 0);
                memcpy((void *)(at + whole), (u8 *)v + off + whole, mapped - whole);
                UnmapViewOfFile(v);
            }
            if (at && prot != (PROT_R | PROT_W)) {
                DWORD old;
                VirtualProtect((void *)(at + whole), size - whole, win_prot(prot, R_ANON), &old);
                regions[find(at + whole)].prot = (u8)prot;
            }
        }
    } else if (at && !add(at, size, prot, size > 1 << 20 || !prot ? R_LAZY : R_ANON, nullptr, 0, tag)) {
        at = 0;
    }
    ReleaseSRWLockExclusive(&lock);
    return at;
}

i32 vm_unmap(u64 at, u64 size)
{
    size = page_up(at + size) - page_down(at);
    at = page_down(at);
    if (!in_arena(at, size)) return 22;
    AcquireSRWLockExclusive(&lock);
    unmap_locked(at, at + size);
    ReleaseSRWLockExclusive(&lock);
    return 0;
}

static void protect_range(const Region *r, u64 a, u64 e, u32 prot)
{
    DWORD old, p = win_prot(prot, r->kind);
    if (r->kind != R_LAZY) {
        if (!VirtualProtect((void *)a, e - a, p, &old)) die("vm: cannot protect %llx-%llx as %u (%lu)", a, e, prot, GetLastError());
        return;
    }
    MEMORY_BASIC_INFORMATION m;
    for (u64 at = a; at < e; at = (u64)m.BaseAddress + m.RegionSize) {
        VirtualQuery((void *)at, &m, sizeof m);
        if (m.State == MEM_COMMIT) VirtualProtect((void *)at, min(e, (u64)m.BaseAddress + m.RegionSize) - at, p, &old);
    }
}

i32 vm_protect(u64 at, u64 size, u32 prot)
{
    u64 e = page_up(at + size);
    at = page_down(at);
    AcquireSRWLockExclusive(&lock);
    i32 err = 0;
    for (u64 a = at; a < e;) {
        u32 i = find(a);
        if (i == count || regions[i].start > a) {
            err = 12;
            break;
        }
        Region r = regions[i];
        u64 to = min(e, r.end);
        if (r.prot != prot) {
            protect_range(&r, a, to, prot);
            if (r.kind >= R_FILE) {
                if (a == r.start && to == r.end) regions[i].prot = (u8)prot;
            } else {
                erase(i);
                if (to < r.end) insert(i, (Region){to, r.end, 0, nullptr, r.prot, r.max_prot, r.kind, r.tag});
                insert(i, (Region){a, to, 0, nullptr, (u8)prot, r.max_prot, r.kind, r.tag});
                if (a > r.start) insert(i, (Region){r.start, a, 0, nullptr, r.prot, r.max_prot, r.kind, r.tag});
            }
        }
        a = to;
    }
    ReleaseSRWLockExclusive(&lock);
    return err;
}

bool vm_query(u64 at, Region *out)
{
    AcquireSRWLockShared(&lock);
    u32 i = find(at);
    bool ok = i < count;
    if (ok) *out = regions[i];
    ReleaseSRWLockShared(&lock);
    return ok;
}

bool vm_fault(u64 at, bool write)
{
    bool ok = false;
    AcquireSRWLockShared(&lock);
    u32 i = find(at);
    if (i < count && regions[i].start <= at && regions[i].kind == R_LAZY && regions[i].prot & (write ? PROT_W : PROT_R | PROT_W)) {
        MEMORY_BASIC_INFORMATION m;
        VirtualQuery((void *)at, &m, sizeof m);
        if (m.State == MEM_RESERVE) {
            u64 a = max(at & ~0xFFFFull, regions[i].start), e = min((at & ~0xFFFFull) + 0x10000, regions[i].end);
            a = max(a, (u64)m.BaseAddress);
            e = min(e, (u64)m.BaseAddress + m.RegionSize);
            ok = VirtualAlloc((void *)a, e - a, MEM_COMMIT, win_prot(regions[i].prot, R_LAZY));
        } else {
            ok = m.State == MEM_COMMIT && m.Protect & (write ? PAGE_READWRITE : PAGE_READWRITE | PAGE_READONLY);
        }
    }
    ReleaseSRWLockShared(&lock);
    return ok;
}

void vm_touch(const void *p, u64 size)
{
    u64 at = (u64)p & ~4095ull, e = (u64)p + size;
    MEMORY_BASIC_INFORMATION m;
    while (at < e && VirtualQuery((void *)at, &m, sizeof m)) {
        u64 to = (u64)m.BaseAddress + m.RegionSize;
        if (m.State == MEM_RESERVE) {
            to = min(to, (at & ~0xFFFFull) + 0x10000);
            if (!vm_fault(at, false)) return;
        }
        at = to;
    }
}

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && vm_fault(r->ExceptionInformation[1], r->ExceptionInformation[0] == 1)) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

void vm_init(void)
{
    HANDLE me = GetCurrentProcess();
    for (u32 i = 0; i < countof(zones); i++)
        if (!VirtualAlloc2(me, (void *)zones[i][0], zones[i][1] - zones[i][0], MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
            die("cannot reserve guest memory at %llx (%lu)", zones[i][0], GetLastError());
    AddVectoredExceptionHandler(1, on_fault);
}

void vm_release(HANDLE section)
{
    bool used = false;
    AcquireSRWLockShared(&lock);
    for (u32 i = 0; i < count && !used; i++) used = regions[i].section == section;
    ReleaseSRWLockShared(&lock);
    if (!used) CloseHandle(section);
}
