#include "file.h"

enum {
    READ = -1, WRITE = -2, VNODE = -4, PROCS = -5, SIGNAL = -6, TIMER = -7, MACHPORT = -8, USER = -10, SOCKET = -13, EXCEPT = -15, WORKLOOP = -17,
    ADD = 1, REMOVE = 2, ENABLE = 4, DISABLE = 8, ONESHOT = 0x10, CLEAR = 0x20, RECEIPT = 0x40, DISPATCH = 0x80, SPECIFIC = 0x100, VANISHED = 0x200,
    FAILED = 0x4000, END = 0x8000,
    IMMEDIATE = 1, ERROR_EVENTS = 2, STACK_DATA = 8, WORKQ = 0x20, LOOP = 0x400, MUST_EXIST = 0x20000, MUST_NOT_EXIST = 0x40000,
    WL_REQUEST = 1, WL_WAIT = 4, WL_WAKE = 8, WL_IPC = 0x80000000, WL_COMMANDS = 0x8000000F, WL_END = 0x20, WL_DISCOVER = 0x80, WL_IGNORE = 0x100,
};

typedef struct {
    u64 ident;
    i16 filter;
    u16 flags;
    i32 qos;
    u64 udata;
    u32 fflags, xflags;
    i64 data;
    u64 ext[4];
} Event;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

void poll_wake(void)
{
    if (K->polls) wake_all(&K->polls);
}

static void activate(Note *n)
{
    Kq *q = n->kq;
    n->active = true;
    if (n->queued || n->off) return;
    n->queued = true;
    n->active_next = nullptr;
    if (q->tail) q->tail->active_next = n;
    else q->head = n;
    q->tail = n;
    if (q->kind == KQ_FILE) {
        wake_all(q);
        notes_fire(q->watchers, 0);
        poll_wake();
    } else {
        pool_kick(q->task);
    }
}

void notes_fire(Note *list, u32 hint)
{
    if (hint == ~0u) {
        activate(list);
        return;
    }
    for (Note *n = list, *next; n; n = next) {
        next = n->peer;
        if (n->filter == PROCS || n->filter == VNODE) {
            u32 hits = hint & (n->fflags | (n->fflags & 0x84000000 ? hint & NOTE_EXIT : 0));
            if (!hits) continue;
            n->hits |= hits;
        } else if (n->filter == SIGNAL) {
            n->data++;
        }
        activate(n);
    }
}

static Note **file_notes(const File *f)
{
    return f->kind == F_KQUEUE ? &((Kq *)f->obj)->watchers : f->obj ? &((Sock *)f->obj)->notes : nullptr;
}

static Note **home(Note *n)
{
    if (!n->obj) return nullptr;
    switch (n->filter) {
    case READ: case WRITE: case EXCEPT: case SOCKET: return file_notes(n->obj);
    case MACHPORT: return &((Port *)n->obj)->notes;
    case PROCS: case SIGNAL: return &((Task *)n->obj)->notes;
    }
    return nullptr;
}

static void detach(Note *n)
{
    Note **p = home(n);
    while (p && *p && *p != n) p = &(*p)->peer;
    if (p && *p) *p = n->peer;
    if (n->filter == MACHPORT && n->obj) port_unref(n->obj);
    n->obj = nullptr;
}

void note_detach_all(Note **list)
{
    while (*list) {
        Note *n = *list;
        *list = n->peer;
        if (n->filter == MACHPORT) port_unref(n->obj);
        n->obj = nullptr;
        n->flags |= END;
        activate(n);
    }
}

static void unqueue(Note *n)
{
    if (!n->queued) return;
    Note **p = &n->kq->head, *prev = nullptr;
    while (*p != n) prev = *p, p = &(*p)->active_next;
    *p = n->active_next;
    if (n->kq->tail == n) n->kq->tail = prev;
    n->queued = false;
}

