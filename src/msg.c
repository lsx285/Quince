#include "kern.h"
#include "errno.h"

enum {
    SEND = 1, RCV = 2, RCV_LARGE = 4, RCV_LARGE_IDENTITY = 8, SEND_TIMEOUT = 0x10, SEND_NOTIFY = 0x80, RCV_TIMEOUT = 0x100,
    SEND_INVALID_DATA = 0x10000002, SEND_TIMED_OUT = 0x10000004, SEND_INTERRUPTED = 0x10000007, SEND_MSG_TOO_SMALL, SEND_INVALID_REPLY, SEND_INVALID_RIGHT,
    SEND_INVALID_MEMORY = 0x1000000C, SEND_INVALID_TYPE = 0x1000000F,
    RCV_INVALID_NAME = 0x10004002, RCV_TIMED_OUT, RCV_TOO_LARGE, RCV_PORT_DIED = 0x10004009, RCV_INTERRUPTED = 0x10004005,
    COMPLEX = 0x80000000, HEADER = 24, PRESENT = 11, REPLY_WAIT = 2000,
};
#define MSG_VECTOR (1ull << 32)

Msg *msg_new(u32 size, u32 ndesc)
{
    u32 cap = sizeof(Msg) + size - HEADER;
    Msg *m = kalloc(cap);
    m->cap = cap;
    m->size = size;
    m->ndesc = ndesc;
    if (ndesc) {
        m->desc = kalloc(ndesc * sizeof *m->desc);
        memcpy(m->body, &ndesc, 4);
    }
    return m;
}

static void free_shell(Msg *m)
{
    for (u32 i = 0; i < m->ndesc; i++)
        if (m->desc[i].data) kfree(m->desc[i].data, m->desc[i].type == DESC_OOL_PORTS ? m->desc[i].size * 8ull : m->desc[i].size);
    if (m->desc) kfree(m->desc, m->ndesc * sizeof *m->desc);
    if (m->aux) kfree(m->aux, m->aux_size);
    kfree(m, m->cap);
}

void msg_free(Msg *m)
{
    for (u32 i = 0; i < m->ndesc; i++) {
        Desc *d = &m->desc[i];
        if (d->port) drop_right(d->port, d->carried);
        if (d->type == DESC_OOL_PORTS)
            for (u32 k = 0; k < d->size; k++)
                if (((Port **)d->data)[k]) drop_right(((Port **)d->data)[k], d->carried);
    }
    if (m->local) drop_right(m->local, m->local_type);
    if (m->remote) {
        if (m->remote_type == MOVE_ONCE) m->remote->sorights--, port_unref(m->remote);
        else drop_right(m->remote, m->remote_type);
    }
    free_shell(m);
}

static u8 carried_as(u32 disposition)
{
    return disposition == COPY_SEND || disposition == MAKE_SEND ? MOVE_SEND : disposition == MAKE_ONCE ? MOVE_ONCE : (u8)disposition;
}

static u32 copy_ports(Desc *d, const u32 *names, u32 disposition)
{
    Port **v = kalloc(max(d->size, 1u) * 8);
    d->data = v;
    d->carried = carried_as(disposition);
    for (u32 i = 0; i < d->size; i++)
        if (names[i] && names[i] != ~0u && take_right(task, names[i], disposition, &v[i], &d->carried)) return SEND_INVALID_RIGHT;
    return 0;
}

static u32 copy_in(Msg *m)
{
    u8 *p = m->body + 4, *end = m->body + m->size - HEADER;
    for (u32 i = 0; i < m->ndesc; i++) {
        if (p + 12 > end) return SEND_MSG_TOO_SMALL;
        Desc *d = &m->desc[i];
        d->type = p[11];
        if (d->type == DESC_PORT || d->type == DESC_GUARDED) {
            u32 name = d->type == DESC_PORT ? rd32(p) : rd32(p + 12);
            d->carried = carried_as(p[10]);
            if (name && name != ~0u && take_right(task, name, p[10], &d->port, &d->carried)) return SEND_INVALID_RIGHT;
            p += d->type == DESC_PORT ? 12 : 16;
            continue;
        }
        u64 at = rd64(p);
        u32 n = d->size = rd32(p + 12);
        if (d->type == DESC_OOL_PORTS) {
            u32 err = copy_ports(d, (const u32 *)at, p[10]);
            if (err) return err;
            n *= 4;
        } else if (n) {
            d->data = kalloc(n);
            memcpy(d->data, (void *)at, n);
        }
        if (p[8] && n) vm_unmap(at, n);
        p += 16;
    }
    return 0;
}

static u64 place(const void *data, u32 n)
{
    if (!n) return 0;
    u64 at = vm_map(0, n, PROT_R | PROT_W, 0, nullptr, 0, 0, 0);
    if (at) memcpy((void *)at, data, n);
    return at;
}

