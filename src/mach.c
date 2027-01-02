#include "mig.h"
#include "errno.h"

enum { MEM_CREATE = 0x20000 };

static u32 map_flags(u32 flags) { return (flags & 1 ? 0 : VM_FIXED) | (flags & 0x4000 ? VM_OVERWRITE : 0); }

struct Remote {
    Remote *next;
    Call call;
    u32 id, err;
    bool done;
    u8 out[256];
};

Memory *memory_new(u64 at, u64 size)
{
    Memory m = {.size = page_up(at + size) - page_down(at)};
    HANDLE s = at ? vm_share(page_down(at), m.size, &m.off) : CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, (DWORD)(m.size >> 32), (DWORD)m.size, nullptr);
    if (!s) return nullptr;
    bool ok = DuplicateHandle(GetCurrentProcess(), s, server(), &m.section, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (!at) CloseHandle(s);
    if (!ok) return nullptr;
    Memory *o = kalloc(sizeof *o);
    *o = m;
    return o;
}

void memory_free(Memory *m)
{
    DuplicateHandle(server(), m->section, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    kfree(m, sizeof *m);
}

u32 map_memory(u64 *at, u64 size, u32 flags, u32 prot, const Memory *m, u64 off, bool copy)
{
    HANDLE s;
    if (!size || off > m->size || page_up(size) > m->size - off || off & (PAGE - 1)) return KERN_INVALID_ARGUMENT;
    if (!DuplicateHandle(server(), m->section, GetCurrentProcess(), &s, 0, FALSE, DUPLICATE_SAME_ACCESS)) return KERN_RESOURCE_SHORTAGE;
    u64 got = vm_map(flags & 1 ? page_up(*at) : page_down(*at), size, prot, map_flags(flags) | (copy ? 0 : VM_SHARED), s, m->off + off, m->off + m->size, (u8)(flags >> 24));
    if (!got) {
        CloseHandle(s);
        return KERN_NO_SPACE;
    }
    *at = got;
    return KERN_SUCCESS;
}

static u32 make_entry(Call *c, u64 size, u64 off, u32 perm)
{
    if (c->m->ndesc && c->m->desc[0].port) return KERN_NOT_SUPPORTED;
    if (!size) return KERN_INVALID_ARGUMENT;
    Memory *o = memory_new(perm & MEM_CREATE ? 0 : off, size);
    if (!o) return perm & MEM_CREATE ? KERN_RESOURCE_SHORTAGE : KERN_INVALID_ADDRESS;
    put64(c, o->size);
    put_port(c, port_new(PORT_MEMORY, (u64)o));
    return 0;
}

static u32 vm_alloc(u64 *at, u64 size, u64 mask, u32 flags, u32 prot)
{
    bool any = flags & 1;
    u64 want = any ? page_up(*at) : page_down(*at), align = mask + 1;
    if (!size) {
        *at = 0;
        return KERN_SUCCESS;
    }
    u64 got;
    if (any && align > PAGE) {
        u64 probe = vm_map(want, size + align, 0, 0, nullptr, 0, 0, 0);
        if (!probe) return KERN_NO_SPACE;
        vm_unmap(probe, size + align);
        got = vm_map((probe + mask) & ~mask, size, prot, VM_FIXED, nullptr, 0, 0, (u8)(flags >> 24));
    } else {
        got = vm_map(want, size, prot, map_flags(flags), nullptr, 0, 0, (u8)(flags >> 24));
    }
    if (!got) return KERN_NO_SPACE;
    *at = got;
    return KERN_SUCCESS;
}

static u32 share_memory(u64 at, u64 from, u64 end)
{
    for (u64 size, off; from < end; from += size, at += size) {
        Region r;
        if (!vm_query(from, &r) || r.start > from) return KERN_INVALID_ADDRESS;
        size = min(r.end, end) - from;
        if (r.kind == R_FILE) {
            memcpy((void *)at, (void *)from, size);
            if (!(r.prot & PROT_W)) vm_protect(at, size, r.prot);
            continue;
        }
        HANDLE s = vm_share(from, size, &off);
        if (!s) return KERN_INVALID_ADDRESS;
        if (!vm_map(at, size, r.prot, VM_FIXED | VM_OVERWRITE | VM_SHARED, s, off, off + size, r.tag)) return KERN_NO_SPACE;
    }
    return KERN_SUCCESS;
}

static u32 task_info(Call *c, Task *t)
{
    u32 flavor = arg32(c, 0), cap = arg32(c, 4), words;
    u32 w[128] = {};
    switch (flavor) {
    case 17: {
        u64 v[2] = {t->dyld_info, 0x180};
        memcpy(w, v, 16);
        w[4] = 1;
        words = cap == 4 ? 4 : 5;
        break;
    }
    case 18: case 5: {
        u64 v[4] = {16ull << 30, 64ull << 20};
        w[0] = t->suspends;
        memcpy(w + 1, v, 32);
        words = 10;
        break;
    }
    case 20: {
        u64 v[3] = {16ull << 30, 64ull << 20, 64ull << 20};
        memcpy(w, v, 24);
        w[11] = t->suspends;
        words = 12;
        break;
    }
    case 13:
        w[1] = 20;
        words = 2;
        break;
    case 15: {
        u32 a[8] = {t->cred.auid, t->cred.euid, t->cred.egid, t->cred.uid, t->cred.gid, t->pid, t->cred.asid, t->pid};
        memcpy(w, a, 32);
        words = 8;
        break;
    }
    case 22: {
        u64 v[2] = {16ull << 30, 1 | (u64)PAGE << 32};
        memcpy(w, v, 16);
        u64 range[2] = {ARENA_LO, GUEST_HI};
        memcpy(w + 38, range, 16);
        words = min(cap, 93u);
        break;
    }
    default:
        tracef("task_info flavor %u\n", flavor);
        return KERN_INVALID_ARGUMENT;
    }
    if (cap < words) return KERN_INVALID_ARGUMENT;
    put32(c, words);
    put(c, w, words * 4);
    return 0;
}

static u32 host_info(Call *c)
{
    u32 flavor = arg32(c, 0);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms = {sizeof ms};
    GlobalMemoryStatusEx(&ms);
    u32 n = si.dwNumberOfProcessors;
    if (flavor == 1) {
        u32 w[12] = {n, n, 0x7FFFFFFF, 0x100000C, 2, 0, n, n, n, n, (u32)ms.ullTotalPhys, (u32)(ms.ullTotalPhys >> 32)};
        put32(c, 12);
        put(c, w, 48);
        return 0;
    }
    if (flavor == 5) {
        u32 w[8] = {0, 80, 63, 31, 0, 0, 79, 127};
        put32(c, 8);
        put(c, w, 32);
        return 0;
    }
    if (flavor == 12) {
        put32(c, 2);
        put64(c, 2ull << 32 | 0x100000C);
        return 0;
    }
    tracef("host_info flavor %u\n", flavor);
    return KERN_INVALID_ARGUMENT;
}

static u32 port_status(Call *c, Task *t)
{
    Entry *e = entry_of(t, arg32(c, 0));
    if (!e) return KERN_INVALID_NAME;
    Port *p = e->port;
    u32 flavor = arg32(c, 4);
    if (flavor == 1) {
        put32(c, 1);
        put32(c, p->qlimit);
    } else if (flavor == 2) {
        u32 w[10] = {p->sets != nullptr, p->seqno, p->make_count, p->qlimit, p->count, p->sorights, p->srights != 0, 0, p->no_senders != nullptr, 0};
        put32(c, 10);
        put(c, w, 40);
    } else {
        return KERN_INVALID_ARGUMENT;
    }
    return 0;
}

static u32 join_set(Task *t, u32 name, u32 set_name, bool move)
{
    Entry *e = entry_of(t, name), *set = entry_of(t, set_name);
    if (!e || (!set && (set_name || !move))) return KERN_INVALID_NAME;
    if (!(e->bits & RIGHT_RECEIVE) || (set && !(set->bits & RIGHT_SET))) return KERN_INVALID_RIGHT;
    if (move) leave_sets(e->port);
    if (set) port_join(e->port, set->port);
    return 0;
}

static u32 port_call(Call *c, Task *t, u32 id)
{
    u32 name = arg32(c, 0);
    Entry *e;
    Port *p, *old;
    u8 carried;
    i32 err;
    switch (id) {
    case 3201:
        if (!(e = entry_of(t, name))) return KERN_INVALID_NAME;
        put32(c, e->bits);
        return 0;
    case 3204: {
        u32 right = name == 1 ? RIGHT_RECEIVE : name == 3 ? RIGHT_SET : 0;
        if (!right) return KERN_INVALID_VALUE;
        put32(c, give_right(t, port_new(right == RIGHT_SET ? PORT_SET : PORT_MSG, 0), right));
        return 0;
    }
    case 3206:
        if (!(e = entry_of(t, name))) return KERN_INVALID_NAME;
        return drop_entry(t, name, e->bits & RIGHT_ONCE ? RIGHT_ONCE : e->bits & RIGHT_DEAD ? RIGHT_DEAD : RIGHT_SEND, -1);
    case 3207:
        if (!(e = entry_of(t, name))) return KERN_INVALID_NAME;
        put32(c, e->bits & 1 << (16 + arg32(c, 4)) ? e->urefs : 0);
        return 0;
    case 3208: return drop_entry(t, name, 1 << (16 + arg32(c, 4)), (i32)arg32(c, 8));
    case 3212: return join_set(t, name, arg32(c, 4), true);
    case 3242: return 0;
    case 3213: {
        Port *to = c->m->desc[0].port;
        u32 kind = arg32(c, 4);
        c->m->desc[0].port = nullptr;
        old = nullptr;
        err = request_notice(t, name, kind, arg32(c, 8), to, &old);
        if (err) return err;
        c->port[c->nports] = old;
        c->carried[c->nports++] = MOVE_ONCE;
        return 0;
    }
    case 3214: {
        Desc *d = &c->m->desc[0];
        if (!d->port) return KERN_INVALID_CAPABILITY;
        u32 got = give_carried(t, d->port, d->carried);
        d->port = nullptr;
        return got == name ? 0 : KERN_NAME_EXISTS;
    }
    case 3215:
        err = take_right(t, name, arg32(c, 4), &p, &carried);
        if (err) return err;
        c->port[c->nports] = p;
        c->carried[c->nports++] = carried;
        return 0;
    case 3217: return port_status(c, t);
    case 3240: put64(c, 0); return 0;
    case 3218:
        if (!(e = entry_of(t, name))) return KERN_INVALID_NAME;
        if (arg32(c, 4) == 1) {
            e->port->qlimit = arg32(c, 12);
            wake_all(&e->port->qlimit);
            if (e->port->count < e->port->qlimit) send_possible(e->port);
        }
        return 0;
    case 3228:
        if (!(e = entry_of(t, name))) return KERN_INVALID_NAME;
        put64(c, e->port->context);
        return 0;
    case 3229:
        if (!(e = entry_of(t, name))) return KERN_INVALID_NAME;
        e->port->context = arg64(c, 4);
        return 0;
    }
    return MIG_BAD_ID;
}

static Port *host_of(const Task *t) { return t->cred.euid ? K->host : K->host_priv; }

static u32 task_call(Call *c, Task *t, u32 id)
{
    u32 a = arg32(c, 0);
    switch (id) {
    case 3402: {
        u32 n = 0;
        for (Thread *h = t->threads; h; h = h->next) n++;
        Port **v = kalloc(max(n, 1u) * 8);
        n = 0;
        for (Thread *h = t->threads; h; h = h->next) {
            port_ref(h->self), h->self->srights++;
            v[n++] = h->self;
        }
        c->data = v;
        c->data_size = n;
        return 0;
    }
    case 3403:
        if (c->m->ndesc != countof(t->registered)) return KERN_INVALID_ARGUMENT;
        for (u32 i = 0; i < countof(t->registered); i++) {
            if (t->registered[i]) drop_right(t->registered[i], MOVE_SEND);
            t->registered[i] = c->m->desc[i].port;
            c->m->desc[i].port = nullptr;
        }
        if (t == K->init) wake_all(&K->init);
        return 0;
    case 3404:
        for (u32 i = 0; i < countof(t->registered); i++) put_port(c, t->registered[i]);
        return 0;
    case 3405: return task_info(c, t);
    case 3409:
        if (a >= countof(t->special)) return KERN_INVALID_ARGUMENT;
        put_port(c, a == 1 ? t->self : a == 2 ? host_of(t) : t->special[a]);
        return 0;
    case 3410:
        if (a >= countof(t->special)) return KERN_INVALID_ARGUMENT;
        if (t->special[a]) drop_right(t->special[a], MOVE_SEND);
        t->special[a] = c->m->desc[0].port;
        c->m->desc[0].port = nullptr;
        return 0;
    case 3401: signal_task(t, 9, nullptr); return 0;
    case 3407: case 3408: return task_suspend(t, id == 3407);
    case 3436:
        port_ref(t->self);
        t->self->sorights++;
        c->port[c->nports] = t->self;
        c->carried[c->nports++] = MOVE_ONCE;
        return task_suspend(t, true);
    case 3437: return task_suspend(t, false);
    case 3413: case 3414: case 3415: return task_handlers(c, t, id != 3413, id != 3414);
    case 3420: return 0;
    case 3418: put_port(c, port_new(PORT_SEMAPHORE, arg32(c, 4))); return 0;
    case 3419:
        if (c->m->desc[0].port) port_destroy(c->m->desc[0].port);
        return 0;
    case 3457: put_port(c, port_new(PORT_IDENTITY, t->pid)); return 0;
    }
    return MIG_BAD_ID;
}

static u32 read_memory(Call *c, u64 at, u64 size)
{
    if (!size || size > 1 << 30) return KERN_INVALID_ARGUMENT;
    void *v = kalloc(size);
    vm_touch((void *)at, size);
    if (!ReadProcessMemory(GetCurrentProcess(), (void *)at, v, size, nullptr)) {
        kfree(v, size);
        return KERN_INVALID_ADDRESS;
    }
    c->data = v;
    c->data_size = (u32)size;
    c->ool = true;
    return 0;
}

static u32 write_memory(u64 at, const Desc *d)
{
    if (!d || d->type != DESC_OOL) return KERN_INVALID_ARGUMENT;
    return vm_write(at, d->data, d->size) ? 0 : KERN_INVALID_ADDRESS;
}

static u32 vm_remote(Call *c, Task *t, u32 id);

static u32 copy_remote(Task *from, u64 src, u64 size, u64 *to, u64 mask, u32 flags)
{
    u64 *in = kalloc(16);
    in[0] = src, in[1] = size;
    Call r = {.in = (const u8 *)in, .end = (const u8 *)(in + 2), .out = (u8 *)&(u64){}};
    u32 err = vm_remote(&r, from, 4804);
    kfree(in, 16);
    if (err) return err;
    if (!(err = vm_alloc(to, size, mask, flags, PROT_R | PROT_W))) memcpy((void *)*to, r.data, size);
    kfree(r.data, r.data_size);
    return err;
}

static u32 remap(Call *c, u64 at, u64 size, bool limited)
{
    u64 mask = arg64(c, 16), src = arg64(c, 28);
    u32 flags = arg32(c, 24), copy = arg32(c, 36), err;
    Port *p = c->m->ndesc ? c->m->desc[0].port : nullptr;
    Task *from = p && p->kind == PORT_TASK ? (Task *)p->object : nullptr;
    Region r = {.prot = PROT_R | PROT_W};
    if (!from) return KERN_INVALID_ARGUMENT;
    if (from != task) {
        if (!copy) return KERN_NOT_SUPPORTED;
        if ((err = copy_remote(from, src, size, &at, mask, flags))) return err;
    } else {
        if (!vm_query(src, &r) || r.start > src) return KERN_INVALID_ADDRESS;
        if ((err = vm_alloc(&at, size, mask, flags, PROT_R | PROT_W))) return err;
        if (!copy) err = share_memory(at, page_down(src), page_up(src + size));
        else memcpy((void *)at, (void *)src, size);
        if (err) return err;
        if (copy && !(r.prot & PROT_W)) vm_protect(at, size, r.prot);
    }
    u32 prot = limited ? r.prot & (arg32(c, 40) ? arg32(c, 40) : arg32(c, 44)) : r.prot;
    if (prot != r.prot) vm_protect(at, size, prot);
    put64(c, at);
    put32(c, prot);
    put32(c, 7);
    return 0;
}

static u32 vm_call(Call *c, u32 id)
{
    u64 a = arg64(c, 0), b = arg64(c, 8);
    switch (id) {
    case 4800: {
        u32 err = vm_alloc(&a, b, 0, arg32(c, 16), PROT_R | PROT_W);
        put64(c, a);
        return err;
    }
    case 4801: return vm_unmap(a, b) ? KERN_INVALID_ADDRESS : 0;
    case 4802: return arg32(c, 16) ? 0 : vm_protect(a, b, arg32(c, 20) & 7) ? KERN_INVALID_ADDRESS : 0;
    case 4803: case 4809: case 4810: return 0;
    case 4804: return read_memory(c, a, b);
    case 4806: return write_memory(a, c->m->ndesc ? &c->m->desc[0] : nullptr);
    case 4807: memmove((void *)arg64(c, 16), (void *)a, b); return 0;
    case 4808:
        memmove((void *)arg64(c, 16), (void *)a, b);
        put64(c, b);
        return 0;
    case 4811: {
        if (trace) tracef("  map %llx+%llx mask %llx flags %x prot %u\n", a, b, arg64(c, 16), arg32(c, 24), arg32(c, 40));
        u32 flags = arg32(c, 24);
        Port *p = c->m->ndesc ? c->m->desc[0].port : nullptr;
        if (p && (p->kind != PORT_MEMORY || p->dead)) return KERN_INVALID_ARGUMENT;
        u32 prot = arg32(c, 40) & 7;
        u32 err = p ? map_memory(&a, b, flags, prot, (Memory *)p->object, arg64(c, 28), arg32(c, 36)) : vm_alloc(&a, b, arg64(c, 16), flags, prot);
        put64(c, a);
        return err;
    }
    case 4813: case 4821: return remap(c, a, b, id == 4821);
    case 4817: return make_entry(c, a, b, arg32(c, 16));
    case 4822: return KERN_NOT_SUPPORTED;
    case 4815: case 4816: {
        Region r;
        if (!vm_query(a, &r)) return KERN_INVALID_ADDRESS;
        put64(c, r.start);
        put64(c, r.end - r.start);
        if (id == 4815) {
            u32 w[19] = {r.prot, 7, 1, 0, 0, r.tag}, n = arg32(c, 12);
            if (n != 12) n = 19;
            w[n == 12 ? 7 : 11] = 2u << 24;
            put32(c, arg32(c, 8));
            put32(c, n);
            put(c, w, n * 4);
        } else {
            u32 w[9] = {r.prot, 7, 1, 0, 0, 0, 0, 0, 0};
            put_port(c, nullptr);
            put32(c, 9);
            put(c, w, 36);
        }
        return 0;
    }
    }
    return MIG_BAD_ID;
}

enum { TIME_CONSTRAINT = 2, NAP = 600000 };

static u32 thread_call(Call *c, Thread *t, u32 id)
{
    u32 a = arg32(c, 0);
    switch (id) {
    case 3603: return thread_get(c, t);
    case 3604: return thread_set(c, t);
    case 3605: case 3606: return thread_suspend(t, id == 3605);
    case 3607: case 3608: return thread_abort(t);
    case 3628: {
        u32 n = arg32(c, 8);
        if (n > 1000 || c->end - c->in < 12 + (i64)n * 4) return KERN_INVALID_ARGUMENT;
        put32(c, n);
        put(c, c->in + 12, n * 4);
        return 0;
    }
    case 3610:
        if (a >= countof(t->special)) return KERN_INVALID_ARGUMENT;
        put_port(c, a == 1 ? t->self : t->special[a]);
        return 0;
    case 3612: {
        u32 w[32] = {};
        u32 words = 0;
        if (a == 4) {
            u64 v[3] = {t->tid, t->pthread, t->queue};
            memcpy(w, v, 24);
            words = 6;
        } else if (a == 3) {
            words = 10;
            w[6] = on_hold(t) ? 2 : t->chan ? 3 : 1;
            w[8] = t->suspended;
        } else if (a == 5) {
            strcpy((char *)(w + 12), t->name);
            words = 28;
        } else {
            return KERN_INVALID_ARGUMENT;
        }
        put32(c, words);
        put(c, w, words * 4);
        return 0;
    }
    case 3617:
        if (a != 1 && a != TIME_CONSTRAINT) return 0;
        memset(t->period, 0, 16);
        if (a == TIME_CONSTRAINT) memcpy(t->period, c->in + 8, min(arg32(c, 4), 4u) * 4);
        if (t == self) SetThreadPriority(GetCurrentThread(), t->period[0] ? THREAD_PRIORITY_TIME_CRITICAL : THREAD_PRIORITY_NORMAL);
        return 0;
    case 3618: {
        u32 words = a == TIME_CONSTRAINT ? 4 : 1, w[4] = {a == 1 && !t->period[0]};
        if (!a || a > 9) return KERN_INVALID_ARGUMENT;
        if (arg32(c, 4) < words) return KERN_INVALID_ARGUMENT;
        if (words == 4) memcpy(w, t->period, 16);
        put32(c, words);
        put(c, w, words * 4);
        put32(c, arg32(c, 8) || (words == 4 && !w[0]));
        return 0;
    }
    case 3614: case 3615:
        for (u32 i = 0; i < 32; i++) put_port(c, nullptr);
        put32(c, 0);
        return 0;
    case 3616: case 3613: return 0;
    }
    return MIG_BAD_ID;
}

static u32 host_call(Call *c, Port *host, u32 id)
{
    u32 a = arg32(c, 0);
    switch (id) {
    case 200: return host_info(c);
    case 202: put32(c, PAGE); return 0;
    case 205: put_port(c, K->io_main); return 0;
    case 206: put_port(c, K->clock[a == 1]); return 0;
    case 412:
        a = arg32(c, 4);
        if (!host->object || a >= countof(K->host_special)) return KERN_INVALID_ARGUMENT;
        put_port(c, a == 1 ? K->host : a == 2 ? K->host_priv : K->host_special[a]);
        return 0;
    case 413:
        if (!host->object || a >= countof(K->host_special)) return KERN_INVALID_ARGUMENT;
        if (K->host_special[a]) drop_right(K->host_special[a], MOVE_SEND);
        K->host_special[a] = c->m->desc[0].port;
        c->m->desc[0].port = nullptr;
        return 0;
    case 414: return 0;
    case 415:
        for (u32 i = 0; i < 32; i++) put_port(c, nullptr);
        put32(c, 0);
        return 0;
    }
    return MIG_BAD_ID;
}

static u32 vm_remote(Call *c, Task *t, u32 id)
{
    if (id == 4808) {
        u64 to = arg64(c, 16);
        u32 err = vm_remote(c, t, 4804);
        if (err) return err;
        memcpy((void *)to, c->data, c->data_size);
        kfree(c->data, c->data_size);
        c->data = nullptr;
        c->ool = false;
        put64(c, c->data_size);
        return 0;
    }
    static const u32 able[] = {4800, 4801, 4802, 4803, 4804, 4806, 4811, 4815, 4816, 4817};
    bool ok = false;
    for (u32 i = 0; i < countof(able); i++) ok |= able[i] == id;
    if (!ok) return MIG_BAD_ID;
    if (!t->controller) return KERN_INVALID_ARGUMENT;
    Remote *r = kalloc(sizeof *r), **p = &t->remote;
    u8 *out = c->out;
    r->call = *c;
    r->call.out = r->out;
    r->id = id;
    while (*p) p = &(*p)->next;
    *p = r;
    wake_all(&t->control);
    while (!r->done && !sleep_on(r, FOREVER));
    u32 err = r->done ? r->err : KERN_ABORTED;
    if (r->done) {
        u64 n = r->call.out - r->out;
        *c = r->call;
        memcpy(out, r->out, n);
        c->out = out + n;
    } else {
        for (p = &t->remote; *p != r;) p = &(*p)->next;
        *p = r->next;
    }
    kfree(r, sizeof *r);
    return err;
}

static void remote_done(Task *t, u32 err)
{
    Remote *r = t->remote;
    t->remote = r->next;
    r->err = err;
    r->done = true;
    wake_all(r);
}

void remote_run(void)
{
    while (task->remote) remote_done(task, vm_call(&task->remote->call, task->remote->id));
}

void remote_end(Task *t)
{
    while (t->remote) remote_done(t, KERN_TERMINATED);
}

Msg *mig_call(Port *p, Msg *req)
{
    static const u32 ndr[2] = {0, 1};
    u8 out[4608];
    u32 skip = 8;
    if (req->ndesc) {
        skip += 4;
        for (u32 i = 0; i < req->ndesc; i++) skip += req->desc[i].type == 0 ? 12 : 16;
    }
    Call c = {.m = req, .in = req->body + skip, .end = req->body + req->size - 24, .out = out};
    u32 id = req->id, err = MIG_BAD_ID;
    if (p->dead) err = KERN_TERMINATED;
    else if (p->kind == PORT_TASK && id / 100 == 32) err = port_call(&c, (Task *)p->object, id);
    else if (p->kind == PORT_TASK && id / 100 == 34) err = task_call(&c, (Task *)p->object, id);
    else if (p->kind == PORT_TASK && (id == 3813 || id == 4812)) put32(&c, arg32(&c, 20)), err = 0;
    else if (p->kind == PORT_TASK && id / 100 == 48) err = (Task *)p->object == task ? vm_call(&c, id) : vm_remote(&c, (Task *)p->object, id);
    else if (p->kind == PORT_TASK && (id == 8000 || id == 8001)) err = 0;
    else if (p->kind == PORT_IDENTITY && id == 3458) {
        Task *t = task_find((u32)p->object);
        if (t) put_port(&c, t->self);
        err = t ? 0 : KERN_INVALID_ARGUMENT;
    }
    else if (id == 4902) err = 0;
    else if (p->kind == PORT_THREAD) err = thread_call(&c, (Thread *)p->object, id);
    else if (p->kind == PORT_HOST) err = host_call(&c, p, id);
    else if (p->kind >= PORT_IOMAIN) err = iokit_call(&c, p, id);
    else if (p->kind == PORT_CLOCK && id == 1000) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        u64 t = p->object ? ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) * 100 - 11644473600000000000ull : mach_time();
        put32(&c, (u32)(t / 1000000000));
        put32(&c, (u32)(t % 1000000000));
        err = 0;
    }
    if (err == (u32)MIG_BAD_ID || trace) tracef("[%u] kernel message %u on kind %u -> %d\n", task->pid, id, p->kind, (i32)err);
    u32 n = (u32)(c.out - out), nd = c.data || c.ool ? 1 : c.nports;
    if (err) n = 0, nd = 0;
    Msg *m;
    if (!nd) {
        m = msg_new(36 + n, 0);
        memcpy(m->body, ndr, 8);
        memcpy(m->body + 8, &err, 4);
        memcpy(m->body + 12, out, n);
        return m;
    }
    if (c.data || c.ool) {
        m = msg_new(24 + 4 + 16 + 8 + n + 4, 1);
        m->desc[0] = (Desc){.type = c.ool ? DESC_OOL : DESC_OOL_PORTS, .carried = c.ool ? 0 : MOVE_SEND, .data = c.data, .size = c.data_size};
        memcpy(m->body + 20, ndr, 8);
        memcpy(m->body + 28, out, n);
        memcpy(m->body + 28 + n, &c.data_size, 4);
        return m;
    }
    m = msg_new(24 + 4 + 12 * nd + (n ? 8 + n : 0), nd);
    for (u32 i = 0; i < nd; i++) m->desc[i] = (Desc){.port = c.port[i], .carried = c.carried[i]};
    if (n) {
        memcpy(m->body + 4 + 12 * nd, ndr, 8);
        memcpy(m->body + 12 + 12 * nd, out, n);
    }
    return m;
}

