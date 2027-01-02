#include "file.h"

enum { SIGKILL = 9, SIGSTOP = 17, SIGCONT = 19, SIGCHLD = 20, ONSTACK = 1, RESTART = 2, RESETHAND = 4, NODEFER = 0x10 };
#define BIT(s) (1u << ((s) - 1))

static const u32 ignored = BIT(16) | BIT(19) | BIT(20) | BIT(23) | BIT(28) | BIT(29), stops = BIT(17) | BIT(18) | BIT(21) | BIT(22), cores = BIT(3) | BIT(4) | BIT(5) | BIT(6) | BIT(7) | BIT(8) | BIT(10) | BIT(11) | BIT(12);

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static u32 due(const Thread *t)
{
    u32 set = (t->task->sigpend | t->sigpend) & ~t->sigmask;
    return on_hold(t) ? set & BIT(SIGKILL) : set;
}

bool signal_due(const Thread *t) { return due(t); }

void signal_task(Task *t, u32 sig, Thread *to)
{
    if (!sig || t->state != TASK_LIVE || t == K->kernel) return;
    for (Note *n = t->notes; n; n = n->peer)
        if (n->filter == -6 && n->ident == sig) {
            n->data++;
            notes_fire(n, ~0u);
        }
    if (sig == SIGCONT) t->stopped = false, wake_all(&t->stopped);
    u64 handler = t->act[sig].handler;
    if (sig != SIGKILL && sig != SIGSTOP && (handler == 1 || (!handler && ignored & BIT(sig)))) return;
    if (to) to->sigpend |= BIT(sig);
    else t->sigpend |= BIT(sig);
    for (Thread *h = to ? to : t->threads; h; h = to ? nullptr : h->next) {
        if (!due(h)) continue;
        if (h->chan) interrupt(h);
        else wake_all(&t->control);
        return;
    }
}

void signal_fault(u32 sig)
{
    lock();
    if (self->sigmask & BIT(sig) || task->act[sig].handler == 1) task->act[sig].handler = 0, self->sigmask &= ~BIT(sig);
    signal_task(task, sig, self);
    unlock();
}

typedef struct {
    u32 onstack, mask;
    u64 sp, size;
    u32 flags, pad;
    u64 link, mcsize, mcontext;
} Context;

typedef struct {
    u64 at;
    u32 esr, exception;
    u64 x[33];
    u32 cpsr, pad;
    V v[32];
    u32 fpsr, fpcr;
} Machine;

static void enter(Cpu *c, u32 sig, const Action *a, u32 old_mask)
{
    u64 sp = c->x[31] - 128;
    bool alt = a->flags & ONSTACK && self->alt_size && !(sp >= self->alt_sp && sp < self->alt_sp + self->alt_size);
    if (alt) sp = self->alt_sp + self->alt_size;
    sp = (sp - sizeof(Machine)) & ~15ull;
    Machine *m = (Machine *)sp;
    sp -= (sizeof(Context) + 15) & ~15ull;
    Context *u = (Context *)sp;
    sp -= 112;
    u32 *info = (u32 *)sp;
    vm_touch(info, c->x[31] - sp < 65536 ? c->x[31] - sp : 4096);
    *m = (Machine){.cpsr = c->nzcv << 28, .fpsr = c->fpsr, .fpcr = c->fpcr, .at = c->fault};
    memcpy(m->x, c->x, 256);
    m->x[32] = c->pc;
    memcpy(m->v, c->v, sizeof m->v);
    *u = (Context){alt, old_mask, self->alt_sp, self->alt_size, self->alt_size ? alt : 4, 0, 0, sizeof *m, (u64)m};
    memset(info, 0, 104);
    info[0] = sig;
    memcpy(info + 6, &c->fault, 8);
    c->x[0] = a->handler;
    c->x[1] = 30;
    c->x[2] = sig;
    c->x[3] = sp;
    c->x[4] = (u64)u;
    c->x[5] = (u64)u ^ 0x5155494E;
    c->x[31] = sp;
    c->pc = a->tramp;
}

void signal_deliver(Cpu *c)
{
    for (;;) {
        lock();
        Task *t = task;
        hold();
        u32 set = due(self);
        if (!set) {
            unlock();
            return;
        }
        u32 sig = set & BIT(SIGKILL) ? SIGKILL : _tzcnt_u32(set) + 1;
        t->sigpend &= ~BIT(sig);
        self->sigpend &= ~BIT(sig);
        if (t->tracer && sig != SIGKILL && !(sig = trap_stop(sig))) {
            unlock();
            continue;
        }
        Action a = t->act[sig];
        u32 old = self->saved_mask_set ? self->saved_mask : self->sigmask;
        if (a.handler > 1 && sig != SIGKILL) {
            self->saved_mask_set = false;
            self->sigmask |= a.mask | (a.flags & NODEFER ? 0 : BIT(sig));
            if (a.flags & RESETHAND) t->act[sig].handler = 0;
            unlock();
            if (c->interrupted && a.flags & RESTART) {
                c->x[0] = c->arg0;
                c->x[1] = c->arg1;
                c->nzcv = c->flags0;
                c->pc -= 4;
            }
            c->interrupted = false;
            enter(c, sig, &a, old);
            return;
        }
        if (stops & BIT(sig) && !a.handler) {
            t->stopped = true;
            t->status = sig << 8 | 0x7F;
            if (t->parent) wake_all(&t->parent->state);
            unlock();
            continue;
        }
        bool fatal = !a.handler && !(ignored & BIT(sig));
        unlock();
        if (fatal || sig == SIGKILL) {
            if (cores & BIT(sig)) tracef("[%u] %s: killed by signal %u\n", t->pid, t->path, sig), dump(c);
            task_exit(sig);
        }
    }
}

