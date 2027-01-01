#include "file.h"

struct Timer {
    Timer *next;
    Port *port;
    Task *task;
    u64 at;
};

static void timer_free(Timer *m);

Port *port_new(u32 kind, u64 object)
{
    Port *p = kalloc(sizeof *p);
    p->kind = kind;
    p->object = object;
    p->refs = 1;
    p->qlimit = 5;
    return p;
}

void port_ref(Port *p) { p->refs++; }

void port_unref(Port *p)
{
    if (p->refs - 1 > 1000000 || p->refs == 0x5F00 || p->refs == 0x5EFF) {
        void *at[12];
        u32 n = RtlCaptureStackBackTrace(1, 12, at, nullptr);
        char s[200] = "";
        for (u32 i = 0; i < n; i++) sprintf(s + strlen(s), " %llx", (u64)at[i] - (u64)GetModuleHandleW(nullptr));
        tracef("PORTDROP [%u.%llu] %p refs %x kind %u call %d %llx%s\n", task->pid, self ? self->tid : 0, p, p->refs, p->kind, self ? self->number : 0, self ? self->call[0] : 0, s);
        return;
    }
    if (!--p->refs) memset((u8 *)p + 8, 0xDB, sizeof *p - 8), kfree(p, sizeof *p);
}

static u32 bucket(const Port *p) { return (u64)p >> 7 & 255; }

Entry *entry_of(Task *t, u32 name)
{
    u32 i = name >> 8;
    if (!i || i >= t->cap) return nullptr;
    Entry *e = &t->names[i];
    if (!e->port || e->gen != (u8)name) return nullptr;
    if (e->port->dead && !(e->bits & (RIGHT_RECEIVE | RIGHT_SET))) e->bits = RIGHT_DEAD;
    return e;
}

u32 name_of(const Task *t, const Entry *e) { return (u32)(e - t->names) << 8 | e->gen; }

static Entry *find_entry(Task *t, const Port *p)
{
    for (u32 i = t->hash[bucket(p)]; i; i = t->names[i].hash_next)
        if (t->names[i].port == p && !(t->names[i].bits & RIGHT_ONCE)) return &t->names[i];
    return nullptr;
}

static Entry *new_entry(Task *t, Port *p)
{
    u32 i = t->free;
    if (i) {
        t->free = t->names[i].hash_next;
    } else {
        for (i = 1; i < t->cap && t->names[i].urefs != 0; i++);
        if (i == t->cap) {
            Entry *n = kalloc(t->cap * 2 * sizeof *n);
            memcpy(n, t->names, t->cap * sizeof *n);
            for (u32 k = 1; k < t->cap; k++) {
                if (!n[k].dead_name) continue;
                Entry **r = &n[k].port->requests;
                while (*r != &t->names[k]) r = &(*r)->request_next;
                *r = &n[k];
            }
            kfree(t->names, t->cap * sizeof *n);
            t->names = n;
            t->cap *= 2;
        }
        for (u32 k = t->cap - 1; k > i; k--) {
            if (t->names[k].urefs) continue;
            t->names[k].hash_next = t->free;
            t->free = k;
        }
    }
    Entry *e = &t->names[i];
    u8 gen = e->gen + 4;
    *e = (Entry){.port = p, .gen = gen | 3, .task = t, .hash_next = t->hash[bucket(p)], .urefs = 1};
    t->hash[bucket(p)] = i;
    port_ref(p);
    return e;
}

static void cancel_request(Entry *e)
{
    if (!e->dead_name) return;
    Entry **r = &e->port->requests;
    while (*r && *r != e) r = &(*r)->request_next;
    if (*r) *r = e->request_next;
    drop_right(e->dead_name, MOVE_ONCE);
    e->dead_name = nullptr;
}

static void free_entry(Task *t, Entry *e)
{
    cancel_request(e);
    u32 i = (u32)(e - t->names), *s = &t->hash[bucket(e->port)];
    while (*s != i) s = &t->names[*s].hash_next;
    *s = e->hash_next;
    Port *p = e->port;
    e->port = nullptr;
    e->bits = e->urefs = 0;
    e->hash_next = t->free;
    t->free = i;
    port_unref(p);
}

u32 give_right(Task *t, Port *p, u32 right)
{
    if (right == RIGHT_ONCE) {
        Entry *e = new_entry(t, p);
        e->bits = RIGHT_ONCE;
        p->sorights++;
        return name_of(t, e);
    }
    Entry *e = find_entry(t, p);
    if (!e) {
        e = new_entry(t, p);
        e->bits = right;
        if (right == RIGHT_SEND) p->srights++;
    } else if (right == RIGHT_SEND && e->bits & RIGHT_SEND) {
        e->urefs++;
    } else {
        if (right == RIGHT_SEND) p->srights++, e->urefs = 1;
        e->bits |= right;
    }
    if (right & (RIGHT_RECEIVE | RIGHT_SET)) {
        p->receiver = t;
        p->name = name_of(t, e);
    }
    return name_of(t, e);
}