static u32 construct(const u64 *a)
{
    const u32 *o = (const u32 *)a[1];
    Port *p = port_new(PORT_MSG, 0);
    if (o[0] & 2) p->qlimit = o[1];
    p->context = a[2];
    u32 name = give_right(task, p, RIGHT_RECEIVE);
    if (o[0] & 0x10) give_right(task, p, RIGHT_SEND);
    *(u32 *)a[3] = name;
    return 0;
}

static u32 semaphore_signal(u32 name, bool all);

static u32 semaphore_wait(u32 name, u64 deadline)
{
    Entry *e = entry_of(task, name);
    if (!e || e->port->kind != PORT_SEMAPHORE) return KERN_INVALID_ARGUMENT;
    Port *p = e->port;
    port_ref(p);
    u32 err = 0;
    while (!p->dead && !p->object && !err) {
        i32 r = sleep_on(p, deadline);
        if (r) err = r == EINTR ? KERN_ABORTED : KERN_OPERATION_TIMED_OUT;
    }
    if (p->dead) err = KERN_TERMINATED;
    else if (p->object) p->object--, err = 0;
    port_unref(p);
    return err;
}

i32 semaphore_sleep(u32 wait, u32 signal, bool timed, bool relative, i64 sec, u32 nsec)
{
    u64 t = (u64)sec * 1000000000 + nsec;
    lock();
    if (signal) semaphore_signal(signal, false);
    if (timed && !relative) t = t > wall_time() ? t - wall_time() : 0;
    u64 deadline = timed ? mach_time() + t : FOREVER;
    u32 r = 0;
    if (wait) r = semaphore_wait(wait, deadline);
    else while (!r) r = (u32)sleep_on(&self->alt_sp, deadline);
    unlock();
    return !r ? 0 : r == KERN_ABORTED || r == EINTR ? EINTR : r == KERN_OPERATION_TIMED_OUT || r == ETIMEDOUT ? ETIMEDOUT : EINVAL;
}

