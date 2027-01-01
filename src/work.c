#include "file.h"

enum {
    OVERCOMMIT = 0x10000, REUSE = 0x20000, NEWSPI = 0x40000, EVENTS = 0x80000, MANAGER = 0x100000, TSD_SET = 0x200000, WORKLOOP = 0x400000, COOPERATIVE = 0x1000000, QOS = 0x4000,
    MANAGER_NOTE = 0x02000000, GUARD = PAGE, STACK = 512 << 10, OFFSET = 12 << 10, LIST = 16 * 72, MAX_WORKERS = 512, EXIT_EVENTS = -1,
};

static u64 worker_start, pthread_size;
static u32 tsd_offset;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

void pool_start_addrs(u64 start, u64 size, u32 tsd)
{
    worker_start = start;
    pthread_size = size;
    tsd_offset = tsd;
}

static u32 cpus(void)
{
    static u32 n;
    return n ? n : (n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
}

static bool has_note(const Kq *q, bool manager)
{
    for (const Note *n = q->head; n; n = n->active_next)
        if (!(n->qos & MANAGER_NOTE) == !manager) return true;
    return false;
}

static u32 note_qos(const Kq *q)
{
    for (const Note *n = q->head; n; n = n->active_next) {
        u32 bits = (u32)n->qos >> 8 & 0x3F;
        if (!(n->qos & MANAGER_NOTE) && bits) return 32 - _lzcnt_u32(bits);
    }
    return 4;
}

static bool assign(Task *t, Thread *h, bool commit)
{
    Pool *p = &t->pool;
    Kq *q = p->kq;
    if (q && !q->owner && has_note(q, true)) {
        if (commit) q->owner = h, h->work = WORK_EVENTS, h->loop = q, h->work_flags = EVENTS | NEWSPI | MANAGER;
        return true;
    }
    if (q && !q->servicer && has_note(q, false)) {
        if (commit) q->servicer = h, h->work = WORK_EVENTS, h->loop = q, h->work_flags = EVENTS | NEWSPI | QOS | note_qos(q);
        return true;
    }
    Kq *best = nullptr;
    for (q = p->loops; q; q = q->next)
        if (q->head && !q->servicer && (!best || q->qos > best->qos)) best = q;
    u32 room = p->nactive < cpus(), qos = 0;
    for (u32 i = 7; i && !qos; i--)
        if (p->plain[1][i] || (room && (p->plain[0][i] || p->coop[i]))) qos = i;
    if (best && max(best->qos, 1u) >= qos) {
        if (commit) {
            best->servicer = h;
            h->work = WORK_LOOP;
            h->loop = best;
            h->work_flags = EVENTS | WORKLOOP | NEWSPI | QOS | max(best->qos, 1u) | (best->overcommit ? OVERCOMMIT : 0);
        }
        return true;
    }
    if (!qos) return false;
    if (!commit) return true;
    h->work = WORK_PLAIN;
    h->loop = nullptr;
    h->work_flags = NEWSPI | QOS | qos;
    if (p->plain[1][qos]) {
        p->plain[1][qos]--;
        h->work_flags |= OVERCOMMIT;
        return true;
    }
    if (p->plain[0][qos]) p->plain[0][qos]--;
    else p->coop[qos]--, h->work_flags |= COOPERATIVE;
    h->active = true;
    p->nactive++;
    return true;
}

void pool_kick(Task *t)
{
    Pool *p = &t->pool;
    if (!p->open || t->dying) return;
    while (assign(t, nullptr, false)) {
        Thread *h = p->idle;
        if (!h) {
            if (!p->creating && p->nthreads < MAX_WORKERS) {
                p->creating = 1;
                wake_all(&t->control);
            }
            return;
        }
        p->idle = h->idle_next;
        assign(t, h, true);
        wake_all(h);
    }
}

static void finish(Thread *h)
{
    Pool *p = &h->task->pool;
    if (h->active) h->active = false, p->nactive--;
    if (h->loop) {
        if (h->loop->servicer == h) h->loop->servicer = nullptr;
        if (h->loop->kind == KQ_POOL && h->loop->owner == h) h->loop->owner = nullptr;
    }
    h->loop = nullptr;
    h->work = WORK_NONE;
}

void pool_exit(Thread *h)
{
    if (!h->stack) return;
    Thread **p = &h->task->pool.idle;
    while (*p && *p != h) p = &(*p)->idle_next;
    if (*p) *p = h->idle_next;
    finish(h);
    h->task->pool.nthreads--;
    h->stack = 0;
}

static void enter(Cpu *c, Thread *h, u64 errors)
{
    u64 self_at = h->stack + STACK + GUARD + OFFSET, list = self_at - LIST, top = self_at & ~15ull;
    u32 flags = h->work_flags | (h->used ? REUSE : 0) | TSD_SET;
    i64 n = 0;
    u64 events = 0;
    if (h->work == WORK_EXIT) {
        n = EXIT_EVENTS;
        flags = QOS | 1 | REUSE | TSD_SET | NEWSPI;
        if (!h->used) flags &= ~REUSE;
    } else if (h->work != WORK_PLAIN) {
        top = list - 16;
        *(u64 *)(list - 8) = h->loop->id;
        n = errors;
        n += pool_events(h->loop, list + errors * 72, (u32)(16 - errors), &top, flags & MANAGER ? 1 : h->loop->kind == KQ_POOL ? 2 : 0);
        events = list;
    }
    h->used = true;
    memset(c->x, 0, sizeof c->x);
    c->x[0] = self_at;
    c->x[1] = h->port;
    c->x[2] = h->stack + GUARD;
    c->x[3] = events;
    c->x[4] = flags;
    c->x[5] = (u32)n;
    c->x[31] = top & ~15ull;
    c->tpidrro = self_at + tsd_offset;
    c->pc = worker_start;
    h->pthread = self_at;
}

static void park(Cpu *c)
{
    Thread *h = self;
    Pool *p = &h->task->pool;
    for (;;) {
        finish(h);
        if (!assign(h->task, h, true)) {
            h->idle_next = p->idle;
            p->idle = h;
            while (h->work == WORK_NONE) {
                i32 r = sleep_on(h, mach_time() + 5000000000);
                if (h->work != WORK_NONE || !r) continue;
                if (h->task->dying) {
                    unlock();
                    ExitThread(0);
                }
                Thread **i = &p->idle;
                while (*i != h) i = &(*i)->idle_next;
                *i = h->idle_next;
                h->work = WORK_EXIT;
            }
        }
        pool_kick(h->task);
        enter(c, h, 0);
        if (h->work == WORK_EVENTS || h->work == WORK_LOOP)
            if (!c->x[5]) continue;
        return;
    }
}

static DWORD WINAPI worker(void *arg)
{
    Cpu *c = arg;
    lock();
    Task *t = task;
    Thread *h = self = thread_new(t);
    h->wintid = GetCurrentThreadId();
    h->sigmask = ~0u;
    h->stack = c->ex_addr;
    h->port = give_right(t, h->self, RIGHT_SEND);
    c->ex_addr = 0;
    t->pool.creating = 0;
    t->pool.nthreads++;
    park(c);
    unlock();
    run(c);
    return 0;
}

void pool_create(Task *t)
{
    (void)t;
    u64 stack = vm_map(0, GUARD + STACK + OFFSET + pthread_size, PROT_R | PROT_W, 0, nullptr, 0, 0, 30);
    if (!stack) die("out of memory for worker threads");
    vm_protect(stack, GUARD, 0);
    vm_touch((void *)(stack + STACK), GUARD + OFFSET + pthread_size);
    Cpu *c = _aligned_malloc(sizeof *c, 64);
    memset(c, 0, sizeof *c);
    c->ex_addr = stack;
    HANDLE h = CreateThread(nullptr, 1 << 20, worker, c, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) die("cannot create a worker thread (%lu)", GetLastError());
    CloseHandle(h);
}

static Ret back_to_pool(Cpu *c, u64 list, u32 n)
{
    Thread *h = self;
    vm_touch((void *)(h->stack + STACK - 32768), GUARD + OFFSET + 32768);
    lock();
    Kq *q = h->loop;
    u32 errors = 0;
    if (list && n && q) {
        u64 out = h->stack + STACK + GUARD + OFFSET - LIST;
        kq_change(q, (const u64 *)list, n, 72, out, 16, &errors);
        if (errors || q->head) {
            enter(c, h, errors);
            if (c->x[5]) {
                pool_kick(task);
                unlock();
                return (Ret){.err = -1};
            }
        }
    }
    park(c);
    unlock();
    return (Ret){.err = -1};
}

static u32 qos_of(u64 pri)
{
    u32 bits = (u32)pri >> 8 & 0x3F;
    return bits ? 32 - _lzcnt_u32(bits) : 4;
}

Ret pool_call(Cpu *c, u32 n, const u64 *a, bool *known)
{
    if (n == 367) {
        lock();
        task->pool.open = true;
        unlock();
        return ok(0);
    }
    if (n != 368) {
        *known = false;
        return fail(ENOSYS);
    }
    Pool *p = &task->pool;
    switch (a[0]) {
    case 0x4: return back_to_pool(c, 0, 0);
    case 0x40: case 0x100: return back_to_pool(c, a[1], (u32)a[2]);
    case 0x10: case 0x80: case 0x400: return ok(0);
    case 0x20: case 0x30:
        lock();
        if (a[3] & 0x08000000) p->coop[qos_of(a[3])] += (u32)a[2];
        else p->plain[a[3] >> 31 & 1][qos_of(a[3])] += (u32)a[2];
        p->open = true;
        pool_kick(task);
        unlock();
        return ok(0);
    case 0x200: return ok(p->nactive > cpus());
    }
    return fail(EINVAL);
}
