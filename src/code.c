#include "guest.h"
#include "jit.h"
#include <malloc.h>

#pragma comment(lib, "onecore")

typedef struct {
    u64 pc;
    u32 host, size, n, marks;
} Unit;

enum : u64 {
    RETURNS = 256 << 10, GRAIN = 1 << 16, MAX_UNITS = 1 << 21, MAX_MARKS = 1 << 26, MAX_LINKS = 1 << 24,
    WINDOW = 32 << 20, TABLES = TABLE_END + (TABLE_END >> 11), OWN_SIZE = CODE_SIZE - SHARED_SIZE,
    UNITS_AT = GRAIN, MARKS_AT = UNITS_AT + MAX_UNITS * sizeof(Unit), LINKS_AT = MARKS_AT + MAX_MARKS * 4, META = LINKS_AT + MAX_LINKS * sizeof(Jump),
    CACHES_LO = 0x180000000, SIMULATOR_CACHE = 0x1C0000000,
};

typedef struct {
    u8 *code;
    Head *h;
} Store;

static SRWLOCK lock = SRWLOCK_INIT;
static u8 *const base = (u8 *)(CODE_BASE - CODE_SIZE);
static u8 *const tagged = (u8 *)(CODE_BASE + TABLE_END);
static const Store own = {(u8 *)(CODE_BASE - CODE_SIZE), (Head *)(CODE_BASE - CODE_SIZE - META)}, common = {(u8 *)(CODE_BASE - SHARED_SIZE), (Head *)(CODE_BASE - CODE_SIZE - META * 2)};
static struct {
    u64 at, size, offset;
    u32 prot;
} areas[3];
static SRWLOCK window = SRWLOCK_INIT;
static u64 common_at, common_size;
static HANDLE guard, section;
static bool changed;
bool jit_moved;
static u32 stubs;
static u8 pages[TABLE_END / PAGE / 8];
static u64 page_lo = ~0ull, page_hi;
static volatile u32 epoch;

static Unit *units(const Store *s) { return (Unit *)((u8 *)s->h + UNITS_AT); }
static u32 *marks(const Store *s) { return (u32 *)((u8 *)s->h + MARKS_AT); }
static Jump *links(const Store *s) { return (Jump *)((u8 *)s->h + LINKS_AT); }
static const Store *store_of(u64 pc) { return pc - common_at < common_size ? &common : &own; }
static bool is_common(const u8 *host) { return (u64)(host - common.code) < SHARED_SIZE; }

static void take(const Store *s)
{
    if (s == &common) WaitForSingleObject(guard, INFINITE);
}

static void release(const Store *s)
{
    if (s == &common) ReleaseMutex(guard);
}

static i32 *slot(u64 pc) { return (i32 *)(CODE_BASE + pc); }

static u8 *lookup(u64 pc)
{
    i32 e = *(volatile i32 *)slot(pc);
    return e ? (u8 *)CODE_BASE + e : nullptr;
}

static u8 *install(const Store *s, u64 pc, u64 lo, u64 hi)
{
    static Block b;
    Head *h = s->h;
    u8 *at = s->code + h->at;
    if (h->at + UNIT_ROOM > (s == &own ? OWN_SIZE : SHARED_SIZE) || h->units == MAX_UNITS || h->marks + UNIT > MAX_MARKS || h->links + UNIT > MAX_LINKS) die("the translated code no longer fits");
    b.pc = pc;
    b.lo = lo;
    b.hi = hi;
    jit_translate(&b, at);
    units(s)[h->units] = (Unit){pc, h->at, (u32)(b.end - at), b.n, h->marks};
    memcpy(marks(s) + h->marks, b.marks, b.n * sizeof *b.marks);
    memcpy(links(s) + h->links, b.links, b.nlinks * sizeof *b.links);
    h->marks += b.n;
    h->links += b.nlinks;
    h->at = (u32)(b.end - s->code + 31) & ~31u;
    h->units++;
    u8 *host = b.entries[0];
    for (u32 k = 0; k < b.n; k++) {
        u64 g = pc + k * 4;
        if (!b.entries[k] || *slot(g)) continue;
        if (s == &own) {
            pages[g / PAGE / 8] |= 1 << (g / PAGE & 7);
            page_lo = min(page_lo, g / PAGE);
            page_hi = max(page_hi, g / PAGE + 1);
        }
        *(volatile i32 *)slot(g) = (i32)(b.entries[k] - (u8 *)CODE_BASE);
    }
    return host;
}

