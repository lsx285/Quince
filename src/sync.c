#include "file.h"

enum {
    INC = 0x100, KBIT = 1, EBIT = 2, WBIT = 4, MTX_WAIT = 0x20, MBIT = 0x40, IBIT = 0x80, CBIT = 1, PBIT = 2, SBIT = 1, WSV = 4,
    CLEARED = 0x100, PREPOSTED = 0x200, READERS = 0, WRITERS = 1, BUCKETS = 1024,
};
#define COUNT 0xFFFFFF00u

typedef struct Wait {
    struct Wait *next;
    u32 seq, count, ret;
    enum { IN_WAIT, PREPOST, BROADCAST } state;
    bool done;
} Wait;

typedef struct Lock {
    struct Lock *next;
    Task *task;
    u64 at;
    Wait *q[2];
    u32 n, fake, high, l, u, s;
    u32 pre_count, pre_l, pre_s, last_unlock, next_seq, last_seq;
    bool zeroed, overlap, cleared;
    u32 users;
} Lock;

static Lock **table(void)
{
    if (!K->locks) K->locks = kalloc(BUCKETS * sizeof(Lock *));
    return K->locks;
}

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }
static bool lower(u32 a, u32 b) { return (i32)((a & COUNT) - (b & COUNT)) < 0; }
static bool higher(u32 a, u32 b) { return lower(b, a); }

static Lock **slot(u64 at) { return &table()[(at >> 3) * 0x9E3779B97F4A7C15 >> 54]; }

static void reinit(Lock *k)
{
    k->next_seq = k->last_seq = k->s = k->pre_s = SBIT;
    k->last_unlock = IBIT;
    k->overlap = false;
    k->pre_count = k->pre_l = k->l = k->u = 0;
}

static Lock *find(u64 at, u32 l, u32 u, u32 s, bool rw)
{
    Lock **p = slot(at), *k = *p;
    while (k && (k->at != at || k->task != task)) k = k->next;
    if (k && !rw && k->overlap) {
        reinit(k);
        k->l = l;
        k->u = u;
        k->s = s;
    }
    if (k) return k->users++, k;
    k = kalloc(sizeof *k);
    k->task = task;
    k->at = at;
    reinit(k);
    k->l = l;
    k->u = u;
    k->s = s;
    k->users = 1;
    k->next = *p;
    return *p = k;
}

static void put(Lock *k)
{
    if (--k->users || k->n || k->pre_count || k->overlap) return;
    Lock **p = slot(k->at);
    while (*p != k) p = &(*p)->next;
    *p = k->next;
    kfree(k, sizeof *k);
}

void sync_forget(Task *t)
{
    for (u32 i = 0; i < BUCKETS; i++)
        for (Lock **p = &table()[i], *k; (k = *p);) {
            if (k->task != t) {
                p = &k->next;
                continue;
            }
            *p = k->next;
            for (u32 j = 0; j < 2; j++)
                while (k->q[j]) {
                    Wait *w = k->q[j];
                    k->q[j] = w->next;
                    kfree(w, sizeof *w);
                }
            kfree(k, sizeof *k);
        }
}

static u32 length(const Lock *k, u32 i)
{
    u32 n = 0;
    for (Wait *w = k->q[i]; w; w = w->next) n++;
    return n;
}

static void insert(Lock *k, u32 i, Wait *w, bool fifo)
{
    Wait **p = &k->q[i];
    while (*p && (fifo || !higher((*p)->seq, w->seq))) p = &(*p)->next;
    w->next = *p;
    *p = w;
    if (!k->n++ || higher(w->seq, k->high)) k->high = w->seq;
}

static void take_out(Lock *k, u32 i, Wait *w)
{
    Wait **p = &k->q[i];
    while (*p != w) p = &(*p)->next;
    *p = w->next;
    if (!--k->n) {
        k->high = 0;
        return;
    }
    if (k->high != w->seq) return;
    bool any = false;
    for (u32 j = 0; j < 2; j++)
        for (Wait *v = k->q[j]; v; v = v->next)
            if (!any || higher(v->seq, k->high)) k->high = v->seq, any = true;
}

static void signal_wait(Lock *k, u32 i, Wait *w, u32 ret)
{
    take_out(k, i, w);
    w->ret = ret;
    w->done = true;
    wake_all(w);
}

static void drop_fake(Lock *k, Wait *w)
{
    take_out(k, WRITERS, w);
    k->fake--;
    kfree(w, sizeof *w);
}