static void drop_note(Note *n)
{
    unqueue(n);
    detach(n);
    if (n->filter == TIMER) n->kq->ntimers--;
    Note **p = &n->kq->notes;
    while (*p != n) p = &(*p)->next;
    *p = n->next;
    kfree(n, sizeof *n);
}

void notes_forget(File *f, i32 fd)
{
    Note **list = file_notes(f);
    for (Note *n = list ? *list : nullptr, *next; n; n = next) {
        next = n->peer;
        if (n->obj == f && (fd < 0 || (i32)n->ident == fd)) drop_note(n);
    }
}

void kq_close(Kq *q)
{
    if (--q->refs) return;
    while (q->notes) drop_note(q->notes);
    kfree(q, sizeof *q);
}

static Kq *kq_new(u32 kind)
{
    Kq *q = kalloc(sizeof *q);
    q->kind = kind;
    q->refs = 1;
    q->task = task;
    return q;
}

bool file_ready(File *f, bool write, i64 *data, bool *eof)
{
    *eof = false;
    *data = 0;
    if (f->kind == F_KQUEUE) {
        for (Note *n = ((Kq *)f->obj)->head; n; n = n->active_next) ++*data;
        return !write && *data;
    }
    if (f->kind == F_FILE) {
        i64 pos = 0;
        LARGE_INTEGER size = {};
        if (!write && SetFilePointerEx(f->h, (LARGE_INTEGER){}, (LARGE_INTEGER *)&pos, FILE_CURRENT) && GetFileSizeEx(f->h, &size)) *data = size.QuadPart - pos;
        return true;
    }
    if (!f->obj) return true;
    Sock *s = f->obj;
    u64 space = sock_space(s, eof);
    if (write) {
        *data = (i64)space;
        *eof = s->shut_write || (s->type != SOCK_DGRAM && !s->listening && (!s->peer || s->peer->closed));
        return space || *eof;
    }
    *data = s->listening ? s->npending : s->queued;
    if (s->listening || s->type == SOCK_DGRAM) *eof = false;
    return *data || *eof;
}

static u64 timer_ns(const Note *n, i64 data)
{
    u64 v = data < 0 ? 0 : (u64)data;
    if (n->fflags & 1) return v * 1000000000;
    if (n->fflags & 2) return v * 1000;
    if (n->fflags & 0x100) return ticks_ns(v);
    if (n->fflags & 4) return v;
    return v * 1000000;
}

static void arm(Note *n, i64 data)
{
    u64 ns = timer_ns(n, data), now = mach_time();
    if (n->fflags & 8) {
        if (!(n->fflags & 0x100)) {
            FILETIME ft;
            GetSystemTimePreciseAsFileTime(&ft);
            u64 wall = ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) * 100 - 11644473600000000000ull;
            ns = ns > wall ? now + ns - wall : now;
        }
        n->deadline = ns;
        n->period = 0;
    } else {
        n->deadline = now + ns;
        n->period = n->flags & ONESHOT ? 0 : max(ns, 1ull);
    }
    n->data = 0;
    if (n->kq->kind != KQ_FILE) wake_all(&n->kq->task->control);
}

