#include "file.h"
#include "mig.h"
#include "errno.h"
#include <stddef.h>

enum { KILL = 1 << 8, WIDE = 0x80000000, STATE64 = 6, EXCEPTION64 = 7, DEBUG64 = 15, NEON64 = 17, UNIFIED = 1, NO_PTRAUTH = 1 };

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

bool on_hold(const Thread *t) { return t->task->stopped || t->task->suspends || t->suspended; }

static bool running(const Task *t)
{
    for (const Thread *h = t->threads; h; h = h->next)
        if (h->cpu && !h->chan && h != self && on_hold(h)) return true;
    return false;
}

static bool present(const Task *t)
{
    const Task *k = K->tasks;
    while (k && k != t) k = k->next;
    return k;
}

static bool settle(const Task *t)
{
    wake_all(&t->control);
    for (u32 n = 0; n < 5000 && present(t) && t->state == TASK_LIVE && running(t); n++) sleep_on(&t->suspends, mach_time() + 200000);
    return present(t);
}

static void release(Task *t) { wake_all(&t->stopped); }

static bool parked(Thread *t)
{
    if (!t->cpu) return false;
    if (t == self || t->chan) return true;
    Task *k = t->task;
    u64 tid = t->tid;
    t->suspended++;
    t = settle(k) ? k->threads : nullptr;
    while (t && t->tid != tid) t = t->next;
    if (!t) return false;
    t->suspended--;
    bool ok = t->chan;
    if (!on_hold(t)) release(k);
    return ok;
}

void hold(void)
{
    bool active = self->active;
    self->active = false;
    while (on_hold(self) && !(task->sigpend & KILL)) {
        wake_all(&task->suspends);
        sleep_on(&task->stopped, FOREVER);
    }
    self->active = active;
}

static bool send_exception(u32 exc, const u64 *code)
{
    const Handler *h = &task->exc[exc];
    Port *to = h->port;
    if (!to || to->dead || (h->behavior & 7) != 1) return false;
    bool wide = h->behavior & WIDE;
    u32 tail = wide ? 32 : 24;
    Msg *m = msg_new(24 + 4 + 24 + tail, 2);
    Port *reply = port_new(PORT_MSG, 0), *who[2] = {self->self, task->self};
    for (u32 i = 0; i < 2; i++) {
        port_ref(who[i]), who[i]->srights++;
        m->desc[i] = (Desc){.port = who[i], .carried = MOVE_SEND};
    }
    u32 body[8] = {0, 1, exc, 2, (u32)code[0], (u32)code[1]};
    if (wide) memcpy(body + 4, code, 16);
    memcpy(m->body + 28, body, tail);
    port_ref(to), to->srights++;
    port_ref(reply), port_ref(reply), reply->sorights++;
    m->remote = to, m->remote_type = MOVE_SEND;
    m->local = reply, m->local_type = MOVE_ONCE;
    m->id = wide ? 2405 : 2401;
    u32 want = m->id + 100, mask = self->sigmask;
    msg_post(to, m);
    self->sigmask = ~KILL;
    while (!reply->head && !(task->sigpend & KILL)) sleep_on(reply, FOREVER);
    self->sigmask = mask;
    bool done = reply->head && reply->head->id == want && !rd32(reply->head->body + 8);
    port_destroy(reply);
    port_unref(reply);
    return done;
}

void trap_set(u32 exc, u64 code, u64 sub, u32 sig)
{
    self->trap = exc;
    self->trap_code[0] = code;
    self->trap_code[1] = sub;
    self->trap_signal = sig;
}

void trap_raise(void)
{
    lock();
    u32 exc = self->trap;
    self->trap = 0;
    bool done = send_exception(exc, self->trap_code);
    unlock();
    if (!done) signal_fault(self->trap_signal);
}

u32 trap_stop(u32 sig)
{
    self->forward = sig;
    if (task->sigexc) {
        send_exception(5, (u64[]){0x10003, sig});
    } else {
        task->stopped = true;
        task->status = sig << 8 | 0x7F;
        if (task->parent) wake_all(&task->parent->state);
        hold();
    }
    return self->forward;
}