static i32 wait_in(Lock *k, u32 i, u32 seq, bool fifo, u64 deadline, u32 *ret)
{
    Wait *w = kalloc(sizeof *w);
    w->seq = seq & COUNT;
    w->count = 1;
    insert(k, i, w, fifo);
    i32 err = 0;
    while (!w->done && !err) err = sleep_on(w, deadline);
    if (w->done) err = 0;
    else take_out(k, i, w);
    *ret = w->ret;
    kfree(w, sizeof *w);
    return err;
}

static bool first_fit(u32 flags) { return (flags & 0x1C0) == 0x80; }

static Ret mutex_wait(u64 at, u32 mgen, u32 ugen, u32 flags)
{
    Lock *k = find(at, mgen, ugen, 0, false);
    bool ff = first_fit(flags);
    u32 seq = mgen & COUNT, ret = 0;
    i32 err = 0;
    if (k->pre_count && (ff || seq == k->pre_l)) {
        k->pre_count--;
        if (!ff) k->pre_l = 0, k->pre_s = SBIT, k->pre_count = 0;
        ret = (k->n ? k->high & COUNT : seq) | KBIT | EBIT;
    } else {
        err = wait_in(k, WRITERS, mgen, ff, FOREVER, &ret);
        ret &= ~MTX_WAIT;
    }
    put(k);
    return err ? fail(err) : ok(ret);
}

static void mutex_drop(u64 at, u32 mgen, u32 ugen, u32 flags)
{
    Lock *k = find(at, mgen, ugen, 0, false);
    u32 next = (ugen & COUNT) + INC, bits = (k->high & COUNT) | EBIT | KBIT;
    k->last_unlock = ugen & COUNT;
    Wait *w = k->q[WRITERS];
    if (first_fit(flags)) {
        if (!w) {
            k->pre_count++;
            k->pre_l = mgen & COUNT;
            k->pre_s = 0;
        } else {
            signal_wait(k, WRITERS, w, bits);
        }
    } else {
        while (w && lower(w->seq, next)) w = w->next;
        if (w && w->seq == next) signal_wait(k, WRITERS, w, bits | MTX_WAIT);
        else if (!k->pre_count) k->pre_count = 1, k->pre_l = next, k->pre_s = 0;
    }
    put(k);
}

static void update(Lock *k, u32 l, u32 u, u32 s)
{
    if (k->zeroed) {
        k->l = l, k->u = u, k->s = s;
        k->zeroed = false;
        return;
    }
    if (higher(l, k->l)) k->l = l;
    if (higher(u, k->u)) k->u = u;
    if (s & CBIT && higher(s, k->s)) k->s = s;
}

static void flush(Lock *k, u32 upto, bool all)
{
    while (k->q[WRITERS] && (all || !higher(k->q[WRITERS]->seq, upto))) {
        Wait *w = k->q[WRITERS];
        if (w->state == IN_WAIT) signal_wait(k, WRITERS, w, INC | MBIT | MTX_WAIT);
        else drop_fake(k, w);
    }
}

static void fixup(Lock *k, u32 *bits)
{
    if ((k->l & COUNT) == (k->s & COUNT)) {
        flush(k, k->l, false);
        k->l = k->u = k->s = 0;
        k->zeroed = true;
        *bits |= CBIT;
    } else if (k->n && k->fake == k->n) {
        *bits |= PBIT;
    }
}

static void add_fake(Lock *k, u32 state, u32 seq)
{
    Wait *w = kalloc(sizeof *w);
    w->state = state;
    w->seq = seq & COUNT;
    w->count = 1;
    insert(k, WRITERS, w, false);
    k->fake++;
}

static void broadcast(Lock *k, u32 upto, u32 *bits)
{
    for (Wait *w = k->q[WRITERS], *next; w && !higher(w->seq, upto); w = next) {
        next = w->next;
        if (w->state == IN_WAIT) signal_wait(k, WRITERS, w, MTX_WAIT), *bits += INC;
        else drop_fake(k, w);
    }
    if ((k->l & COUNT) != ((k->s + (*bits & COUNT)) & COUNT)) add_fake(k, BROADCAST, upto);
}