static void notify(Port *to, u32 id, u32 value)
{
    struct {
        u32 ndr[2], value;
    } body = {{0, 1}, value};
    Msg *m = msg_new(36, 0);
    m->remote = to;
    m->remote_type = MOVE_ONCE;
    m->id = id;
    memcpy(m->body, &body, 12);
    msg_post(to, m);
}

static void give_back(Port *p, Port *to)
{
    Msg *m = msg_new(40, 1);
    m->remote = to;
    m->remote_type = MOVE_ONCE;
    m->id = NOTE_DESTROYED;
    m->desc[0] = (Desc){.port = p, .type = DESC_PORT, .carried = MOVE_RECEIVE};
    p->receiver = nullptr;
    p->seqno = p->make_count = 0;
    msg_post(to, m);
}

static void check_senders(Port *p)
{
    if (p->srights || !p->no_senders || p->dead) return;
    Port *to = p->no_senders;
    p->no_senders = nullptr;
    notify(to, NOTE_NO_SENDERS, p->make_count);
}

void drop_right(Port *p, u8 carried)
{
    if (carried == MOVE_SEND) {
        p->srights--;
        check_senders(p);
        if (!p->srights && !p->dead && p->object && (p->kind == PORT_MEMORY || p->kind == PORT_IDENTITY || p->kind == PORT_FILE || p->kind >= PORT_IOITER)) port_destroy(p);
    } else if (carried == MOVE_ONCE) {
        p->sorights--;
        if (!p->dead && p->kind == PORT_MSG) {
            port_ref(p);
            p->sorights++;
            notify(p, NOTE_SEND_ONCE, 0);
        }
    } else if (carried == MOVE_RECEIVE) {
        port_destroy(p);
        return;
    }
    port_unref(p);
}

static void unlink_member(Link *l)
{
    Link **a = &l->port->sets, **b = &l->set->members;
    while (*a != l) a = &(*a)->port_next;
    *a = l->port_next;
    while (*b != l) b = &(*b)->set_next;
    *b = l->set_next;
    kfree(l, sizeof *l);
}

void leave_sets(Port *p)
{
    while (p->sets) unlink_member(p->sets);
}

void port_leave(Port *p, Port *set)
{
    for (Link *l = p->sets; l; l = l->port_next)
        if (l->set == set) {
            unlink_member(l);
            return;
        }
}

static void announce(Port *p)
{
    notes_fire(p->notes, 0);
    for (Link *l = p->sets; l; l = l->port_next) notes_fire(l->set->notes, 0);
    if (wake_one(p)) return;
    for (Link *l = p->sets; l; l = l->port_next)
        if (wake_one(l->set)) return;
}

void port_join(Port *p, Port *set)
{
    port_leave(p, set);
    Link *l = kalloc(sizeof *l);
    *l = (Link){p, set, p->sets, set->members};
    p->sets = set->members = l;
    if (p->head) announce(p);
}

Port *port_ready(Port *p)
{
    if (p->kind != PORT_SET) return p->head ? p : nullptr;
    for (Link *l = p->members; l; l = l->set_next)
        if (l->port->head) return l->port;
    return nullptr;
}

void msg_post(Port *p, Msg *m)
{
    if (p->dead) {
        msg_free(m);
        return;
    }
    m->next = nullptr;
    if (p->tail) p->tail->next = m;
    else p->head = m;
    p->tail = m;
    p->count++;
    announce(p);
}

void port_destroy(Port *p)
{
    if (p->destroyed) {
        Port *to = p->destroyed;
        p->destroyed = nullptr;
        leave_sets(p);
        notes_fire(p->notes, 0);
        note_detach_all(&p->notes);
        if (!to->dead) {
            give_back(p, to);
            return;
        }
        drop_right(to, MOVE_ONCE);
    }
    p->dead = true;
    p->receiver = nullptr;
    leave_sets(p);
    while (p->members) unlink_member(p->members);
    notes_fire(p->notes, 0);
    note_detach_all(&p->notes);
    while (p->head) {
        Msg *m = p->head;
        p->head = m->next;
        msg_free(m);
    }
    p->count = 0;
    wake_all(p);
    wake_all(&p->qlimit);
    if (p->kind == PORT_FILE && p->object) file_drop((File *)p->object), p->object = 0;
    if (p->kind == PORT_MEMORY && p->object) memory_free((Memory *)p->object), p->object = 0;
    if (p->kind == PORT_SURFACE && p->object) surface_unport(p), p->object = 0;
    if (p->kind == PORT_SURFACES && p->object) surface_close(p), p->object = 0;
    if (p->kind == PORT_IOITER && p->object) iterator_free(p), p->object = 0;
    if (p->kind == PORT_TIMER && p->object) timer_free((Timer *)p->object), p->object = 0;
    if (p->no_senders) {
        Port *to = p->no_senders;
        p->no_senders = nullptr;
        drop_right(to, MOVE_ONCE);
    }
    while (p->requests) {
        Entry *e = p->requests;
        p->requests = e->request_next;
        Port *to = e->dead_name;
        e->dead_name = nullptr;
        e->urefs++;
        notify(to, NOTE_DEAD_NAME, name_of(e->task, e));
    }
    port_unref(p);
}

