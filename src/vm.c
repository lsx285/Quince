#include "guest.h"
#include "jit.h"
#include <psapi.h>

void *kalloc(u64 size);
void kernel_lock(void);
void kernel_unlock(void);

#pragma comment(lib, "onecore.lib")

static Region *regions;
static u32 count, cap;
static const u64 zones[][2] = {{ARENA_LO, ARENA_HI}, {ARENA_HI, 0x5D0000000000}, {0x600000000000, GUEST_HI}};
static SRWLOCK lock = SRWLOCK_INIT;
enum : u64 { BIG = 16 << 20, PIECE = 128 << 20 };

static DWORD win_prot(u32 prot, u32 kind)
{
    if (prot & PROT_W) return kind == R_FILE ? PAGE_READONLY : PAGE_READWRITE;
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
        p = MapViewOfFile3(r->section, me, at, r->off, size, MEM_REPLACE_PLACEHOLDER, r->kind == R_FILE ? PAGE_READONLY : PAGE_READWRITE, nullptr, 0);
    if (p && (r->kind == R_FILE ? !r->prot : r->kind == R_SHARED && r->prot != (PROT_R | PROT_W))) {
        DWORD old;
        VirtualProtect(at, size, win_prot(r->prot, r->kind), &old);
    }
    return p;
}

static void present(u32 i)
{
    if (!regions[i].absent) return;
    regions[i].absent = false;
    if (!back(&regions[i])) die("vm: cannot map %llx (%lu)", regions[i].start, GetLastError());
}