static Ret cond_signal(u64 at, u32 cgen, u32 ugen, u32 sgen, bool all, u32 port)
{
    u32 upto = cgen & COUNT, from = (ugen & COUNT) + INC, bits = 0;
    if ((!port && higher(from, upto)) || higher(sgen, upto)) return fail(EINVAL);
    Lock *k = find(at, cgen, ugen, sgen, false);
    update(k, cgen, ugen, sgen);
    if (!all && (k->l & COUNT) != (k->s & COUNT)) {
        Wait *w = k->q[WRITERS], *best = nullptr;
        for (; w; w = w->next) {
            if (w->state != IN_WAIT && lower(w->seq, upto)) continue;
            if (higher(w->seq, upto) && w->state != BROADCAST) break;
            if (w->state != IN_WAIT || !lower(w->seq, from)) {
                best = w;
                break;
            }
            if (!best) best = w;
        }
        if (!best) add_fake(k, PREPOST, upto);
        else if (best->state == PREPOST) best->count++;
        else if (best->state == IN_WAIT && lower(best->seq, from)) all = true;
        else if (best->state == IN_WAIT) signal_wait(k, WRITERS, best, MTX_WAIT), bits += INC;
    }
    if (all) broadcast(k, upto, &bits);
    k->s += bits & COUNT;
    fixup(k, &bits);
    put(k);
    return ok(bits);
}

static Ret cond_wait(u64 cv, u64 lsgen, u32 ugen, u64 mutex, u64 mugen, u32 flags, i64 sec, u32 nsec)
{
    u32 sgen = (u32)(lsgen >> 32), cgen = (u32)lsgen, seq = cgen & COUNT, bits = 0, ret = 0;
    if (!higher(seq, sgen)) return fail(EINVAL);
    Lock *k = find(cv, cgen, ugen, sgen, false);
    if (mutex) mutex_drop(mutex, (u32)mugen, (u32)(mugen >> 32), flags);
    update(k, cgen, ugen, sgen);
    Wait *w = k->q[WRITERS];
    while (w && lower(w->seq, seq)) w = w->next;
    i32 err = 0;
    if (w && w->state != IN_WAIT) {
        if (w->state == PREPOST) {
            if (w->seq != seq) broadcast(k, w->seq, &bits);
            else if (!--w->count) drop_fake(k, w);
        }
        bits |= INC;
        k->s += INC;
        fixup(k, &bits);
        put(k);
        return ok(bits);
    }
    nsec &= 0x3FFFFFFF;
    err = wait_in(k, WRITERS, cgen, false, sec || nsec ? mach_time() + (u64)sec * 1000000000 + nsec : FOREVER, &ret);
    if (err) {
        k->s += INC;
        if ((k->l & COUNT) == (k->s & COUNT)) {
            err |= CLEARED;
            flush(k, k->l, true);
            k->l = k->u = k->s = 0;
            k->zeroed = true;
        } else if (k->n && k->fake == k->n) {
            err |= PREPOSTED;
        }
    }
    put(k);
    return err ? fail(err) : ok(ret & MBIT ? INC | CBIT : 0);
}

static Ret cond_clear(u64 at, u32 cgen, u32 ugen, u32 sgen, u32 upto, u32 flags)
{
    bool mutex = flags & 0x2000;
    Lock *k = find(at, cgen, ugen, mutex ? 0 : sgen, false);
    if (!mutex) flush(k, upto, false);
    else if (first_fit(flags) && k->pre_count && !higher(k->pre_l, cgen)) k->pre_count = k->pre_l = 0, k->pre_s = SBIT;
    put(k);
    return ok(0);
}

static u32 grant(Lock *k, u32 wc, u32 prepost, u32 gen, bool *block)
{
    k->last_seq = wc;
    k->last_unlock = wc & COUNT;
    k->overlap = false;
    Wait *r = k->q[READERS], *w = k->q[WRITERS];
    bool pr = prepost == 1, pw = prepost == 2, readers = r || pr, writers = w || pw;
    u32 rs = r ? pr && lower(gen, r->seq) ? gen : r->seq : gen, ws = w ? pw && lower(gen, w->seq) ? gen : w->seq : gen, bits;
    *block = true;
    if (readers && (!writers || lower(rs, ws))) {
        u32 n = 0;
        bits = writers ? WBIT | KBIT : 0;
        if (!writers) k->overlap = true;
        for (Wait *v = r; v && (!writers || lower(v->seq, ws)); v = v->next) n++;
        if (pr && (!writers || lower(gen, ws))) n++, *block = false;
        bits += n << 8;
        k->next_seq = (wc & COUNT) + bits;
        while (k->q[READERS] && (!writers || lower(k->q[READERS]->seq, ws))) signal_wait(k, READERS, k->q[READERS], bits);
        return bits;
    }
    bits = INC | KBIT | EBIT;
    if (pw && ws == gen) {
        *block = false;
        if (w) bits |= WBIT;
    } else {
        if (length(k, WRITERS) > 1 || pw) bits |= WBIT;
        signal_wait(k, WRITERS, w, bits);
    }
    k->next_seq = (wc & COUNT) + bits;
    return bits;
}