static void copy_out(Msg *m)
{
    u8 *p = m->body + 4;
    for (u32 i = 0; i < m->ndesc; i++) {
        Desc *d = &m->desc[i];
        if (d->type == DESC_PORT || d->type == DESC_GUARDED) {
            u32 name = give_carried(task, d->port, d->carried);
            memset(p, 0, 12);
            memcpy(d->type == DESC_PORT ? p : p + 12, &name, 4);
            p[10] = d->carried;
            p[11] = d->type;
            p += d->type == DESC_PORT ? 12 : 16;
            continue;
        }
        u64 at;
        if (d->type == DESC_OOL_PORTS) {
            Port **v = d->data;
            at = d->size ? vm_map(0, d->size * 4, PROT_R | PROT_W, 0, nullptr, 0, 0, 0) : 0;
            for (u32 k = 0; k < d->size; k++) ((u32 *)at)[k] = give_carried(task, v[k], d->carried);
        } else {
            at = place(d->data, d->size);
        }
        memcpy(p, &at, 8);
        p[8] = 1;
        p[9] = 1;
        p[10] = d->type == DESC_OOL_PORTS ? d->carried : 0;
        p[11] = d->type;
        memcpy(p + 12, &d->size, 4);
        p += 16;
    }
}

static void give_message_back(const MsgArgs *a, Msg *m)
{
    u32 *h = (u32 *)a->data;
    h[0] = (a->bits & ~0x1F1Fu) | m->remote_type | (m->local ? (u32)m->local_type << 8 : 0);
    h[2] = give_carried(task, m->remote, m->remote_type);
    h[3] = give_carried(task, m->local, m->local_type);
    if (m->ndesc) copy_out(m);
    memcpy(h + 6, m->body, m->size - HEADER);
    free_shell(m);
}

static u32 send(const MsgArgs *a)
{
    if (a->send_size < HEADER || a->send_size & 3) return SEND_MSG_TOO_SMALL;
    Msg *m = msg_new(a->send_size, a->bits & COMPLEX ? a->ndesc : 0);
    memcpy(m->body, (const u8 *)a->data + HEADER, a->send_size - HEADER);
    m->id = a->id;
    m->pid = task->pid;
    m->cred = task->cred;
    if (a->aux_size > 8) {
        m->aux_size = a->aux_size;
        m->aux = kalloc(a->aux_size);
        memcpy(m->aux, (void *)a->aux, a->aux_size);
    }
    u32 rb = a->bits & 31, lb = a->bits >> 8 & 31, err = 0;
    Entry *e = entry_of(task, a->remote);
    if (!e || e->bits & RIGHT_DEAD) {
        msg_free(m);
        return SEND_INVALID_DEST;
    }
    if (a->local && a->local != ~0u && take_right(task, a->local, lb, &m->local, &m->local_type)) err = SEND_INVALID_REPLY;
    if (!err && take_right(task, a->remote, rb, &m->remote, &m->remote_type)) err = SEND_INVALID_DEST;
    if (!err && m->ndesc) err = copy_in(m);
    if (err) {
        msg_free(m);
        return err;
    }
    Port *p = m->remote;
    if (p->kind != PORT_MSG) {
        Port *to = m->local;
        u8 type = m->local_type;
        m->local = nullptr;
        Msg *r = mig_call(p, m);
        msg_free(m);
        if (!r) {
            if (to) drop_right(to, type);
            return 0;
        }
        if (!to) {
            msg_free(r);
            return 0;
        }
        r->id = a->id + 100;
        r->remote = to;
        r->remote_type = type;
        msg_post(to, r);
        return 0;
    }
    if (m->id == PRESENT && m->ndesc == 1 && m->desc[0].port && m->desc[0].port->kind == PORT_SURFACE) surface_present(m);
    if (!m->id && m->size == HEADER && m->local && m->local_type == MOVE_SEND && strstr(task->path, "/backboardd")) touch_register(m->local);
    while (p->count >= p->qlimit && m->remote_type != MOVE_ONCE && !p->dead) {
        bool timed = a->opts & SEND_TIMEOUT;
        i32 r = timed && !a->timeout ? ETIMEDOUT : sleep_on(&p->qlimit, timed ? a->deadline : FOREVER);
        if (r) {
            if (a->opts & SEND_NOTIFY && (e = entry_of(task, a->remote))) e->armed = e->possible;
            give_message_back(a, m);
            return r == EINTR ? SEND_INTERRUPTED : SEND_TIMED_OUT;
        }
    }
    msg_post(p, m);
    return 0;
}

static u32 trailer_size(u32 elements)
{
    static const u8 sizes[8] = {8, 12, 20, 52, 60, 60, 60, 68};
    return sizes[min(elements, 7u)];
}