static void detach(Region *r, u64 a, u64 e)
{
    if (r->absent) return;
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
    if (r.absent) {
        hi.off += at - r.start;
        erase(i);
        carve(lo.start, lo.end - lo.start);
        insert(i, lo);
        insert(i + 1, hi);
        return;
    }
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
    jit_flush(a, e);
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

static u64 find_free(u64 lo, u64 hi, u64 size, u64 mask)
{
    u64 at = (lo + mask) & ~mask;
    for (u32 i = find(lo); i < count && regions[i].start < hi; i++) {
        if (regions[i].start > at && regions[i].start - at >= size) return at;
        at = max(at, (regions[i].end + mask) & ~mask);
    }
    return at < hi && hi - at >= size ? at : 0;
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
    Region r = {at, at + size, off, section, (u8)prot, PROT_R | PROT_W | PROT_X, (u8)kind, tag, kind == R_FILE && size >= BIG};
    carve(at, size);
    if (!r.absent && !back(&r)) {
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
    u64 mask = flags >> VM_ALIGN ? (1ull << (flags >> VM_ALIGN)) - 1 : PAGE - 1;
    AcquireSRWLockExclusive(&lock);
    bool ok = in_arena(at, size) && !(at & mask);
    if (flags & VM_FIXED) {
        if (ok && flags & VM_OVERWRITE) unmap_locked(at, at + size);
        ok = ok && range_free(at, at + size);
        if (!ok) at = 0;
    } else if (!ok || !range_free(at, at + size)) {
        at = ok ? find_free(at, zone_of(at)[1], size, mask) : 0;
        if (!at && size <= 4ull << 30) at = find_free(ARENA_ANY, ARENA_HI, size, mask);
        for (u32 i = 1; !at && i < countof(zones); i++) at = find_free(zones[i][0], zones[i][1], size, mask);
    }
    if (at && section) {
        u64 mapped = limit > off ? min(size, limit - off) : 0, whole = page_down(mapped);
        u32 kind = flags & VM_SHARED ? R_SHARED : R_FILE;
        for (u64 o = 0, n; at && o < whole; o += n) {
            n = kind == R_FILE ? min(whole - o, PIECE) : whole;
            if (!add(at + o, n, prot, kind, section, off + o, tag)) at = 0;
        }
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
            present(i);
            if (r.prot & prot & PROT_X && prot & PROT_W) jit_changed(a, to);
            if (r.prot & PROT_X) jit_flush(a, to);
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
    if (i < count && regions[i].start <= at && regions[i].absent) {
        ReleaseSRWLockShared(&lock);
        AcquireSRWLockExclusive(&lock);
        i = find(at);
        if (i < count && regions[i].start <= at) present(i);
        ReleaseSRWLockExclusive(&lock);
        AcquireSRWLockShared(&lock);
        i = find(at);
    }
    if (i < count && regions[i].start <= at && regions[i].prot & (write ? PROT_W : PROT_R | PROT_W)) {
        MEMORY_BASIC_INFORMATION m;
        VirtualQuery((void *)at, &m, sizeof m);
        u64 a = max(at & ~0xFFFFull, max(regions[i].start, (u64)m.BaseAddress)), e = min((at & ~0xFFFFull) + 0x10000, min(regions[i].end, (u64)m.BaseAddress + m.RegionSize));
        if (m.State == MEM_RESERVE) {
            ok = VirtualAlloc((void *)a, e - a, MEM_COMMIT, win_prot(regions[i].prot, R_LAZY));
        } else if (write && regions[i].kind == R_FILE && m.Protect == PAGE_READONLY) {
            DWORD old;
            ok = VirtualProtect((void *)a, e - a, PAGE_WRITECOPY, &old);
        } else {
            ok = m.State == MEM_COMMIT && m.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | (write ? 0 : PAGE_READONLY));
        }
    }
    ReleaseSRWLockShared(&lock);
    return ok;
}

HANDLE vm_share(u64 at, u64 size, u64 *off)
{
    u64 e = at + size;
    HANDLE s = nullptr;
    AcquireSRWLockExclusive(&lock);
    u32 i = find(at), n = 0;
    u64 next = at;
    for (; i + n < count && next < e && regions[i + n].start <= next; n++) next = regions[i + n].end;
    if (next < e) goto done;
    for (u32 k = 0; k < n; k++) present(i + k);
    if (n == 1 && regions[i].kind == R_SHARED) {
        s = regions[i].section;
        *off = regions[i].off + at - regions[i].start;
        goto done;
    }
    s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, nullptr);
    u8 *v = s ? MapViewOfFile(s, FILE_MAP_WRITE, 0, 0, 0) : nullptr;
    if (!v) die("vm: cannot share %llx+%llx (%lu)", at, size, GetLastError());
    Region *old = malloc(n * sizeof *old);
    memcpy(old, regions + i, n * sizeof *old);
    MEMORY_BASIC_INFORMATION m;
    for (u64 a = at, to; a < e; a = to) {
        DWORD was;
        VirtualQuery((void *)a, &m, sizeof m);
        to = min(e, (u64)m.BaseAddress + m.RegionSize);
        if (m.State != MEM_COMMIT) continue;
        VirtualProtect((void *)a, to - a, PAGE_READONLY, &was);
        memcpy(v + (a - at), (void *)a, to - a);
    }
    UnmapViewOfFile(v);
    unmap_locked(at, e);
    for (u32 k = 0; k < n; k++) {
        u64 a = max(at, old[k].start), to = min(e, old[k].end);
        if (!add(a, to - a, old[k].prot, R_SHARED, s, a - at, old[k].tag)) die("vm: cannot map shared %llx (%lu)", a, GetLastError());
    }
    free(old);
    *off = 0;
done:
    ReleaseSRWLockExclusive(&lock);
    return s;
}

bool vm_write(u64 at, const void *from, u64 size)
{
    vm_touch((void *)at, size);
    AcquireSRWLockExclusive(&lock);
    const u8 *s = from;
    u64 a = at, e = at + size;
    for (u64 to; a < e; s += to - a, a = to) {
        u32 i = find(a);
        if (i == count || regions[i].start > a) break;
        present(i);
        const Region *r = &regions[i];
        DWORD old;
        to = min(e, r->end);
        if (!VirtualProtect((void *)a, to - a, r->kind == R_FILE ? PAGE_WRITECOPY : PAGE_READWRITE, &old)) break;
        memcpy((void *)a, s, to - a);
        VirtualProtect((void *)a, to - a, old, &old);
    }
    jit_changed(at, a);
    jit_flush(at, a);
    ReleaseSRWLockExclusive(&lock);
    return a >= e;
}

void vm_touch(const void *p, u64 size)
{
    u64 at = (u64)p & ~4095ull, e = (u64)p + size;
    MEMORY_BASIC_INFORMATION m;
    while (at < e && VirtualQuery((void *)at, &m, sizeof m)) {
        u64 to = (u64)m.BaseAddress + m.RegionSize;
        if (m.State == MEM_RESERVE || (m.Type == MEM_MAPPED && m.Protect == PAGE_READONLY)) {
            to = min(to, (at & ~0xFFFFull) + 0x10000);
            if (!vm_fault(at, m.State != MEM_RESERVE) && m.State == MEM_RESERVE) return;
        }
        at = to;
    }
}

bool vm_zero(u64 at, u64 size)
{
    u64 e = at + size;
    MEMORY_BASIC_INFORMATION m;
    while (at < e && VirtualQuery((void *)at, &m, sizeof m)) {
        u64 to = min(e, (u64)m.BaseAddress + m.RegionSize);
        if (m.State == MEM_COMMIT) {
            if (!(m.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && !vm_fault(at, true)) return false;
            memset((void *)at, 0, to - at);
        }
        at = to;
    }
    return true;
}

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    u64 kind = r->ExceptionInformation[0];
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && kind != EXCEPTION_EXECUTE_FAULT && zone_of(r->ExceptionInformation[1]) && vm_fault(r->ExceptionInformation[1], kind == EXCEPTION_WRITE_FAULT)) return EXCEPTION_CONTINUE_EXECUTION;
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

void vm_export(HANDLE to, Region **out, u32 *n, u32 *size)
{
    HANDLE me = GetCurrentProcess();
    AcquireSRWLockShared(&lock);
    Region *v = malloc(count * sizeof *v);
    u32 k = count;
    memcpy(v, regions, k * sizeof *v);
    for (u32 i = 0; i < k; i++) {
        if (!v[i].section) continue;
        u32 j = i;
        while (j && regions[j - 1].section != regions[i].section) j--;
        if (j) v[i].section = v[j - 1].section;
        else if (!DuplicateHandle(me, regions[i].section, to, &v[i].section, 0, FALSE, DUPLICATE_SAME_ACCESS)) die("fork: cannot pass a mapping (%lu)", GetLastError());
    }
    ReleaseSRWLockShared(&lock);
    kernel_lock();
    Region *s = kalloc(k * sizeof *s);
    memcpy(s, v, k * sizeof *s);
    *size = k * sizeof *s;
    *n = k;
    *out = s;
    kernel_unlock();
    free(v);
}

static bool same_region(const Region *a, const Region *b)
{
    if (a->start != b->start || a->end != b->end || a->kind != b->kind || a->prot != b->prot || a->off != b->off) return false;
    return a->kind != R_FILE || CompareObjectHandles(a->section, b->section);
}

static void copy_pages(u64 a, u64 e, HANDLE from, bool anon)
{
    static u8 buf[1 << 20];
    static const u8 zero[4096];
    for (u64 at = a; at < e;) {
        u64 n = min(e - at, sizeof buf);
        SIZE_T got;
        if (!ReadProcessMemory(from, (void *)at, buf, n, &got)) die("fork: cannot read %llx+%llx (%lu)", at, n, GetLastError());
        for (u64 o = 0; o < n; o += 4096) {
            if (anon ? !memcmp(buf + o, zero, 4096) : !memcmp(buf + o, (void *)(at + o), 4096)) continue;
            memcpy((void *)(at + o), buf + o, 4096);
        }
        at += n;
    }
}

static void copy_region(const Region *r, HANDLE from)
{
    u64 size = r->end - r->start;
    DWORD old;
    if (r->kind == R_FILE) {
        if (r->prot & PROT_X || r->absent) return;
        present(find(r->start));
        u64 n = size / 4096;
        PSAPI_WORKING_SET_EX_INFORMATION *ws = malloc(n * sizeof *ws);
        for (u64 i = 0; i < n; i++) ws[i].VirtualAddress = (void *)(r->start + i * 4096);
        K32QueryWorkingSetEx(from, ws, (DWORD)(n * sizeof *ws));
        for (u64 i = 0, j; i < n; i = j) {
            j = i + 1;
            if (!ws[i].VirtualAttributes.Valid || ws[i].VirtualAttributes.Shared) continue;
            while (j < n && ws[j].VirtualAttributes.Valid && !ws[j].VirtualAttributes.Shared) j++;
            u64 a = r->start + i * 4096, e = r->start + j * 4096;
            VirtualProtect((void *)a, e - a, PAGE_WRITECOPY, &old);
            copy_pages(a, e, from, false);
            if (!(r->prot & PROT_W)) VirtualProtect((void *)a, e - a, win_prot(r->prot, r->kind), &old);
        }
        free(ws);
        return;
    }
    MEMORY_BASIC_INFORMATION m;
    for (u64 at = r->start; at < r->end; at = (u64)m.BaseAddress + m.RegionSize) {
        if (!VirtualQueryEx(from, (void *)at, &m, sizeof m)) return;
        if (m.State != MEM_COMMIT || m.Protect == PAGE_NOACCESS) continue;
        u64 e = min(r->end, (u64)m.BaseAddress + m.RegionSize);
        if (r->kind == R_LAZY) VirtualAlloc((void *)at, e - at, MEM_COMMIT, PAGE_READWRITE);
        else VirtualProtect((void *)at, e - at, PAGE_READWRITE, &old);
        copy_pages(at, e, from, true);
        if (r->prot != (PROT_R | PROT_W)) VirtualProtect((void *)at, e - at, win_prot(r->prot, r->kind), &old);
    }
}

void vm_adopt(const Region *v, u32 n, HANDLE from)
{
    AcquireSRWLockExclusive(&lock);
    for (u32 i = 0; i < count;) {
        u32 k = 0;
        while (k < n && !same_region(&regions[i], &v[k])) k++;
        if (k < n) i++;
        else unmap_locked(regions[i].start, regions[i].end), i = 0;
    }
    for (u32 i = 0; i < n; i++) {
        u32 at = find(v[i].start);
        if ((at == count || regions[at].start >= v[i].end) && !add(v[i].start, v[i].end - v[i].start, v[i].prot, v[i].kind, v[i].section, v[i].off, v[i].tag))
            die("fork: cannot map %llx (%lu)", v[i].start, GetLastError());
    }
    for (u32 i = 0; i < n; i++)
        if (v[i].kind != R_SHARED) copy_region(&v[i], from);
    ReleaseSRWLockExclusive(&lock);
}