static i32 attach(Note *n, const Event *e)
{
    Note **list = nullptr;
    switch (n->filter) {
    case READ: case WRITE: case EXCEPT: case SOCKET: {
        i32 fd = (i32)n->ident;
        File *f = fd >= 0 && fd < task->nfds ? task->fds[fd].f : nullptr;
        if (!f) return EBADF;
        n->obj = f;
        if (!home(n)) {
            n->obj = f;
            activate(n);
            return 0;
        }
        i64 data;
        bool eof;
        if (n->filter == SOCKET ? f->kind == F_SOCKET && sock_state(f->obj) & n->fflags : n->filter != EXCEPT && file_ready(f, n->filter == WRITE, &data, &eof)) activate(n);
        break;
    }
    case MACHPORT: {
        Entry *p = entry_of(task, (u32)n->ident);
        if (!p) return ENOENT;
        if (!(p->bits & (RIGHT_RECEIVE | RIGHT_SET))) return p->bits & RIGHT_DEAD ? ENOENT : ENOTSUP;
        n->obj = p->port;
        port_ref(p->port);
        if (port_ready(p->port)) activate(n);
        break;
    }
    case PROCS: {
        Task *t = task_find((u32)n->ident);
        if (!t || t->state == TASK_GONE) return ESRCH;
        n->obj = t;
        if (t->state == TASK_ZOMBIE) {
            n->hits = NOTE_EXIT;
            activate(n);
        }
        break;
    }
    case SIGNAL: n->obj = task; break;
    case TIMER:
        n->kq->ntimers++;
        arm(n, e->data);
        return 0;
    case USER: return 0;
    case VNODE: case -9: case -12: case -14: return 0;
    default: return EINVAL;
    }
    list = home(n);
    n->peer = *list;
    *list = n;
    return 0;
}

static u32 qos_of(u32 pri)
{
    u32 bits = pri >> 8 & 0x3F;
    return bits ? 32 - _lzcnt_u32(bits) : 0;
}

static i32 loop_state(Kq *q, Event *e)
{
    if (e->fflags & WL_END && q->owner == self) q->owner = nullptr;
    u64 *at = (u64 *)e->ext[1];
    if (!at || !(e->fflags & (WL_REQUEST | WL_WAIT | WL_WAKE | 0x10 | WL_END | WL_DISCOVER | WL_IPC))) return 0;
    u64 v = *at;
    bool stale = (v & e->ext[2]) != (e->ext[3] & e->ext[2]);
    e->ext[3] = v;
    if (stale) return ESTALE;
    if (e->fflags & WL_DISCOVER) {
        Entry *t = (u32)v & ~3u ? entry_of(task, (u32)v | 3) : nullptr;
        Thread *owner = t && t->port->kind == PORT_THREAD ? (Thread *)t->port->object : nullptr;
        q->owner = owner == q->servicer ? nullptr : owner;
    }
    return 0;
}

static i32 loop_note(Kq *q, Note *n, Event *e, bool attaching)
{
    u32 cmd = e->fflags & WL_COMMANDS;
    i32 err = loop_state(q, e);
    if (err) return err;
    if (cmd == WL_REQUEST) {
        if (e->flags & REMOVE) return 0;
        q->qos = max(qos_of((u32)e->qos), 1u);
        q->overcommit = (u32)e->qos >> 31;
        q->requested = true;
        if (attaching || !n->queued) activate(n);
    } else if (cmd == WL_WAKE && !(e->flags & REMOVE)) {
        for (Note *w = q->notes; w; w = w->next)
            if (w->filter == WORKLOOP && w->ident == e->ident) {
                w->fflags |= WL_WAKE;
                wake_all(w);
            }
    }
    return 0;
}

static Note *find_note(Kq *q, const Event *e)
{
    for (Note *n = q->notes; n; n = n->next)
        if (n->ident == e->ident && n->filter == e->filter && (!(e->flags & SPECIFIC || n->flags & SPECIFIC) || n->udata == e->udata)) return n;
    return nullptr;
}

static i32 loop_wait(Kq *q, Event *e)
{
    for (;;) {
        Note *n = find_note(q, e);
        if (!n || n->fflags & WL_WAKE) return 0;
        i32 r = sleep_on(n, FOREVER);
        if (r) return r;
    }
}

static bool held(const Note *n) { return (n->flags & (DISPATCH | SPECIFIC)) == (DISPATCH | SPECIFIC); }

