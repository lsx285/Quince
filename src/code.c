#include "guest.h"
#include "jit.h"
#include <malloc.h>

typedef struct {
    u64 pc;
    u32 host, size, n, marks;
} Unit;

enum { CHUNK = 1 << 20, RETURNS = 256 << 10, GRAIN = 1 << 16 };
#define TABLES (TABLE_END + (TABLE_END >> 11))

static SRWLOCK lock = SRWLOCK_INIT;
static u8 *const base = (u8 *)(CODE_BASE - CODE_SIZE);
static u8 *at, *ready, *units_from;
static Unit *units;
static u32 unit_count, unit_cap, *marks, mark_count, mark_cap;
static Jump *links;
static u32 link_count, link_cap;
static u8 pages[TABLE_END / PAGE / 8];
static u8 *const tagged = (u8 *)(CODE_BASE + TABLE_END);
static u64 page_lo = ~0ull, page_hi;
static volatile u32 epoch;

static i32 *slot(u64 pc) { return (i32 *)(CODE_BASE + pc); }

static u8 *lookup(u64 pc)
{
    i32 e = *(volatile i32 *)slot(pc);
    return e ? (u8 *)CODE_BASE + e : nullptr;
}

static void *grow(void *v, u32 need, u32 *cap, u32 size)
{
    if (need <= *cap) return v;
    while (*cap < need) *cap = *cap ? *cap * 2 : 4096;
    return realloc(v, (u64)*cap * size);
}

static u8 *install(u64 pc, u64 lo, u64 hi)
{
    static Block b;
    while (at + UNIT_ROOM > ready) {
        if ((u64)ready >= CODE_BASE) die("the translated code no longer fits");
        if (!VirtualAlloc(ready, CHUNK, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) die("cannot grow the code cache (%lu)", GetLastError());
        ready += CHUNK;
    }
    b.pc = pc;
    b.lo = lo;
    b.hi = hi;
    jit_translate(&b, at);
    units = grow(units, unit_count + 1, &unit_cap, sizeof *units);
    marks = grow(marks, mark_count + b.n, &mark_cap, sizeof *marks);
    links = grow(links, link_count + b.nlinks, &link_cap, sizeof *links);
    units[unit_count++] = (Unit){pc, (u32)(at - base), (u32)(b.end - at), b.n, mark_count};
    memcpy(marks + mark_count, b.marks, b.n * sizeof *marks);
    mark_count += b.n;
    memcpy(links + link_count, b.links, b.nlinks * sizeof *links);
    link_count += b.nlinks;
    u8 *host = b.entries[0];
    at = (u8 *)(((u64)b.end + 31) & ~31ull);
    for (u32 k = 0; k < b.n; k++) {
        u64 g = pc + k * 4;
        if (!b.entries[k] || *slot(g)) continue;
        pages[g / PAGE / 8] |= 1 << (g / PAGE & 7);
        page_lo = min(page_lo, g / PAGE);
        page_hi = max(page_hi, g / PAGE + 1);
        *(volatile i32 *)slot(g) = (i32)(b.entries[k] - (u8 *)CODE_BASE);
    }
    return host;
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
    AcquireSRWLockExclusive(&lock);
    host = lookup(pc);
    if (!host) host = install(pc, lo, hi);
    ReleaseSRWLockExclusive(&lock);
    return host;
}

void jit_flush(u64 from, u64 to)
{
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
    for (u32 i = 0; i < link_count; i++)
        if (links[i].target / PAGE >= a && links[i].target / PAGE < e) jit_patch(links[i].from, links[i].stub);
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
    tagged[pc >> 11] |= 1 << (pc >> 8 & 7);
    for (u32 i = 0; i < unit_count; i++) {
        const Unit *u = &units[i];
        if (u->pc > pc || u->pc + u->n * 4 <= pc) continue;
        for (u32 k = 0; k < u->n; k++)
            if ((u64)(lookup(u->pc + k * 4) - base - u->host) < u->size) *slot(u->pc + k * 4) = 0;
        for (u32 k = 0; k < link_count; k++)
            if (links[k].target - u->pc < u->n * 4) jit_patch(links[k].from, links[k].stub);
    }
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
    AcquireSRWLockShared(&lock);
    if (lookup(c->pc) == host) jit_patch(from, host);
    ReleaseSRWLockShared(&lock);
    return host;
}

static void start(void)
{
    u8 *(*const fn[THUNKS])(Cpu *) = {[T_MISS] = resume, [T_STEP] = on_step, [T_SVC] = on_svc, [T_POLL] = on_poll, [T_LINK] = on_link, [T_RETRY] = on_retry};
    if (!VirtualAlloc(base, CODE_SIZE, MEM_RESERVE, PAGE_EXECUTE_READWRITE) || !VirtualAlloc((void *)CODE_BASE, TABLES, MEM_RESERVE, PAGE_READWRITE)
        || !VirtualAlloc((void *)CODE_BASE, 4096, MEM_COMMIT, PAGE_EXECUTE_READWRITE) || !VirtualAlloc(base, CHUNK, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
        die("cannot reserve the code cache (%lu)", GetLastError());
    ready = base + CHUNK;
    units_from = at = (u8 *)(((u64)jit_thunks(base, fn) + 63) & ~63ull);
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
    if (memory && r->ExceptionInformation[0] == EXCEPTION_EXECUTE_FAULT && !x->Rax) {
        x->Rip = (u64)thunks[T_MISS];
        return true;
    }
    if (memory && fault - CODE_BASE < TABLES) return VirtualAlloc((void *)(fault & ~(u64)(GRAIN - 1)), GRAIN, MEM_COMMIT, PAGE_READWRITE);
    if (!c || x->Rip - (u64)base >= CODE_SIZE) return false;
    if (x->Rip < (u64)units_from) {
        if (x->Rcx != CODE_BASE) return false;
        x->Rip = (u64)thunks[T_MISS];
        return true;
    }
    u32 host = (u32)(x->Rip - (u64)base), lo = 0, hi = unit_count;
    while (hi - lo > 1) {
        u32 m = (lo + hi) / 2;
        if (units[m].host <= host) lo = m;
        else hi = m;
    }
    const Unit *u = &units[lo];
    const u32 *m = marks + u->marks;
    u32 k = u->n - 1;
    while (k && m[k] >> 3 > host - u->host) k--;
    jit_context(c, x, m[k] & 7);
    c->pc = u->pc + k * 4;
    if (memory) retranslate(c->pc);
    x->Rax = c->pc;
    x->Rip = (u64)thunks[T_RETRY];
    return true;
}