static u32 semaphore_signal(u32 name, bool all)
{
    Entry *e = entry_of(task, name);
    if (!e || e->port->kind != PORT_SEMAPHORE) return KERN_INVALID_ARGUMENT;
    Port *p = e->port;
    p->object++;
    if (all) {
        while (wake_one(p)) p->object++;
        p->object--;
    } else {
        wake_one(p);
    }
    return 0;
}

static u32 locked_trap(u32 n, const u64 *a)
{
    Entry *e;
    switch (n) {
    case 16: {
        u32 right = a[1] == 1 ? RIGHT_RECEIVE : a[1] == 3 ? RIGHT_SET : a[1] == 4 ? RIGHT_DEAD : 0;
        if (!right) return KERN_INVALID_VALUE;
        Port *p = port_new(right == RIGHT_SET ? PORT_SET : PORT_MSG, 0);
        *(u32 *)a[2] = give_right(task, p, right);
        if (right == RIGHT_DEAD) p->dead = true;
        return 0;
    }
    case 18:
        if (!(e = entry_of(task, (u32)a[1]))) return KERN_INVALID_NAME;
        return drop_entry(task, (u32)a[1], e->bits & RIGHT_ONCE ? RIGHT_ONCE : e->bits & RIGHT_DEAD ? RIGHT_DEAD : RIGHT_SEND, -1);
    case 19: return drop_entry(task, (u32)a[1], 1 << (16 + a[2]), (i32)a[3]);
    case 20: case 22: return join_set(task, (u32)a[1], (u32)a[2], n == 20);
    case 23:
        if (!(e = entry_of(task, (u32)a[1]))) return KERN_INVALID_NAME;
        port_leave(e->port, entry_of(task, (u32)a[2]) ? entry_of(task, (u32)a[2])->port : nullptr);
        return 0;
    case 21: {
        Port *p;
        u8 carried;
        i32 err = take_right(task, (u32)a[2], (u32)a[3], &p, &carried);
        return err ? err : give_carried(task, p, carried) == a[1] ? 0 : KERN_NAME_EXISTS;
    }
    case 24: return construct(a);
    case 25:
        if (!(e = entry_of(task, (u32)a[1]))) return KERN_INVALID_NAME;
        if ((i32)a[2] < 0 && e->bits & RIGHT_SEND) drop_entry(task, (u32)a[1], RIGHT_SEND, (i32)a[2]);
        return drop_entry(task, (u32)a[1], RIGHT_RECEIVE, -1);
    case 26: return give_right(task, port_new(PORT_MSG, 0), RIGHT_RECEIVE);
    case 27: return give_right(task, self->self, RIGHT_SEND);
    case 28: return give_right(task, task->self, RIGHT_SEND);
    case 29: return give_right(task, host_of(task), RIGHT_SEND);
    case 91: {
        Port *p = timer_new(task);
        u32 name = give_right(task, p, RIGHT_RECEIVE);
        give_right(task, p, RIGHT_SEND);
        return name;
    }
    case 92: case 93: case 94: case 95:
        if (!(e = entry_of(task, (u32)a[0])) || e->port->kind != PORT_TIMER) return KERN_INVALID_ARGUMENT;
        if (n == 92) {
            drop_entry(task, (u32)a[0], RIGHT_SEND, -1);
            return drop_entry(task, (u32)a[0], RIGHT_RECEIVE, -1);
        }
        if (n == 93) timer_arm(e->port, ticks_ns(a[1]));
        else if (n == 95) timer_arm(e->port, ticks_ns(a[2]));
        else {
            u64 old = timer_arm(e->port, FOREVER);
            if (a[1]) *(u64 *)a[1] = ns_ticks(old);
        }
        return 0;
    case 33: return semaphore_signal((u32)a[0], false);
    case 34: return semaphore_signal((u32)a[0], true);
    case 36: return semaphore_wait((u32)a[0], FOREVER);
    case 37:
        semaphore_signal((u32)a[1], false);
        return semaphore_wait((u32)a[0], FOREVER);
    case 38: return semaphore_wait((u32)a[0], mach_time() + (u32)a[1] * 1000000000ull + (u32)a[2]);
    case 39:
        semaphore_signal((u32)a[1], false);
        return semaphore_wait((u32)a[0], mach_time() + (u32)a[2] * 1000000000ull + (u32)a[3]);
    case 40: {
        if (!(e = entry_of(task, (u32)a[1]))) return KERN_INVALID_NAME;
        Port *p = e->port;
        u32 *out = (u32 *)a[3], *count = (u32 *)a[4];
        u32 w[10] = {p->sets != nullptr, p->seqno, p->make_count, p->qlimit, p->count, p->sorights, p->srights != 0, 0, p->no_senders != nullptr, 0};
        if (a[2] == 1) out[0] = p->qlimit, *count = 1;
        else if (a[2] == 2) memcpy(out, w, 40), *count = 10;
        else return KERN_INVALID_ARGUMENT;
        return 0;
    }
    case 41: case 42:
        if (!(e = entry_of(task, (u32)a[1]))) return KERN_INVALID_NAME;
        e->port->context = n == 41 ? a[2] : 0;
        return 0;
    case 46:
        if (!(e = entry_of(task, (u32)a[0])) || e->port->kind != PORT_TASK || !e->port->object) return KERN_FAILURE;
        *(u32 *)a[1] = ((Task *)e->port->object)->pid;
        return 0;
    case 50:
        if (!self->reply || self->reply->dead) {
            if (self->reply) port_unref(self->reply);
            self->reply = port_new(PORT_MSG, 0);
            port_ref(self->reply);
            return give_right(task, self->reply, RIGHT_RECEIVE);
        }
        return self->reply->name;
    case 70: {
        Port *p = port_new(PORT_VOUCHER, 0);
        *(u32 *)a[3] = give_right(task, p, RIGHT_SEND);
        return 0;
    }
    case 76:
        if (!(e = entry_of(task, (u32)a[1]))) return KERN_INVALID_NAME;
        *(u32 *)a[2] = e->bits;
        return 0;
    case 77: {
        Port *to = nullptr, *old = nullptr;
        u8 carried;
        if (a[4] && take_right(task, (u32)a[4], (u32)a[5], &to, &carried)) return KERN_INVALID_CAPABILITY;
        i32 err = request_notice(task, (u32)a[1], (u32)a[2], (u32)a[3], to, &old);
        if (err) return (u32)err;
        *(u32 *)a[6] = old ? give_carried(task, old, MOVE_ONCE) : 0;
        return 0;
    }
    }
    if (n == 51) return 0;
    if (n == 44 || n == 45) {
        Task *t = task_find((u32)a[1]);
        *(u32 *)a[2] = t && t->self ? give_right(task, t->self, RIGHT_SEND) : 0;
        return *(u32 *)a[2] ? 0 : KERN_FAILURE;
    }
    if (n == 88) return KERN_NOT_SUPPORTED;
    tracef("[%u] trap %u is missing\n", task->pid, n);
    return KERN_NOT_SUPPORTED;
}