static i32 change(Kq *q, Event *e, bool *skip)
{
    Note *n = find_note(q, e);
    i32 err = 0;
    *skip = false;
    if (!n && !(e->flags & ADD)) {
        if (e->filter == WORKLOOP) {
            err = loop_state(q, e);
            if (e->fflags & WL_IGNORE && err == ESTALE) return 0;
        }
        return err ? err : ENOENT;
    }
    if (!n) {
        n = kalloc(sizeof *n);
        n->kq = q;
        n->ident = e->ident;
        n->filter = e->filter;
        n->flags = e->flags & (ONESHOT | CLEAR | DISPATCH | SPECIFIC | VANISHED);
        if (e->filter == TIMER || e->filter == SIGNAL || e->filter == PROCS) n->flags |= CLEAR;
        n->udata = e->udata;
        n->fflags = e->fflags;
        n->xflags = e->xflags;
        n->qos = e->qos;
        n->data = n->saved = e->data;
        n->off = e->flags & DISABLE;
        memcpy(n->ext, e->ext, sizeof n->ext);
        n->next = q->notes;
        q->notes = n;
        if (e->filter == WORKLOOP) err = loop_note(q, n, e, true);
        else if (e->filter == USER) n->fflags &= 0xFFFFFF, n->active = false;
        else err = attach(n, e);
        if (err) {
            if (e->filter == TIMER) q->ntimers++;
            drop_note(n);
            if (err == ESTALE && e->fflags & WL_IGNORE) *skip = true, err = 0;
            return err;
        }
        if (e->filter == USER && e->fflags & 0x1000000) activate(n);
        return 0;
    }
    if (e->flags & REMOVE) {
        if (held(n) && n->off && !(e->flags & ENABLE)) {
            n->doomed = true;
            return EINPROGRESS;
        }
        if (e->filter == WORKLOOP) {
            err = loop_note(q, n, e, false);
            if (err) return e->fflags & WL_IGNORE && err == ESTALE ? 0 : err;
            if ((n->fflags & WL_COMMANDS) == WL_REQUEST) q->requested = false;
            if ((e->fflags & WL_COMMANDS) == WL_WAKE) wake_all(n);
        }
        drop_note(n);
        return 0;
    }
    if (e->filter == WORKLOOP) {
        err = loop_note(q, n, e, false);
        if (err) return e->fflags & WL_IGNORE && err == ESTALE ? 0 : err;
    }
    bool enabling = e->flags & ENABLE && n->off;
    if (e->flags & DISABLE) {
        unqueue(n);
        n->off = true;
    }
    if (e->flags & (ADD | ENABLE) && e->filter != WORKLOOP) {
        if (!(e->flags & SPECIFIC)) n->udata = e->udata;
        n->qos = e->qos;
        if (e->filter == MACHPORT || e->flags & ADD) n->fflags = e->filter == USER ? n->fflags : e->fflags;
        memcpy(n->ext, e->ext, sizeof n->ext);
        n->saved = e->data;
        if (e->filter == TIMER && e->flags & ADD) {
            unqueue(n);
            n->active = false;
            arm(n, e->data);
        }
    }
    if (e->filter == WORKLOOP) n->udata = e->udata, n->qos = e->qos, memcpy(n->ext, e->ext, sizeof n->ext);
    if (e->filter == USER) {
        u32 op = e->fflags & 0xC0000000, v = e->fflags & 0xFFFFFF;
        if (op == 0x40000000) n->fflags &= v;
        else if (op == 0x80000000) n->fflags |= v;
        else if (op == 0xC0000000) n->fflags = v;
        if (e->fflags & 0x1000000) activate(n);
    }
    if (enabling) {
        n->off = false;
        if (n->active || n->doomed || n->filter == READ || n->filter == WRITE || n->filter == SOCKET || (n->filter == MACHPORT && n->obj && port_ready(n->obj))) activate(n);
    }
    return 0;
}

typedef struct {
    u64 low, top;
    bool stack;
} Space;