static bool cpu_copy(const Thread *t, u64 off, void *v, u64 n, bool write)
{
    void *at = (void *)(t->cpu + off);
    if (t->task == task) return memcpy(write ? at : v, write ? v : at, n);
    HANDLE p = OpenProcess(PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION, FALSE, t->task->winpid);
    bool done = p && (write ? WriteProcessMemory(p, at, v, n, nullptr) : ReadProcessMemory(p, at, v, n, nullptr));
    if (p) CloseHandle(p);
    return done;
}

typedef struct {
    u64 x[33];
    u32 cpsr, flags;
} Frame;

static_assert(offsetof(Cpu, pc) == 256);

static bool state_get(const Thread *t, Frame *s)
{
    u32 nzcv;
    if (!cpu_copy(t, 0, s->x, sizeof s->x, false) || !cpu_copy(t, offsetof(Cpu, nzcv), &nzcv, 4, false)) return false;
    s->cpsr = nzcv << 28;
    s->flags = NO_PTRAUTH;
    return true;
}

u32 thread_get(Call *c, Thread *t)
{
    u32 flavor = arg32(c, 0);
    if (!parked(t)) return KERN_FAILURE;
    Frame s;
    switch (flavor) {
    case STATE64: case UNIFIED:
        if (!state_get(t, &s)) return KERN_FAILURE;
        put32(c, flavor == UNIFIED ? 70 : 68);
        if (flavor == UNIFIED) put32(c, STATE64), put32(c, 68);
        put(c, &s, sizeof s);
        return 0;
    case EXCEPTION64: {
        u64 at;
        if (!cpu_copy(t, offsetof(Cpu, fault), &at, 8, false)) return KERN_FAILURE;
        put32(c, 4);
        put64(c, at);
        put64(c, 0);
        return 0;
    }
    case DEBUG64: {
        u64 w[65] = {[64] = t->step};
        put32(c, 130);
        put(c, w, sizeof w);
        return 0;
    }
    case NEON64: {
        u8 v[528] = {};
        u32 fp[2];
        if (!cpu_copy(t, offsetof(Cpu, v), v, 512, false) || !cpu_copy(t, offsetof(Cpu, fpcr), fp, 8, false)) return KERN_FAILURE;
        memcpy(v + 512, (u32[]){fp[1], fp[0]}, 8);
        put32(c, 132);
        put(c, v, sizeof v);
        return 0;
    }
    }
    tracef("thread_get_state flavor %u\n", flavor);
    return KERN_INVALID_ARGUMENT;
}

u32 thread_abort(Thread *t)
{
    if (!t->calling) return 0;
    interrupt(t);
    settle(t->task);
    return 0;
}

u32 thread_set(const Call *c, Thread *t)
{
    u32 flavor = arg32(c, 0), n = arg32(c, 4);
    const u8 *in = c->in + 8;
    if (c->end - in < (i64)n * 4) return KERN_INVALID_ARGUMENT;
    if (t == self || !parked(t)) return KERN_FAILURE;
    if (flavor == UNIFIED && n >= 70) flavor = rd32(in), n = rd32(in + 4), in += 8;
    if (flavor == STATE64 && n == 68) {
        Frame s;
        memcpy(&s, in, sizeof s);
        u32 nzcv = s.cpsr >> 28;
        if (!cpu_copy(t, 0, s.x, sizeof s.x, true) || !cpu_copy(t, offsetof(Cpu, nzcv), &nzcv, 4, true)) return KERN_FAILURE;
        if (t->calling) t->restated = true;
        return thread_abort(t);
    }
    if (flavor == NEON64 && n == 132) {
        u32 fp[2] = {rd32(in + 516), rd32(in + 512)};
        return cpu_copy(t, offsetof(Cpu, v), (void *)in, 512, true) && cpu_copy(t, offsetof(Cpu, fpcr), fp, 8, true) ? 0 : KERN_FAILURE;
    }
    if (flavor == DEBUG64 && n == 130) {
        t->step = in[512] & 1;
        return 0;
    }
    tracef("thread_set_state flavor %u (%u)\n", flavor, n);
    return KERN_INVALID_ARGUMENT;
}

u32 thread_suspend(Thread *t, bool on)
{
    if (!on && !t->suspended) return KERN_FAILURE;
    t->suspended += on ? 1 : -1;
    if (on) settle(t->task);
    else release(t->task);
    return 0;
}