static bool targets_task(u32 n) { return (n >= 10 && n <= 25) || (n >= 40 && n <= 42) || n == 76 || n == 77; }

u64 mach_trap(Cpu *c, u32 n, const u64 *a)
{
    (void)c;
    static u32 own;
    if (own && targets_task(n) && (u32)a[0] != own) return SEND_INVALID_DEST;
    switch (n) {
    case 10: return vm_alloc((u64 *)a[1], a[2], 0, (u32)a[3], PROT_R | PROT_W);
    case 11: return 0;
    case 12: return vm_unmap(a[1], a[2]) ? KERN_INVALID_ADDRESS : 0;
    case 14: return a[3] ? 0 : vm_protect(a[1], a[2], a[4] & 7) ? KERN_INVALID_ADDRESS : 0;
    case 15: return vm_alloc((u64 *)a[1], a[2], a[3], (u32)a[4], a[5] & 7);
    case 47: return mach_msg2(a);
    case 100: {
        lock();
        u32 err = iokit_trap(a);
        unlock();
        return err;
    }
    case 59: case 60: case 61: SwitchToThread(); return 0;
    case 89: *(u64 *)a[0] = 3ull << 32 | 125; return 0;
    case 43: {
        u64 first = (u64)_InterlockedExchangeAdd64((volatile i64 *)&K->next_activity, (i64)a[1]) + 1;
        *(u64 *)a[2] = first;
        return 0;
    }
    case 90: {
        u64 now = mach_time(), at = ticks_ns(a[0]);
        if (at > now + NAP) {
            lock();
            i32 err = sleep_on(&self->period, self->period[0] ? at - NAP : at);
            unlock();
            if (err == EINTR) return KERN_ABORTED;
        }
        while (mach_time() < at) _tpause(0, __rdtsc() + 20000);
        return 0;
    }
    }
    lock();
    u32 r = locked_trap(n, a);
    unlock();
    if (n == 28) own = r;
    return n >= 26 && n <= 29 ? r : (u64)(i64)(i32)r;
}