static i32 carry(Task *t, u32 name, u32 disposition, Port **out, u8 *carried)
{
    Entry *e = entry_of(t, name);
    if (!e) return KERN_INVALID_NAME;
    Port *p = e->port;
    *out = p;
    switch (disposition) {
    case MAKE_SEND:
    case MAKE_ONCE:
        if (!(e->bits & RIGHT_RECEIVE)) return KERN_INVALID_RIGHT;
        port_ref(p);
        p->make_count++;
        if (disposition == MAKE_SEND) p->srights++;
        else p->sorights++;
        *carried = disposition == MAKE_SEND ? MOVE_SEND : MOVE_ONCE;
        return 0;
    case COPY_SEND:
        if (!(e->bits & (RIGHT_SEND | RIGHT_DEAD))) return KERN_INVALID_RIGHT;
        port_ref(p);
        p->srights++;
        *carried = MOVE_SEND;
        return 0;
    case MOVE_SEND:
    case MOVE_ONCE:
        if (e->bits & RIGHT_DEAD) {
            port_ref(p);
            if (disposition == MOVE_SEND) p->srights++;
            else p->sorights++;
            *carried = (u8)disposition;
            if (!--e->urefs) free_entry(t, e);
            return 0;
        }
        if (!(e->bits & (disposition == MOVE_SEND ? RIGHT_SEND : RIGHT_ONCE))) return KERN_INVALID_RIGHT;
        port_ref(p);
        *carried = (u8)disposition;
        if (disposition == MOVE_ONCE) {
            free_entry(t, e);
        } else if (e->urefs > 1) {
            e->urefs--;
            p->srights++;
        } else if (e->bits & RIGHT_RECEIVE) {
            e->bits &= ~RIGHT_SEND;
        } else {
            free_entry(t, e);
        }
        return 0;
    case MOVE_RECEIVE:
        if (!(e->bits & RIGHT_RECEIVE)) return KERN_INVALID_RIGHT;
        *carried = MOVE_RECEIVE;
        leave_sets(p);
        p->receiver = nullptr;
        p->seqno = p->make_count = 0;
        if (e->bits & RIGHT_SEND) e->bits = RIGHT_SEND;
        else free_entry(t, e);
        return 0;
    }
    return KERN_INVALID_VALUE;
}

i32 take_right(Task *t, u32 name, u32 disposition, Port **out, u8 *carried)
{
    i32 err = carry(t, name, disposition, out, carried);
    if (err) *out = nullptr;
    return err;
}

i32 drop_entry(Task *t, u32 name, u32 right, i32 delta)
{
    Entry *e = entry_of(t, name);
    if (!e) return KERN_INVALID_NAME;
    Port *p = e->port;
    if (right == RIGHT_RECEIVE || right == RIGHT_SET) {
        if (!(e->bits & right) || delta != -1) return KERN_INVALID_RIGHT;
        if (e->bits & RIGHT_SEND) e->bits = RIGHT_DEAD;
        else free_entry(t, e);
        port_destroy(p);
        return 0;
    }
    if (right == RIGHT_SEND && e->bits & RIGHT_DEAD && delta < 0) right = RIGHT_DEAD;
    if (!(e->bits & right)) return KERN_INVALID_RIGHT;
    if (right == RIGHT_ONCE) {
        if (delta != -1) return delta ? KERN_INVALID_VALUE : 0;
        port_ref(p);
        free_entry(t, e);
        drop_right(p, MOVE_ONCE);
        return 0;
    }
    if (delta < 0 && (u32)-delta > e->urefs) return KERN_INVALID_VALUE;
    e->urefs += delta;
    if (e->urefs) return 0;
    if (right == RIGHT_DEAD) {
        e->urefs = 1;
        free_entry(t, e);
        return 0;
    }
    port_ref(p);
    if (e->bits & RIGHT_RECEIVE) e->bits &= ~RIGHT_SEND, e->urefs = 1;
    else free_entry(t, e);
    drop_right(p, MOVE_SEND);
    return 0;
}