static bool take_port(Note *n, Event *e, Space *sp)
{
    Port *on = n->obj, *p = on ? port_ready(on) : nullptr;
    e->fflags = 0;
    if (!on) {
        e->flags |= n->flags & VANISHED ? VANISHED | ONESHOT : END;
        return true;
    }
    if (!p) return false;
    u32 opts = n->fflags & (2 | 4 | 8 | 0xFF000000);
    if (!(opts & 2)) {
        e->data = p->name;
        return true;
    }
    MsgArgs a = {.opts = opts, .rcv = n->ext[0], .rcv_size = (u32)n->ext[1]};
    u32 aux = 0, size = msg_bytes(p, opts), extra = p->head->aux_size;
    bool carve = !a.rcv_size;
    if (carve) {
        u32 need = (size + extra + 15) & ~15u;
        if (need > sp->top - sp->low) {
            e->fflags = 0x10004004;
            e->data = p->name;
            e->ext[1] = size;
            return true;
        }
        if (sp->stack) a.rcv = sp->top -= need;
        else a.rcv = sp->low, sp->low += need;
        a.rcv_size = size;
        a.opts |= 12;
    }
    if (a.rcv_size >= size + extra || carve) a.aux_rcv = a.rcv + size, a.aux_cap = extra;
    e->fflags = msg_take(&a, p, &aux);
    e->ext[0] = a.rcv;
    e->ext[1] = size;
    e->ext[3] = aux;
    e->data = 0;
    if (!e->fflags) e->ext[2] = (u32)n->qos;
    return true;
}

static bool collect(Note *n, Event *e, Space *sp)
{
    *e = (Event){n->ident, n->filter, n->flags & ~(u16)(ADD | REMOVE | ENABLE | DISABLE | VANISHED), n->qos, n->udata, n->fflags, n->xflags, 0};
    memcpy(e->ext, n->ext, sizeof e->ext);
    if (n->doomed) {
        e->flags |= REMOVE | ONESHOT;
        e->fflags = 0;
        return true;
    }
    bool eof = false;
    switch (n->filter) {
    case READ: case WRITE: {
        if (!n->obj) {
            e->flags |= END;
            return true;
        }
        if (!file_ready(n->obj, n->filter == WRITE, &e->data, &eof)) return false;
        if (eof) e->flags |= END;
        e->fflags = 0;
        return true;
    }
    case SOCKET: {
        if (!n->obj) return false;
        const Sock *s = ((File *)n->obj)->obj;
        e->fflags = sock_state(s) & n->fflags & ~(u32)n->saved;
        if (!e->fflags) return false;
        n->saved |= e->fflags;
        e->data = s->error ? s->error : s->ready && !s->shut_write ? 1 : 2;
        if (s->error) e->flags |= END;
        return true;
    }
    case MACHPORT: return take_port(n, e, sp);
    case PROCS:
        if (!n->hits) return false;
        e->fflags = n->hits;
        if (n->hits & NOTE_EXIT) {
            e->flags |= END | ONESHOT;
            Task *t = task_find((u32)n->ident);
            if (t && n->fflags & 0x04000000) e->data = t->status, e->fflags |= 0x04000000;
        }
        n->hits = 0;
        return true;
    case VNODE:
        if (!n->hits) return false;
        e->fflags = n->hits;
        n->hits = 0;
        return true;
    case SIGNAL: case TIMER:
        if (!n->data) return false;
        e->data = n->data;
        n->data = 0;
        return true;
    case USER:
        e->data = n->saved;
        return n->active;
    case WORKLOOP: return n->active;
    }
    return n->active;
}

static void put_event(u64 out, u32 i, u32 size, const Event *e)
{
    u8 *p = (u8 *)out + (u64)i * size;
    if (size == 72) memcpy(p, e, 72);
    else if (size == 48) {
        u64 v[6] = {e->ident, (u16)e->filter | (u64)e->flags << 16 | (u64)e->fflags << 32, (u64)e->data, e->udata, e->ext[0], e->ext[1]};
        memcpy(p, v, 48);
    } else {
        u64 v[4] = {e->ident, (u16)e->filter | (u64)e->flags << 16 | (u64)e->fflags << 32, (u64)e->data, e->udata};
        memcpy(p, v, 32);
    }
}