static void check_init(Lock *k, u32 lgen)
{
    if (!(lgen & IBIT) || k->cleared) return;
    reinit(k);
    k->cleared = true;
}

static Ret rw_lock(bool write, u64 at, u32 lgen, u32 ugen, u32 wc)
{
    Lock *k = find(at, lgen, ugen, wc, true);
    u32 seq = lgen & COUNT, ret = 0;
    i32 err = 0;
    check_init(k, lgen);
    if (!write && k->overlap && !(wc & WSV) && !(lgen & WBIT) && (!higher(wc, k->next_seq) || !lower(k->last_seq, wc))) {
        k->next_seq += INC;
        ret = INC | (k->next_seq & 0xFF) | MBIT;
        put(k);
        return ok(ret);
    }
    if (k->pre_count && !higher(seq, k->pre_l) && !--k->pre_count) {
        u32 s = k->pre_s;
        bool block;
        k->pre_l = 0;
        k->pre_s = SBIT;
        k->cleared = false;
        ret = grant(k, s, write ? 2 : 1, seq, &block);
        if (!block) {
            put(k);
            return ok(ret);
        }
    }
    err = wait_in(k, write ? WRITERS : READERS, lgen, false, FOREVER, &ret);
    put(k);
    return err ? fail(err) : ok(ret);
}

static Ret rw_unlock(u64 at, u32 lgen, u32 ugen, u32 wc)
{
    Lock *k = find(at, lgen, ugen, wc, true);
    u32 upto = lgen & COUNT, diff = (upto - (ugen & COUNT)) >> 8, n = 0, bits = 0;
    if (lower(upto, ugen)) diff = ((ugen & COUNT) - upto) >> 8;
    check_init(k, lgen);
    if (k->last_unlock == IBIT || !lower(ugen, k->last_unlock)) {
        for (u32 i = 0; i < 2; i++)
            for (Wait *w = k->q[i]; w && !higher(w->seq, upto); w = w->next) n++;
        if (!n || n < diff) {
            if (k->pre_s & SBIT || !lower(wc, k->pre_s)) k->pre_count = diff - n, k->pre_l = upto, k->pre_s = wc;
            bits = lgen;
        } else {
            bool block;
            if (lgen & IBIT) k->cleared = false;
            k->pre_count = k->pre_l = 0;
            k->pre_s = SBIT;
            bits = grant(k, wc, 0, 0, &block);
        }
    }
    put(k);
    return ok(bits);
}

static const void *channel_of(u32 op, u64 at) { return (void *)(at ^ ((op & 0xFF) == 3 || (op & 0xFF) == 4 || (op & 0xFF) == 6 ? 0 : (u64)task->pid << 47)); }

static Ret address_wait(u32 op, u64 at, u64 value, u64 deadline)
{
    bool wide = (op & 0xFF) >= 4;
    const void *chan = channel_of(op, at);
    vm_touch((void *)at, 8);
    lock();
    i32 err = 0;
    if (wide ? *(volatile u64 *)at == value : *(volatile u32 *)at == (u32)value) err = sleep_on(chan, deadline);
    u32 left = sleepers(chan);
    unlock();
    if (!err) return ok(left);
    return op & 0x1000000 ? ok((u64)-(i64)err) : fail(err);
}

static Ret address_wake(u32 op, u64 at, u32 port)
{
    const void *chan = channel_of(op, at);
    lock();
    bool any = true;
    Entry *e = op & 0x200 ? entry_of(task, port) : nullptr;
    if (op & 0x200) any = e && e->port->kind == PORT_THREAD && wake_thread((Thread *)e->port->object, chan);
    else if (op & 0x100) any = wake_all(chan);
    else any = wake_one(chan);
    unlock();
    return any ? ok(0) : op & 0x1000000 ? ok((u64)-ENOENT) : fail(ENOENT);
}