void send_possible(Port *p)
{
    for (Entry **r = &p->requests, *e; (e = *r);) {
        if (!e->armed) {
            r = &e->request_next;
            continue;
        }
        *r = e->request_next;
        Port *to = e->dead_name;
        e->dead_name = nullptr;
        notify(to, NOTE_SEND_POSSIBLE, name_of(e->task, e));
    }
}

static i32 request_dead_name(Task *t, u32 name, u32 id, bool now, Port *to, Port **previous)
{
    Entry *e = entry_of(t, name);
    if (!e) return KERN_INVALID_NAME;
    *previous = e->dead_name;
    if (e->dead_name) {
        Entry **r = &e->port->requests;
        while (*r != e) r = &(*r)->request_next;
        *r = e->request_next;
    }
    e->dead_name = to;
    if (!to) return 0;
    if (e->bits & RIGHT_DEAD) {
        e->dead_name = nullptr;
        e->urefs++;
        notify(to, NOTE_DEAD_NAME, name);
        return 0;
    }
    e->possible = id == NOTE_SEND_POSSIBLE;
    e->armed = e->possible && now;
    e->request_next = e->port->requests;
    e->port->requests = e;
    if (e->armed && e->port->count < e->port->qlimit) send_possible(e->port);
    return 0;
}

i32 request_notice(Task *t, u32 name, u32 id, u32 sync, Port *to, Port **previous)
{
    if (id == NOTE_DEAD_NAME || id == NOTE_SEND_POSSIBLE) return request_dead_name(t, name, id, sync, to, previous);
    Entry *e = entry_of(t, name);
    if (!e) return KERN_INVALID_NAME;
    if (!(e->bits & RIGHT_RECEIVE)) return KERN_INVALID_RIGHT;
    Port *p = e->port, **slot = id == NOTE_NO_SENDERS ? &p->no_senders : id == NOTE_DESTROYED ? &p->destroyed : nullptr;
    if (!slot) return KERN_INVALID_VALUE;
    *previous = *slot;
    *slot = to;
    if (id == NOTE_NO_SENDERS && sync <= p->make_count) check_senders(p);
    return 0;
}

u32 give_carried(Task *t, Port *p, u8 carried)
{
    if (!p) return 0;
    u32 name = give_right(t, p, carried == MOVE_SEND ? RIGHT_SEND : carried == MOVE_ONCE ? RIGHT_ONCE : RIGHT_RECEIVE);
    if (carried == MOVE_RECEIVE) return name;
    if (carried == MOVE_SEND) p->srights--;
    else p->sorights--;
    port_unref(p);
    return name;
}

void names_free(Task *t)
{
    for (u32 i = 1; i < t->cap; i++) {
        Entry *e = &t->names[i];
        if (!e->port) continue;
        u32 name = name_of(t, e), bits = e->bits;
        if (bits & RIGHT_ONCE) drop_entry(t, name, RIGHT_ONCE, -1);
        else if (bits & RIGHT_DEAD) drop_entry(t, name, RIGHT_DEAD, -(i32)e->urefs);
        else {
            if (bits & RIGHT_SEND) drop_entry(t, name, RIGHT_SEND, -(i32)e->urefs);
            if (bits & (RIGHT_RECEIVE | RIGHT_SET)) drop_entry(t, name, bits & (RIGHT_RECEIVE | RIGHT_SET), -1);
        }
    }
    kfree(t->names, t->cap * sizeof *t->names);
    t->names = nullptr;
    t->cap = 0;
}

Port *timer_new(Task *t)
{
    Timer *m = kalloc(sizeof *m);
    m->port = port_new(PORT_TIMER, (u64)m);
    m->at = FOREVER;
    m->task = t;
    m->next = t->timers;
    t->timers = m;
    return m->port;
}

static void timer_free(Timer *m)
{
    Timer **p = &m->task->timers;
    while (*p != m) p = &(*p)->next;
    *p = m->next;
    kfree(m, sizeof *m);
}

u64 timer_arm(Port *p, u64 at)
{
    Timer *m = (Timer *)p->object;
    u64 old = m->at;
    m->at = at;
    if (at != FOREVER) wake_all(&m->task->control);
    return old == FOREVER ? 0 : old;
}

u64 port_timers(Task *t)
{
    u64 next = FOREVER, now = mach_time();
    for (Timer *m = t->timers; m; m = m->next) {
        if (m->at <= now) {
            m->at = FOREVER;
            if (!m->port->head) {
                Msg *tick = msg_new(48, 0);
                tick->remote = m->port;
                tick->remote_type = MOVE_SEND;
                port_ref(m->port);
                m->port->srights++;
                msg_post(m->port, tick);
            }
        }
        next = min(next, m->at);
    }
    return next;
}