static Event get_event(u64 in, u32 i, u32 size)
{
    Event e = {};
    const u8 *p = (const u8 *)in + (u64)i * size;
    if (size == 72) {
        memcpy(&e, p, 72);
        return e;
    }
    e.ident = rd64(p);
    e.filter = (i16)rd32(p + 8);
    e.flags = (u16)(rd32(p + 8) >> 16);
    e.fflags = rd32(p + 12);
    e.data = (i64)rd64(p + 16);
    e.udata = rd64(p + 24);
    if (size == 48) memcpy(e.ext, p + 32, 16);
    return e;
}

static u32 scan(Kq *q, u64 out, u32 max, u32 size, Space *sp, u32 bucket)
{
    u32 got = 0;
    Note *stop = nullptr;
    while (got < max) {
        Note *n = q->head;
        while (bucket && n && !(n->qos & 0x02000000) != (bucket == 2)) n = n->active_next;
        if (!n || n == stop) break;
        unqueue(n);
        Event e;
        if (!collect(n, &e, sp)) {
            n->active = false;
            continue;
        }
        put_event(out, got++, size, &e);
        if (e.flags & ONESHOT) {
            if (held(n) && !n->doomed) n->off = n->doomed = true, n->active = false;
            else drop_note(n);
            continue;
        }
        if (n->flags & (DISPATCH | CLEAR) || n->filter == USER) n->active = n->filter == USER && !(n->flags & CLEAR);
        if (n->flags & DISPATCH) {
            n->off = true;
            continue;
        }
        if (n->flags & CLEAR || n->filter == WORKLOOP) {
            n->active = false;
            if (n->filter == MACHPORT && n->obj && port_ready(n->obj)) activate(n);
            continue;
        }
        activate(n);
        if (!stop) stop = n;
    }
    return got;
}

static u64 run_timers(Kq *q)
{
    u64 next = FOREVER, now = mach_time();
    if (!q->ntimers) return next;
    for (Note *n = q->notes; n; n = n->next) {
        if (n->filter != TIMER || !n->deadline) continue;
        if (n->deadline <= now) {
            n->data += n->period ? (i64)((now - n->deadline) / n->period + 1) : 1;
            n->deadline = n->period ? n->deadline + n->period * ((now - n->deadline) / n->period + 1) : 0;
            activate(n);
        }
        if (n->deadline && n->deadline < next) next = n->deadline;
    }
    return next;
}

u64 pool_timers(Task *t)
{
    u64 next = port_timers(t);
    if (t->pool.kq) next = min(next, run_timers(t->pool.kq));
    for (Kq *q = t->pool.loops; q; q = q->next) next = min(next, run_timers(q));
    return next;
}

u32 pool_events(Kq *q, u64 list, u32 room, u64 *top, u32 bucket)
{
    Space sp = {*top - 32768, *top, true};
    u32 n = scan(q, list, room, 72, &sp, bucket);
    *top = sp.top;
    return n;
}

static i32 apply(Kq *q, u64 in, u32 n, u32 size, u64 out, u32 nout, u32 flags, u32 *produced)
{
    for (u32 i = 0; i < n; i++) {
        Event e = get_event(in, i, size);
        bool skip;
        i32 err = change(q, &e, &skip);
        if (!err && !skip && e.filter == WORKLOOP && (e.fflags & WL_COMMANDS) == WL_WAIT && e.flags & ADD) {
            err = loop_wait(q, &e);
            if (err == EINTR) return err;
        }
        if (trace && size == 72) tracef("  event %lld id %llx flags %x fflags %x data %llx udata %llx -> %d\n", (i64)e.filter, e.ident, e.flags, e.fflags, e.data, e.udata, err);
        if (!err && !(e.flags & RECEIPT)) continue;
        if (*produced >= nout) {
            if (err && !(flags & ERROR_EVENTS)) return err;
            continue;
        }
        e.flags |= FAILED;
        e.data = err;
        put_event(out, (*produced)++, size, &e);
    }
    return 0;
}