static void map_common(u64 at, u64 offset, u64 size, u32 prot)
{
    if (!MapViewOfFile3(section, GetCurrentProcess(), (void *)at, offset, size, MEM_REPLACE_PLACEHOLDER, prot, nullptr, 0)) die("cannot map the translated code (%lu)", GetLastError());
}

static void reserve(u64 at, u64 size, u32 prot)
{
    if (!VirtualAlloc2(GetCurrentProcess(), (void *)at, size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, prot, nullptr, 0)) die("cannot reserve the code cache (%lu)", GetLastError());
}

static bool supply(u64 at)
{
    AcquireSRWLockExclusive(&window);
    MEMORY_BASIC_INFORMATION m;
    VirtualQuery((void *)at, &m, sizeof m);
    if (m.State == MEM_RESERVE) {
        u32 i = 0;
        while (i < countof(areas) && at - areas[i].at >= areas[i].size) i++;
        if (i < countof(areas)) {
            u64 o = (at - areas[i].at) & ~(WINDOW - 1), size = min(WINDOW, areas[i].size - o), start = areas[i].at + o;
            VirtualQuery((void *)start, &m, sizeof m);
            if (((u64)m.AllocationBase != start || m.RegionSize != size) && !VirtualFree((void *)start, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) die("cannot split the code window (%lu)", GetLastError());
            map_common(start, areas[i].offset + o, size, areas[i].prot);
        } else if (!VirtualAlloc((void *)(at & ~(GRAIN - 1)), GRAIN, MEM_COMMIT, at - (u64)base < CODE_SIZE ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE)) die("no memory for translated code (%lu)", GetLastError());
    }
    ReleaseSRWLockExclusive(&window);
    return true;
}

static void attach(u64 pc)
{
    for (u32 i = 0; i < 2 && !common_size; i++) {
        u64 at = i ? cache_base : SIMULATOR_CACHE;
        const u8 *c = (const u8 *)at;
        Region r;
        if (pc < at || !vm_query(at, &r) || r.start > at || memcmp(c, "dyld_v1", 7) || pc - at >= rd64(c + 0xE8)) continue;
        u64 size = (rd64(c + 0xE8) + (GRAIN << 11) - 1) & ~((GRAIN << 11) - 1);
        Head want = {.id = {rd64(c + 0x58), rd64(c + 0x60)}, .start = at, .size = size, .stubs = stubs};
        store_open(&want, META + (size >> 11) + size + SHARED_SIZE, &section, &guard);
        u64 flags = (u64)tagged + (at >> 11);
        if (!VirtualFree((void *)flags, size >> 11, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) || !VirtualFree(slot(at), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) die("cannot free the code table (%lu)", GetLastError());
        map_common(flags, META, size >> 11, PAGE_READWRITE);
        areas[0] = (typeof(*areas)){(u64)common.h, META, 0, PAGE_READWRITE};
        areas[1] = (typeof(*areas)){(u64)common.code, SHARED_SIZE, META + (size >> 11) + size, PAGE_EXECUTE_READWRITE};
        areas[2] = (typeof(*areas)){(u64)slot(at), size, META + (size >> 11), PAGE_READWRITE};
        common_at = at;
        common_size = size;
    }
    changed = true;
}

static void unlink_range(const Store *s, u64 from, u64 to)
{
    const Jump *l = links(s);
    for (u32 i = 0, n = s->h->links; i < n; i++)
        if (l[i].target >= from && l[i].target < to) jit_patch(l[i].from, l[i].stub);
}

static void leave_common(void)
{
    u64 at = common_at, size = common_size, flags = (u64)tagged + (at >> 11);
    HANDLE me = GetCurrentProcess();
    AcquireSRWLockExclusive(&window);
    MEMORY_BASIC_INFORMATION m;
    for (u64 o = 0; o < size; o += WINDOW) {
        VirtualQuery(slot(at + o), &m, sizeof m);
        if (m.State == MEM_COMMIT && !UnmapViewOfFile2(me, slot(at + o), MEM_PRESERVE_PLACEHOLDER)) die("cannot leave the shared code (%lu)", GetLastError());
    }
    VirtualQuery(slot(at), &m, sizeof m);
    if (m.RegionSize != size && !VirtualFree(slot(at), size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) die("cannot join the code table (%lu)", GetLastError());
    if (!UnmapViewOfFile2(me, (void *)flags, MEM_PRESERVE_PLACEHOLDER)) die("cannot leave the shared code (%lu)", GetLastError());
    reserve(flags, size >> 11, PAGE_READWRITE);
    reserve((u64)slot(at), size, PAGE_READWRITE);
    areas[2].size = 0;
    ReleaseSRWLockExclusive(&window);
    common_size = 0;
    unlink_range(&own, at, at + size);
    epoch++;
    jit_moved = true;
}

void jit_changed(u64 from, u64 to)
{
    if (to > CACHES_LO && from < ARENA_ANY) changed = true;
}

bool jit_tagged(u64 pc) { return tagged[pc >> 11] >> (pc >> 8 & 7) & 1; }

u8 *jit_find(u64 pc)
{
    if (pc < ARENA_LO || pc >= TABLE_END || pc & 3) return nullptr;
    u8 *host = lookup(pc);
    if (host) return host;
    Region r;
    if (!vm_query(pc, &r) || r.start > pc || !(r.prot & PROT_X)) return nullptr;
    u64 lo = r.start, hi = r.end;
    if (r.kind == R_LAZY) {
        lo = max(lo, pc - min(pc, UNIT * 4));
        hi = min(hi, pc + UNIT * 8);
        vm_touch((void *)lo, hi - lo);
    }
    bool join = !changed && r.kind == R_FILE && pc >= CACHES_LO && pc < ARENA_ANY;
    if (r.absent) vm_fault(pc, false);
    if (join) vm_touch((void *)SIMULATOR_CACHE, sizeof(u64) * 32), vm_touch((void *)cache_base, sizeof(u64) * 32);
    AcquireSRWLockExclusive(&lock);
    if (join && !changed) attach(pc);
    if (r.kind != R_FILE && store_of(pc) == &common) leave_common();
    const Store *s = store_of(pc);
    take(s);
    host = lookup(pc);
    if (!host) host = install(s, pc, lo, hi);
    release(s);
    ReleaseSRWLockExclusive(&lock);
    return host;
}

void jit_flush(u64 from, u64 to)
{
    if (from < common_at + common_size && to > common_at) {
        AcquireSRWLockExclusive(&lock);
        if (common_size) leave_common();
        ReleaseSRWLockExclusive(&lock);
    }
    u64 a = max(from / PAGE, page_lo), e = min((to + PAGE - 1) / PAGE, page_hi);
    bool any = false;
    for (u64 g = a; g < e && !any; g++) any = pages[g / 8] >> (g & 7) & 1;
    if (!any) return;
    AcquireSRWLockExclusive(&lock);
    for (u64 g = a; g < e; g++) {
        if (!(pages[g / 8] >> (g & 7) & 1)) continue;
        memset(slot(g * PAGE), 0, PAGE);
        pages[g / 8] &= ~(1 << (g & 7));
    }
    unlink_range(&own, a * PAGE, e * PAGE);
    epoch++;
    ReleaseSRWLockExclusive(&lock);
}

static bool stale(Cpu *c)
{
    if (c->epoch == epoch) return false;
    c->epoch = epoch;
    u8 *calls = (u8 *)c->host_at + FRAME;
    memset(calls, 0, (u64)((u8 *)c->host_sp - calls));
    return true;
}

static u8 *resume(Cpu *c)
{
    for (;;) {
        if (c->stop || c->irq) cpu_event(c);
        stale(c);
        u8 *host = jit_find(c->pc);
        if (host) return host;
        cpu_try(c);
    }
}

static u8 *on_step(Cpu *c)
{
    u64 next = c->pc + 4;
    cpu_try(c);
    return !c->stop && c->pc == next && !stale(c) ? nullptr : resume(c);
}

static void retranslate(u64 pc)
{
    if (pc >= TABLE_END || jit_tagged(pc)) return;
    AcquireSRWLockExclusive(&lock);
    const Store *s = store_of(pc);
    take(s);
    tagged[pc >> 11] |= 1 << (pc >> 8 & 7);
    for (u32 i = 0; i < s->h->units; i++) {
        const Unit *u = &units(s)[i];
        if (u->pc > pc || u->pc + u->n * 4 <= pc) continue;
        for (u32 k = 0; k < u->n; k++)
            if ((u64)(lookup(u->pc + k * 4) - s->code - u->host) < u->size) *slot(u->pc + k * 4) = 0;
        unlink_range(s, u->pc, u->pc + u->n * 4);
        if (s == &common) unlink_range(&own, u->pc, u->pc + u->n * 4);
    }
    release(s);
    ReleaseSRWLockExclusive(&lock);
}

static u8 *on_retry(Cpu *c)
{
    cpu_try(c);
    return resume(c);
}

static u8 *on_svc(Cpu *c)
{
    u64 next = c->pc;
    c->stop = STOP_SVC;
    cpu_event(c);
    return c->pc == next && !stale(c) ? nullptr : resume(c);
}

static u8 *on_poll(Cpu *c)
{
    u64 next = c->pc;
    cpu_event(c);
    return c->pc == next && !stale(c) ? nullptr : resume(c);
}

static u8 *on_link(Cpu *c)
{
    u8 *after = (u8 *)c->link, *from = after + (i32)rd32(after);
    u8 *host = jit_find(c->pc);
    if (!host) return resume(c);
    const Store *s = is_common(from) ? &common : &own;
    AcquireSRWLockShared(&lock);
    take(s);
    if ((s == &own || is_common(host)) && lookup(c->pc) == host) jit_patch(from, host);
    release(s);
    ReleaseSRWLockShared(&lock);
    return host;
}

static void start(void)
{
    u8 *(*const fn[THUNKS])(Cpu *) = {[T_MISS] = resume, [T_STEP] = on_step, [T_SVC] = on_svc, [T_POLL] = on_poll, [T_LINK] = on_link, [T_RETRY] = on_retry};
    HANDLE me = GetCurrentProcess();
    u8 *from = (u8 *)common.h;
    if (!VirtualAlloc2(me, from, META * 2 + CODE_SIZE + TABLES, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) || !VirtualFree(own.h, META, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)
        || !VirtualFree(base, OWN_SIZE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) || !VirtualFree((void *)CODE_BASE, TABLES, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        die("cannot reserve the code cache (%lu)", GetLastError());
    reserve((u64)own.h, META, PAGE_READWRITE);
    reserve((u64)base, OWN_SIZE, PAGE_EXECUTE_READWRITE);
    reserve(CODE_BASE, TABLES, PAGE_READWRITE);
    if (!VirtualAlloc((void *)CODE_BASE, 4096, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) die("cannot commit the code cache (%lu)", GetLastError());
    own.h->at = stubs = (u32)(jit_thunks(base, fn) - base + 63) & ~63u;
    *(u8 *)CODE_BASE = 0xE9;
    jit_patch((u8 *)CODE_BASE + 5, thunks[T_MISS]);
}

void jit_run(Cpu *c)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL first;
    InitOnceBeginInitialize(&once, 0, &first, nullptr);
    if (first) start(), InitOnceComplete(&once, 0, nullptr);
    u8 *top = _alloca(1024);
    memset(top, 0, 1024);
    c->host_sp = (void *)(((u64)top + 256) & ~15ull);
    c->host_limit = (u8 *)c->host_sp - RETURNS;
    c->host_at = (u8 *)c->host_sp - FRAME;
    c->epoch = epoch;
    jit_constants(c);
    ((void (*)(Cpu *, u8 *))thunks[T_ENTER])(c, resume(c));
    __builtin_unreachable();
}

bool jit_fault(EXCEPTION_POINTERS *e, Cpu *c)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    CONTEXT *x = e->ContextRecord;
    u64 fault = r->ExceptionInformation[1];
    bool memory = r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION;
    if (!memory && r->ExceptionCode != (DWORD)EXCEPTION_FLT_INVALID_OPERATION && r->ExceptionCode != (DWORD)STATUS_FLOAT_MULTIPLE_TRAPS && r->ExceptionCode != (DWORD)STATUS_FLOAT_MULTIPLE_FAULTS) return false;
    if (memory && fault - (u64)common.h < META * 2 + CODE_SIZE + TABLES) return supply(fault);
    if (memory && r->ExceptionInformation[0] == EXCEPTION_EXECUTE_FAULT && !x->Rax) {
        x->Rip = (u64)thunks[T_MISS];
        return true;
    }
    if (!c || x->Rip - (u64)base >= CODE_SIZE) return false;
    if (x->Rip < (u64)base + stubs) {
        if (x->Rcx != CODE_BASE) return false;
        x->Rip = (u64)thunks[T_MISS];
        return true;
    }
    const Store *s = is_common((u8 *)x->Rip) ? &common : &own;
    u32 host = (u32)(x->Rip - (u64)s->code), lo = 0, hi = s->h->units;
    while (hi - lo > 1) {
        u32 m = (lo + hi) / 2;
        if (units(s)[m].host <= host) lo = m;
        else hi = m;
    }
    const Unit *u = &units(s)[lo];
    const u32 *m = marks(s) + u->marks;
    u32 k = u->n - 1;
    while (k && m[k] >> 3 > host - u->host) k--;
    jit_context(c, x, m[k] & 7);
    c->pc = u->pc + k * 4;
    if (memory) retranslate(c->pc);
    x->Rax = c->pc;
    x->Rip = (u64)thunks[T_RETRY];
    return true;
}