u32 msg_bytes(const Port *p, u64 opts) { return ((p->head->size + 3) & ~3u) + trailer_size(opts >> 24 & 15); }

static void unqueue(Port *p)
{
    p->head = p->head->next;
    if (!p->head) p->tail = nullptr;
    p->count--;
    wake_one(&p->qlimit);
    if (p->requests && p->count < p->qlimit) send_possible(p);
}

u32 msg_take(const MsgArgs *a, Port *p, u32 *aux)
{
    Msg *m = p->head;
    u32 body = (m->size + 3) & ~3u, trailer = trailer_size(a->opts >> 24 & 15);
    u32 *h = (u32 *)a->rcv;
    if (a->rcv_size < body + trailer) {
        if (a->rcv_size >= HEADER) {
            h[1] = m->size;
            if (a->opts & RCV_LARGE_IDENTITY) h[3] = p->name;
        }
        if (!(a->opts & RCV_LARGE)) {
            unqueue(p);
            msg_free(m);
        }
        return RCV_TOO_LARGE;
    }
    unqueue(p);
    if (m->ndesc) copy_out(m);
    h[0] = (m->local ? m->local_type : 0) | (u32)m->remote_type << 8 | (m->ndesc ? COMPLEX : 0);
    h[1] = m->size;
    h[2] = give_carried(task, m->local, m->local_type);
    h[3] = p->name;
    h[4] = 0;
    h[5] = m->id;
    memcpy(h + 6, m->body, m->size - HEADER);
    u32 *t = (u32 *)(a->rcv + body);
    u32 full[17] = {0, trailer, p->seqno++, m->cred.euid, m->cred.egid, m->cred.auid, m->cred.euid, m->cred.egid, m->cred.uid, m->cred.gid, m->pid, m->cred.asid, m->pid, (u32)p->context, (u32)(p->context >> 32)};
    memcpy(t, full, trailer);
    if (a->aux_rcv && a->aux_cap >= 8) {
        u32 n = min(m->aux_size, a->aux_cap);
        if (n) memcpy((void *)a->aux_rcv, m->aux, n);
        else memset((void *)a->aux_rcv, 0, 8);
        *(u32 *)a->aux_rcv = n;
        if (aux) *aux = n;
    }
    if (m->remote_type == MOVE_ONCE) p->sorights--, port_unref(p);
    else drop_right(p, MOVE_SEND);
    free_shell(m);
    return 0;
}

static u32 receive(const MsgArgs *a)
{
    Entry *e = entry_of(task, a->rcv_name);
    if (!e || !(e->bits & (RIGHT_RECEIVE | RIGHT_SET))) return RCV_INVALID_NAME;
    Port *on = e->port, *p;
    port_ref(on);
    while (!(p = port_ready(on))) {
        bool timed = a->opts & RCV_TIMEOUT;
        i32 r = timed && !a->timeout ? ETIMEDOUT : on->dead ? 0 : sleep_on(on, timed ? a->deadline : FOREVER);
        if (!r && !on->dead) continue;
        if (r && port_ready(on)) continue;
        u32 err = on->dead ? RCV_PORT_DIED : r == EINTR ? RCV_INTERRUPTED : RCV_TIMED_OUT;
        port_unref(on);
        return err;
    }
    port_unref(on);
    return msg_take(a, p, nullptr);
}

u32 mach_msg(MsgArgs *a)
{
    u64 wait = a->timeout && (a->opts & (SEND | RCV)) == (SEND | RCV) ? max(a->timeout, REPLY_WAIT) : a->timeout;
    a->deadline = mach_time() + wait * 1000000;
    lock();
    u32 err = a->opts & SEND ? send(a) : 0;
    if (!err && a->opts & RCV) err = receive(a);
    unlock();
    return err;
}

u32 mach_msg2(const u64 *x)
{
    MsgArgs a = {.data = x[0], .rcv = x[0], .opts = x[1], .bits = (u32)x[2], .send_size = (u32)(x[2] >> 32), .remote = (u32)x[3], .local = (u32)(x[3] >> 32),
                 .id = (u32)(x[4] >> 32), .ndesc = (u32)x[5], .rcv_name = (u32)(x[5] >> 32), .rcv_size = (u32)x[6], .timeout = x[7]};
    if (a.opts & MSG_VECTOR) {
        const u64 *v = (const u64 *)x[0];
        a.data = v[0];
        a.rcv = v[1] ? v[1] : v[0];
        a.send_size = (u32)v[2];
        a.rcv_size = (u32)(v[2] >> 32);
        if (max(x[2] >> 32, (u64)(u32)x[6]) > 1) {
            a.aux = v[3];
            a.aux_rcv = v[4] ? v[4] : v[3];
            a.aux_size = (u32)v[5];
            a.aux_cap = (u32)(v[5] >> 32);
        }
    }
    return mach_msg(&a);
}