Ret kq_change(Kq *q, const u64 *changes, u32 n, u32 size, u64 out, u32 nout, u32 *errors)
{
    i32 err = apply(q, (u64)changes, n, size, out, nout, 0, errors);
    return err ? fail(err) : ok(0);
}

static Ret kevent(Kq *q, const u64 *a, u32 size, u64 deadline, u32 flags, Space *sp)
{
    u32 produced = 0;
    u64 in = a[0], out = a[2];
    u32 nin = (u32)a[1], nout = (u32)a[3];
    vm_touch((void *)out, (u64)nout * size);
    lock();
    i32 err = apply(q, in, nin, size, out, nout, flags, &produced);
    if (!err && !produced && nout && !(flags & ERROR_EVENTS)) {
        for (;;) {
            u64 next = run_timers(q);
            produced = scan(q, out, nout, size, sp, 0);
            if (produced || (deadline != FOREVER && mach_time() >= deadline)) break;
            err = sleep_on(q, min(next, deadline));
            if (err == EINTR) break;
            err = 0;
        }
    }
    unlock();
    return err ? fail(err) : ok(produced);
}

static Kq *loop_named(u64 id, u32 flags, i32 *err)
{
    Kq *q = task->pool.loops;
    while (q && q->id != id) q = q->next;
    if (q && flags & MUST_NOT_EXIST) *err = EEXIST;
    if (!q && flags & MUST_EXIST) *err = ENOENT;
    if (*err || q) return q;
    q = kq_new(KQ_LOOP);
    q->id = id;
    q->next = task->pool.loops;
    return task->pool.loops = q;
}

static Ret kevent_qos(u32 n, const u64 *a)
{
    u32 flags = (u32)a[7];
    bool pooled = n == 375 ? true : flags & WORKQ;
    i32 err = 0;
    Kq *q;
    lock();
    if (n == 375) q = loop_named(a[0], flags, &err);
    else if (pooled) {
        if (!task->pool.kq) task->pool.kq = kq_new(KQ_POOL);
        q = task->pool.kq;
    } else q = nullptr;
    unlock();
    if (err) return fail(err);
    if (!q) {
        File *f = file_get((i32)a[0]);
        if (!f || f->kind != F_KQUEUE) return fail(EBADF);
        q = f->obj;
    }
    Space sp = {};
    u64 *avail = (u64 *)a[6];
    if (a[5]) {
        sp = (Space){a[5], a[5] + (avail ? *avail : 0), flags & STACK_DATA};
        vm_touch((void *)a[5], avail ? *avail : 0);
    }
    Ret r = kevent(q, a + 1, 72, flags & IMMEDIATE || pooled ? 0 : FOREVER, flags, &sp);
    if (avail) *avail = sp.top - sp.low;
    lock();
    pool_kick(task);
    unlock();
    return r;
}

static Ret do_poll(u64 at, u32 n, i64 ms)
{
    struct {
        i32 fd;
        i16 events, revents;
    } *p = (void *)at;
    u64 deadline = ms < 0 ? FOREVER : mach_time() + (u64)ms * 1000000;
    File **f = calloc(n + 1, sizeof *f);
    for (u32 i = 0; i < n; i++) {
        f[i] = nullptr;
        if (p[i].fd >= 0 && n <= 12) f[i] = file_get(p[i].fd);
        else if (p[i].fd >= 0 && p[i].fd < task->nfds) f[i] = task->fds[p[i].fd].f;
    }
    u32 hits = 0;
    i32 err = 0;
    lock();
    K->polls++;
    while (!hits && !err) {
        for (u32 i = 0; i < n; i++) {
            i64 data;
            bool eof;
            u32 r = 0;
            if (p[i].fd < 0) continue;
            if (!f[i]) r = 0x20;
            else {
                if (p[i].events & 0x41 && file_ready(f[i], false, &data, &eof)) r |= p[i].events & 0x41;
                if (f[i]->obj && f[i]->kind != F_KQUEUE && (sock_space(f[i]->obj, &eof), eof) && !((Sock *)f[i]->obj)->listening) r |= 0x10;
                if (p[i].events & 0x104 && !(r & 0x10) && file_ready(f[i], true, &data, &eof)) r |= p[i].events & 0x104;
            }
            p[i].revents = (i16)r;
            hits += r != 0;
        }
        if (hits || !ms) break;
        err = sleep_on(&K->polls, deadline);
    }
    K->polls--;
    unlock();
    free(f);
    return err == EINTR ? fail(EINTR) : ok(hits);
}