void sem_drop(Sem *s)
{
    if (--s->refs || s->linked) return;
    kfree(s, sizeof *s);
}

static Ret sem_open(const char *name, u32 flags, u32 value)
{
    if (strlen(name) >= sizeof K->sems->name) return fail(ENAMETOOLONG);
    lock();
    Sem *s = K->sems;
    while (s && strcmp(s->name, name)) s = s->next;
    i32 err = !s && !(flags & O_CREAT) ? ENOENT : s && flags & O_CREAT && flags & O_EXCL ? EEXIST : !s && value > INT32_MAX ? EINVAL : 0;
    if (!s && !err) {
        s = kalloc(sizeof *s);
        *s = (Sem){.next = K->sems, .value = value, .linked = true};
        strcpy(s->name, name);
        K->sems = s;
    }
    if (!err) s->refs++;
    unlock();
    if (err) return fail(err);
    File *f = file_new(nullptr, F_SEM, 2, "", nullptr);
    f->cookie = (u64)s;
    i32 fd = fd_add(f, true, 0);
    return fd < 0 ? fail(EMFILE) : ok((u32)fd);
}

static Ret sem_unlink(const char *name)
{
    i32 err = ENOENT;
    lock();
    for (Sem **p = &K->sems, *s; (s = *p); p = &s->next) {
        if (strcmp(s->name, name)) continue;
        *p = s->next;
        s->linked = false;
        if (!s->refs) kfree(s, sizeof *s);
        err = 0;
        break;
    }
    unlock();
    return err ? fail(err) : ok(0);
}

static Ret sem_use(u32 n, i32 fd)
{
    File *f = file_get(fd);
    if (!f || f->kind != F_SEM) return fail(EBADF);
    Sem *s = (Sem *)f->cookie;
    i32 err = 0;
    lock();
    if (n == 273) s->value++, wake_one(s);
    else if (n == 272 && !s->value) err = EAGAIN;
    else {
        while (!s->value && !err) err = sleep_on(s, FOREVER);
        if (!err) s->value--;
    }
    unlock();
    return err ? fail(err) : ok(0);
}

Ret sync_call(u32 n, const u64 *a, bool *known)
{
    Ret r;
    if (n == 515) return address_wait((u32)a[0], a[1], a[2], (u32)a[3] ? mach_time() + (u32)a[3] * 1000ull : FOREVER);
    if (n == 544) return address_wait((u32)a[0], a[1], a[2], !a[3] ? FOREVER : a[0] & 0x2000000 ? ticks_ns(a[3]) : mach_time() + a[3]);
    if (n == 516) return address_wake((u32)a[0], a[1], (u32)a[2]);
    if (n == 269) {
        i32 err = fd_close((i32)a[0]);
        return err ? fail(err) : ok(0);
    }
    if (n == 268) return sem_open((const char *)a[0], (u32)a[1], (u32)a[3]);
    if (n == 270) return sem_unlink((const char *)a[0]);
    if ((n >= 271 && n <= 273) || n == 420) return sem_use(n, (i32)a[0]);
    if (n < 301 || n > 312 || n == 309 || n == 310 || n == 311) {
        *known = false;
        return fail(ENOSYS);
    }
    lock();
    switch (n) {
    case 301: r = mutex_wait(a[0], (u32)a[1], (u32)a[2], (u32)a[4]); break;
    case 302: mutex_drop(a[0], (u32)a[1], (u32)a[2], (u32)a[4]), r = ok(0); break;
    case 303: r = cond_signal(a[0], (u32)a[1], (u32)(a[2] >> 32), (u32)(a[1] >> 32), true, 0); break;
    case 304: r = cond_signal(a[0], (u32)a[1], (u32)a[2], (u32)(a[1] >> 32), false, (u32)a[3]); break;
    case 305: r = cond_wait(a[0], a[1], (u32)a[2], a[3], a[4], (u32)a[5], (i64)a[6], (u32)a[7]); break;
    case 306: case 307: r = rw_lock(n == 307, a[0], (u32)a[1], (u32)a[2], (u32)a[3]); break;
    case 308: r = rw_unlock(a[0], (u32)a[1], (u32)a[2], (u32)a[3]); break;
    default: r = cond_clear(a[0], (u32)a[1], (u32)a[2], (u32)a[3], (u32)a[5], (u32)a[6]); break;
    }
    unlock();
    return r;
}