u32 task_suspend(Task *t, bool on)
{
    if (!on && !t->suspends) return KERN_FAILURE;
    t->suspends += on ? 1 : -1;
    if (on) settle(t);
    else release(t);
    return 0;
}

static void drop_handler(Handler *h)
{
    if (h->port) drop_right(h->port, MOVE_SEND);
    *h = (Handler){};
}

void handlers_free(Task *t)
{
    for (u32 i = 0; i < countof(t->exc); i++) drop_handler(&t->exc[i]);
}

u32 task_handlers(Call *c, Task *t, bool get, bool set)
{
    u32 mask = arg32(c, 0), n = 0, masks[countof(t->exc)];
    Handler seen[countof(t->exc)];
    if (get) {
        for (u32 i = 1; i < countof(t->exc); i++) {
            const Handler *h = &t->exc[i];
            if (!(mask >> i & 1)) continue;
            u32 k = 0;
            while (k < n && memcmp(&seen[k], h, sizeof *h)) k++;
            if (k == n) seen[n] = *h, masks[n++] = 0;
            masks[k] |= 1u << i;
        }
        for (u32 i = 0; i < 32; i++) put_port(c, i < n ? seen[i].port : nullptr);
        put32(c, n);
        put(c, masks, n * 4);
        for (u32 i = 0; i < n; i++) put32(c, seen[i].behavior);
        for (u32 i = 0; i < n; i++) put32(c, seen[i].flavor);
    }
    if (set) {
        Port *p = c->m->ndesc ? c->m->desc[0].port : nullptr;
        for (u32 i = 1; i < countof(t->exc); i++) {
            if (!(mask >> i & 1)) continue;
            drop_handler(&t->exc[i]);
            if (p) port_ref(p), p->srights++;
            t->exc[i] = (Handler){p, arg32(c, 4), arg32(c, 8)};
        }
    }
    return 0;
}

static void untrace(Task *t)
{
    t->tracer = nullptr;
    t->sigexc = false;
    if (t->real_parent) t->parent = t->real_parent;
    t->real_parent = nullptr;
}

bool trace_over(Task *t)
{
    bool other = t->real_parent && t->real_parent != t->parent;
    untrace(t);
    if (other) {
        signal_task(t->parent, 20, nullptr);
        wake_all(&t->parent->state);
    }
    return other;
}

void tracer_gone(Task *t)
{
    for (Task *c = K->tasks; c; c = c->next) {
        if (c->real_parent == t) c->real_parent = K->init;
        if (c->tracer != t) continue;
        untrace(c);
        signal_task(c, 9, nullptr);
    }
}

Ret do_ptrace(u32 op, u32 pid, u64 at, u32 data)
{
    enum { TRACE_ME, CONTINUE = 7, END = 8, STEP = 9, ATTACH = 10, DETACH = 11, SIGEXC = 12, THUPDATE = 13, ATTACHEXC = 14, DENY = 31 };
    if (op == DENY) return ok(0);
    lock();
    Ret r = ok(0);
    Task *t = op == TRACE_ME || op == SIGEXC ? task : task_find(pid);
    if (!t || t->state != TASK_LIVE) {
        r = fail(ESRCH);
    } else if (op == TRACE_ME) {
        t->tracer = t->parent;
    } else if (op == SIGEXC) {
        t->sigexc = true;
    } else if (op == ATTACH || op == ATTACHEXC) {
        if (t->tracer || t == task) {
            r = fail(t == task ? EINVAL : EBUSY);
        } else {
            t->tracer = task;
            t->sigexc = op == ATTACHEXC;
            t->real_parent = t->parent;
            t->parent = task;
            t->stopped = false;
            signal_task(t, 17, nullptr);
            release(t);
        }
    } else if (t->tracer != task) {
        r = fail(EPERM);
    } else if (op != END && data > 31) {
        r = fail(EINVAL);
    } else if (op == THUPDATE) {
        Entry *e = entry_of(task, (u32)at);
        if (e && e->port->kind == PORT_THREAD) ((Thread *)e->port->object)->forward = data;
        else r = fail(ESRCH);
    } else {
        if (op == DETACH) untrace(t);
        for (Thread *h = t->threads; h; h = h->next) {
            h->step = op == STEP;
            if (op != END) h->forward = data;
        }
        if (op == END) signal_task(t, 9, nullptr);
        t->stopped = false;
        release(t);
    }
    unlock();
    return r;
}