static Ret do_select(u32 n, u64 r, u64 w, u64 x, i64 ms)
{
    struct {
        i32 fd;
        i16 events, revents;
    } *p = calloc(n + 1, 8);
    u32 k = 0, hits = 0, words = (n + 31) / 32;
    u32 *rs = (u32 *)r, *ws = (u32 *)w, *xs = (u32 *)x;
    for (u32 i = 0; i < n; i++) {
        i16 e = (i16)((rs && rs[i / 32] >> i % 32 & 1 ? 1 : 0) | (ws && ws[i / 32] >> i % 32 & 1 ? 4 : 0));
        if (e) p[k].fd = (i32)i, p[k++].events = e;
    }
    Ret o = do_poll((u64)p, k, ms);
    if (rs) memset(rs, 0, words * 4ull);
    if (ws) memset(ws, 0, words * 4ull);
    if (xs) memset(xs, 0, words * 4ull);
    for (u32 i = 0; i < k && !o.err; i++) {
        i32 fd = p[i].fd;
        if (p[i].revents & 0x20) o = fail(EBADF);
        else if (p[i].events & 1 && p[i].revents & 0x11) rs[fd / 32] |= 1u << fd % 32, hits++;
        if (p[i].events & 4 && p[i].revents & 0x14) ws[fd / 32] |= 1u << fd % 32, hits++;
    }
    free(p);
    return o.err ? o : ok(hits);
}

Ret event_call(Cpu *c, u32 n, const u64 *a, bool *known)
{
    (void)c;
    switch (n) {
    case 362: {
        lock();
        Kq *q = kq_new(KQ_FILE);
        unlock();
        i32 fd = fd_add(file_new(nullptr, F_KQUEUE, 2, "", q), false, 0);
        return fd < 0 ? fail(EMFILE) : ok((u64)fd);
    }
    case 363: case 369: {
        File *f = file_get((i32)a[0]);
        if (!f || f->kind != F_KQUEUE) return fail(EBADF);
        const i64 *ts = (const i64 *)a[n == 363 ? 5 : 6];
        u64 deadline = ts ? mach_time() + (u64)ts[0] * 1000000000 + (u64)ts[1] : FOREVER;
        if (n == 369 && a[5] & IMMEDIATE) deadline = 0;
        return kevent(f->obj, a + 1, n == 363 ? 32 : 48, ts && !ts[0] && !ts[1] ? 0 : deadline, 0, &(Space){});
    }
    case 374: case 375: return kevent_qos(n, a);
    case 230: case 417: return do_poll(a[0], (u32)a[1], (i32)a[2]);
    case 93: case 407: {
        const i64 *tv = (const i64 *)a[4];
        return do_select((u32)a[0], a[1], a[2], a[3], tv ? tv[0] * 1000 + ((i32)tv[1] + 999) / 1000 : -1);
    }
    case 394: case 395: {
        const i64 *ts = (const i64 *)a[4];
        return do_select((u32)a[0], a[1], a[2], a[3], ts ? ts[0] * 1000 + (ts[1] + 999999) / 1000000 : -1);
    }
    }
    *known = false;
    return fail(ENOSYS);
}