static Ret action(u32 sig, const u64 *set, u64 *old)
{
    if (!sig || sig > 31 || (set && (sig == SIGKILL || sig == SIGSTOP))) return fail(EINVAL);
    lock();
    Action a = task->act[sig];
    if (set) {
        task->act[sig] = (Action){set[0], set[1], (u32)set[2] & ~(BIT(SIGKILL) | BIT(SIGSTOP)), (u32)(set[2] >> 32)};
        if (set[0] == 1) task->sigpend &= ~BIT(sig);
    }
    unlock();
    if (old) old[0] = a.handler, old[1] = a.mask | (u64)a.flags << 32;
    return ok(0);
}

static Ret set_mask(u32 how, const u32 *set, u32 *old)
{
    u32 m = self->sigmask;
    if (old) *old = m;
    if (!set) return ok(0);
    m = how == 1 ? m | *set : how == 2 ? m & ~*set : *set;
    self->sigmask = m & ~(BIT(SIGKILL) | BIT(SIGSTOP));
    return ok(0);
}

static Ret send(i32 pid, u32 sig)
{
    if (sig > 31) return fail(EINVAL);
    u32 hits = 0;
    lock();
    for (Task *t = K->tasks; t; t = t->next) {
        if (t->pid < 2 || t->state != TASK_LIVE) continue;
        if (pid > 0 ? t->pid != (u32)pid : t->pgid != (pid == 0 ? task->pgid : (u32)-pid) && pid != -1) continue;
        if (pid == -1 && t == task) continue;
        hits++;
        signal_task(t, sig, nullptr);
    }
    unlock();
    return hits ? ok(0) : fail(ESRCH);
}

static Ret wait_signal(u32 set, u32 *out)
{
    lock();
    u32 old = self->sigmask, got;
    self->sigmask = ~set;
    while (!(got = (task->sigpend | self->sigpend) & set)) sleep_on(&self->sigpend, FOREVER);
    u32 sig = _tzcnt_u32(got) + 1;
    task->sigpend &= ~BIT(sig);
    self->sigpend &= ~BIT(sig);
    self->sigmask = old;
    unlock();
    *out = sig;
    return ok(0);
}

static Ret restore(Cpu *c, const Context *u)
{
    if (!u) return ok(0);
    const Machine *m = (const Machine *)u->mcontext;
    memcpy(c->x, m->x, 256);
    c->pc = m->x[32];
    c->nzcv = m->cpsr >> 28;
    memcpy(c->v, m->v, sizeof c->v);
    c->fpsr = m->fpsr;
    set_fpcr(c, m->fpcr);
    self->sigmask = u->mask;
    return (Ret){.err = -1};
}

Ret signal_call(Cpu *c, u32 n, const u64 *a, bool *known)
{
    switch (n) {
    case 37: return send((i32)a[0], (u32)a[1]);
    case 46: return action((u32)a[0], (const u64 *)a[1], (u64 *)a[2]);
    case 48: case 329: return set_mask((u32)a[0], (const u32 *)a[1], (u32 *)a[2]);
    case 52: *(u32 *)a[0] = task->sigpend | self->sigpend; return ok(0);
    case 53: {
        if (a[1]) {
            u64 v[3] = {self->alt_sp, self->alt_size, self->alt_size ? 0 : 4};
            memcpy((void *)a[1], v, 20);
        }
        const u64 *s = (const u64 *)a[0];
        if (s) self->alt_sp = s[0], self->alt_size = (u32)s[2] & 4 ? 0 : s[1];
        return ok(0);
    }
    case 111: case 410:
        self->saved_mask = self->sigmask;
        self->saved_mask_set = true;
        self->sigmask = (u32)a[0];
        lock();
        while (!due(self)) sleep_on(&self->saved_mask, FOREVER);
        unlock();
        return fail(EINTR);
    case 184: return restore(c, (const Context *)a[0]);
    case 328: {
        lock();
        Entry *e = entry_of(task, (u32)a[0]);
        Thread *t = e && e->port->kind == PORT_THREAD ? (Thread *)e->port->object : nullptr;
        if (t) signal_task(task, (u32)a[1], t);
        unlock();
        return t ? ok(0) : fail(ESRCH);
    }
    case 330: case 422: return wait_signal(*(u32 *)a[0], (u32 *)a[1]);
    case 331: self->sigmask = ~(BIT(SIGKILL) | BIT(SIGSTOP)); return ok(0);
    }
    *known = false;
    return fail(ENOSYS);
}
