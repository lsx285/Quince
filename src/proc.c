#include "file.h"

Starts starts;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

enum { NUM, NUM64, BOOT_ID, STR, TIME };
typedef struct {
    const char *name, *text;
    u64 value;
    u8 kind, mib0, mib1;
} Node;

static const Node nodes[] = {
    {"kern.ostype", "Darwin", 0, STR, 1, 1},
    {"kern.osrelease", "27.3.0", 0, STR, 1, 2},
    {"kern.version", "Darwin Kernel Version 27.3.0; root:xnu-12377/RELEASE_ARM64_T8103", 0, STR, 1, 4},
    {"kern.maxproc", nullptr, 4000, NUM, 1, 6},
    {"kern.maxfiles", nullptr, 245760, NUM, 1, 7},
    {"kern.argmax", nullptr, 1048576, NUM, 1, 8},
    {"kern.hostname", "quince.local", 0, STR, 1, 10},
    {"kern.ngroups", nullptr, 16, NUM, 1, 18},
    {"kern.maxfilesperproc", nullptr, FDS, NUM, 1, 29},
    {"kern.osversion", "26C91", 0, STR, 1, 65},
    {"kern.boottime", nullptr, 0, TIME, 1, 21},
    {"kern.safeboot", nullptr, 0, NUM, 1, 66},
    {"kern.osproductversion", "27.3.1", 0, STR},
    {"kern.osproductversioncompat", "27.3.1", 0, STR},
    {"kern.osvariant_status", nullptr, 0x70000000AAAAAAAA, NUM64},
    {"kern.secure_kernel", nullptr, 0, NUM},
    {"kern.hv_support", nullptr, 0, NUM},
    {"kern.hv_vmm_present", nullptr, 0, NUM},
    {"kern.willshutdown", nullptr, 0, NUM},
    {"kern.bootargs", "ignition_level=0", 0, STR},
    {"kern.bootuuid", "3E1E5D0C-27A3-4B0E-9C55-5175696E6365", 0, STR},
    {"kern.bootsessionuuid", nullptr, 0, BOOT_ID},
    {"kern.num_files", nullptr, 1024, NUM},
    {"kern.maxprocperuid", nullptr, 4000, NUM},
    {"security.mac.sandbox.sentinel", ".sb-quince00", 0, STR},
    {"security.mac.amfi.qa_root_certs_allowed", nullptr, 0, NUM},
    {"hw.product", "Macmini9,1", 0, STR},
    {"kern.tcsm_available", nullptr, 0, NUM},
    {"kern.tcsm_enable", nullptr, 0, NUM},
    {"kern.minimalboot", nullptr, 0, NUM},
    {"kern.serverperfmode", nullptr, 0, NUM},
    {"kern.dyld_flags", nullptr, 0, NUM},
    {"kern.netboot", nullptr, 1, NUM, 1, 40},
    {"security.mac.lockdown_mode_state_public", nullptr, 0, NUM},
    {"kern.bootobjectspath", "", 0, STR},
    {"security.mac.amfi.allow_only_platform_code", nullptr, 0, NUM},
    {"hw.mempath", "", 0, STR},
    {"kern.osreleasetype", "User", 0, STR},
    {"kern.willuserspacereboot", nullptr, 0, NUM},
    {"kern.wq_max_threads", nullptr, 512, NUM},
    {"kern.hostid", nullptr, 0, NUM, 1, 11},
    {"kern.initproc_spawned", nullptr, 0, NUM},
    {"kern.singleuser", nullptr, 0, NUM},
    {"kern.iossupportversion", "27.3", 0, STR},
    {"kern.development", nullptr, 0, NUM},
    {"kern.ostypecode", nullptr, 0, NUM},
    {"vm.malloc_ranges", nullptr, 0, NUM},
    {"security.mac.lockdown_mode_state", nullptr, 0, NUM},
    {"sysctl.proc_translated", nullptr, 0, NUM},
    {"sysctl.proc_cputype", nullptr, 0x100000C, NUM},
    {"hw.machine", "arm64", 0, STR, 6, 1},
    {"hw.model", "Macmini9,1", 0, STR, 6, 2},
    {"hw.ncpu", nullptr, ~0ull, NUM, 6, 3},
    {"hw.byteorder", nullptr, 1234, NUM, 6, 4},
    {"hw.pagesize", nullptr, PAGE, NUM, 6, 7},
    {"hw.activecpu", nullptr, ~0ull, NUM, 6, 25},
    {"hw.logicalcpu", nullptr, ~0ull, NUM},
    {"hw.logicalcpu_max", nullptr, ~0ull, NUM},
    {"hw.physicalcpu", nullptr, ~0ull, NUM},
    {"hw.physicalcpu_max", nullptr, ~0ull, NUM},
    {"hw.nperflevels", nullptr, 1, NUM},
    {"hw.perflevel0.logicalcpu", nullptr, ~0ull, NUM},
    {"hw.perflevel0.physicalcpu", nullptr, ~0ull, NUM},
    {"hw.perflevel0.logicalcpu_max", nullptr, ~0ull, NUM},
    {"hw.perflevel0.physicalcpu_max", nullptr, ~0ull, NUM},
    {"hw.packages", nullptr, 1, NUM},
    {"hw.cputype", nullptr, 0x100000C, NUM},
    {"hw.cpusubtype", nullptr, 2, NUM},
    {"hw.cpu64bit_capable", nullptr, 1, NUM},
    {"hw.cpufamily", nullptr, 0x1B588BB3, NUM},
    {"hw.cpusubfamily", nullptr, 2, NUM},
    {"hw.cachelinesize", nullptr, 128, NUM64},
    {"hw.l1dcachesize", nullptr, 65536, NUM64},
    {"hw.l1icachesize", nullptr, 131072, NUM64},
    {"hw.l2cachesize", nullptr, 4194304, NUM64},
    {"hw.tbfrequency", nullptr, 24000000, NUM64},
    {"hw.memsize", nullptr, ~0ull - 1, NUM64, 6, 24},
    {"hw.memsize_usable", nullptr, ~0ull - 1, NUM64},
    {"hw.targettype", "J274", 0, STR},
    {"hw.target", "J274AP", 0, STR},
    {"hw.osenvironment", "", 0, STR},
    {"hw.optional.arm64", nullptr, 1, NUM},
    {"hw.optional.floatingpoint", nullptr, 1, NUM},
    {"hw.optional.neon", nullptr, 1, NUM},
    {"hw.optional.armv8_crc32", nullptr, 1, NUM},
    {"hw.optional.armv8_1_atomics", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_LSE", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_AES", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_SHA256", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_SHA512", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_SHA3", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_FP16", nullptr, 1, NUM},
    {"hw.optional.arm.FEAT_DotProd", nullptr, 1, NUM},
    {"hw.ephemeral_storage", nullptr, 0, NUM},
    {"kern.darkboot", nullptr, 0, NUM},
    {"kern.max_task_pmem", nullptr, 0, NUM},
    {"security.mac.amfi.developer_mode_status", nullptr, 1, NUM},
    {"vm.task_no_footprint_for_debug", nullptr, 0, NUM},
    {"machdep.cpu.brand_string", "Apple M1", 0, STR},
};

static Ret give(u64 old, u64 lenp, const void *data, u64 n)
{
    u64 *len = (u64 *)lenp;
    if (old && len) {
        if (*len < n) return fail(ENOMEM);
        memcpy((void *)old, data, n);
    }
    if (len) *len = n;
    return ok(0);
}

static Ret give_node(const Node *d, u64 old, u64 len)
{
    if (d->kind == TIME) {
        u64 us = boot_time();
        return give(old, len, &(u64[2]){us / 1000000, us % 1000000}, 16);
    }
    if (d->kind == BOOT_ID) return give(old, len, K->boot_id, sizeof K->boot_id);
    if (d->kind == STR) return give(old, len, d->text, strlen(d->text) + 1);
    u64 v = d->value;
    if (v == ~0ull) v = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (v == ~0ull - 1) {
        MEMORYSTATUSEX ms = {sizeof ms};
        GlobalMemoryStatusEx(&ms);
        v = ms.ullTotalPhys;
    }
    u64 n = d->kind == NUM ? 4 : 8;
    if (old && len && d->kind == NUM && *(u64 *)len >= 8) n = 4;
    return give(old, len, &v, n);
}

static const Node *node_named(const char *name, u64 n)
{
    for (u32 i = 0; i < countof(nodes); i++)
        if (strlen(nodes[i].name) == n && !memcmp(nodes[i].name, name, n)) return &nodes[i];
    return nullptr;
}

static const char *leaf(const Task *t)
{
    const char *s = strrchr(t->path, '/');
    return s ? s + 1 : t->path;
}

static Ret process_args(u32 pid, u64 old, u64 len)
{
    lock();
    Task *t = task_find(pid);
    Ret r = fail(EINVAL);
    if (t && t->args) r = give(old, len, t->args, old ? min(*(u64 *)len, t->args_size) : t->args_size);
    unlock();
    return r;
}

static void kinfo(const Task *t, u8 *k)
{
    u32 parent = t->parent ? t->parent->pid : 0, ids[4] = {t->cred.uid, t->cred.suid, t->cred.gid, t->cred.sgid};
    u64 start[2] = {t->start / 1000000, t->start % 1000000};
    memset(k, 0, 648);
    memcpy(k, start, 16);
    *(u32 *)(k + 32) = 0x4004 | (t->traced ? 0x800 : 0);
    k[36] = t->state == TASK_ZOMBIE ? 5 : t->stopped ? 4 : 2;
    memcpy(k + 40, &t->pid, 4);
    strncpy((char *)k + 243, leaf(t), 16);
    memcpy(k + 392, ids, 4);
    memcpy(k + 420, &t->cred.euid, 4);
    memcpy(k + 560, &parent, 4);
    memcpy(k + 564, &t->pgid, 4);
}

static Ret process_list(u32 by, u32 id, u64 old, u64 len)
{
    u64 n = 0, cap = old ? *(u64 *)len : 0;
    lock();
    for (Task *t = K->tasks; t; t = t->next) {
        if (t->state == TASK_GONE || (by == 1 && t->pid != id) || (by == 2 && t->pgid != id)) continue;
        if (old && n + 648 <= cap) kinfo(t, (u8 *)old + n);
        else if (old) break;
        n += 648;
    }
    unlock();
    *(u64 *)len = n;
    return ok(0);
}

static Ret sysctl(const u32 *mib, u32 n, u64 old, u64 len, u64 new, u64 newlen)
{
    if (n == 2 && mib[0] == 0 && mib[1] == 3) {
        const Node *d = node_named((const char *)new, newlen);
        if (!d) {
            tracef("sysctl %.*s is missing\n", (int)newlen, (const char *)new);
            return fail(ENOENT);
        }
        u32 out[2] = {0x7000, (u32)(d - nodes)};
        return give(old, len, out, 8);
    }
    if (n >= 2 && mib[0] == 0x7000) return give_node(&nodes[mib[1]], old, len);
    if (n == 2 && mib[0] == 1 && mib[1] == 59) return give(old, len, &(u64){ARENA_HI - (56 << 20)}, 8);
    if (n == 3 && mib[0] == 1 && (mib[1] == 49 || mib[1] == 38)) return process_args(mib[2], old, len);
    if (n >= 3 && mib[0] == 1 && mib[1] == 14) return process_list(mib[2], n > 3 ? mib[3] : 0, old, len);
    if (n == 6 && mib[0] == 4 && mib[1] == 17) return net_list(mib, old, len);
    for (u32 i = 0; i < countof(nodes) && n == 2; i++)
        if (nodes[i].mib0 && nodes[i].mib0 == mib[0] && nodes[i].mib1 == mib[1]) return give_node(&nodes[i], old, len);
    tracef("sysctl %u.%u (%u) is missing\n", mib[0], n > 1 ? mib[1] : 0, n);
    return fail(ENOENT);
}

static Ret map(u64 at, u64 size, u32 prot, u32 flags, i32 fd, u64 off)
{
    bool fixed = flags & 0x10;
    u32 vf = fixed ? VM_FIXED | VM_OVERWRITE : 0;
    if (!size || off & 4095) return fail(EINVAL);
    if (flags & 0x1000) {
        u64 r = vm_map(at, size, prot & 7, vf, nullptr, 0, 0, fd == -1 ? 0 : (u8)((u32)fd >> 24));
        return r ? ok(r) : fail(ENOMEM);
    }
    File *f = file_get(fd);
    if (!f) return fail(EBADF);
    if (f->kind != F_FILE) return fail(ENODEV);
    LARGE_INTEGER len;
    GetFileSizeEx(f->h, &len);
    bool shared = flags & 1 && f->flags & O_ACCMODE;
    HANDLE sec = len.QuadPart ? CreateFileMappingW(f->h, nullptr, shared ? PAGE_READWRITE : PAGE_WRITECOPY, 0, 0, nullptr) : nullptr;
    if (!sec && len.QuadPart) return fail(EACCES);
    u64 r = vm_map(at, size, prot & 7, vf | (shared ? VM_SHARED : 0), sec, off, (u64)len.QuadPart, 0);
    if (sec) vm_release(sec);
    return r ? ok(r) : fail(ENOMEM);
}

static Ret map_with_linking(const u8 *regions, u32 count, const u8 *info, u32 size)
{
    (void)size;
    for (u32 i = 0; i < count; i++) {
        const u8 *r = regions + i * 32;
        (void)r;
    }
    (void)info;
    return fail(ENOTSUP);
}

static Ret coalition(u32 op, u64 *id, u32 flags)
{
    (void)flags;
    if (op != 1) return ok(0);
    lock();
    *id = ++K->next_coalition + 1;
    unlock();
    return ok(0);
}

static Ret change_ids(u32 n, const u64 *a)
{
    Cred *c = &task->cred;
    u32 v = (u32)a[0], w = (u32)a[1];
    if (c->euid && n != 183 && n != 182 && v != c->uid && v != c->gid) return fail(EPERM);
    switch (n) {
    case 23: c->uid = c->euid = c->suid = v; break;
    case 181: c->gid = c->egid = c->sgid = v; break;
    case 183: c->euid = v; break;
    case 182: c->egid = v; break;
    case 126:
        if (v != ~0u) c->uid = v;
        if (w != ~0u) c->euid = c->suid = w;
        break;
    case 127:
        if (v != ~0u) c->gid = v;
        if (w != ~0u) c->egid = c->sgid = w;
    }
    return ok(0);
}

enum { INITIAL = 1, GRAPHIC = 0x10, TTY = 0x20, CONSOLE = 0x2000, AUTHENTICATED = 0x4000 };

static void put_audit(const Cred *c, u32 *v)
{
    memset(v, 0, 48);
    v[0] = c->auid;
    v[4] = 4;
    v[9] = c->asid;
    v[10] = c->aflags | (c->auid == ~0u ? INITIAL : GRAPHIC | TTY | CONSOLE | AUTHENTICATED);
}

static Ret audit_control(u32 cmd, u32 *v, u32 size)
{
    enum { POLICY = 33, SESSION = 32, CONDITION = 37 };
    if (cmd == POLICY || cmd == CONDITION) {
        *v = cmd == CONDITION ? 2 : 0;
        return ok(0);
    }
    if (cmd != SESSION) return fail(EINVAL);
    if (size < 48) return fail(EINVAL);
    lock();
    Task *t = K->tasks;
    while (t && (t->state != TASK_LIVE || t->cred.asid != v[9])) t = t->next;
    if (t) put_audit(&t->cred, v);
    unlock();
    return t ? ok(0) : fail(EINVAL);
}

Port *session_port(const Cred *c)
{
    Session *s = K->sessions;
    while (s && s->asid != c->asid) s = s->next;
    if (!s) {
        s = kalloc(sizeof *s);
        *s = (Session){K->sessions, port_new(PORT_SESSION, (u64)s), c->auid, c->asid, c->aflags};
        K->sessions = s;
    }
    return s->port;
}

void session_join(Cred *c, const Port *p)
{
    const Session *s = (const Session *)p->object;
    c->auid = s->auid, c->asid = s->asid, c->aflags = s->aflags;
}

static Ret audit_call(u32 n, const u64 *a)
{
    Cred *c = &task->cred;
    u32 *v = (u32 *)a[0];
    switch (n) {
    case 351: return audit_control((u32)a[0], (u32 *)a[1], (u32)a[2]);
    case 353: *v = c->auid; return ok(0);
    case 354: c->auid = *v; return ok(0);
    case 357:
        if (a[1] < 48) return fail(EOVERFLOW);
        put_audit(c, v);
        return ok(0);
    case 358:
        if (a[1] < 48) return fail(EINVAL);
        c->auid = v[0];
        if (v[9] == ~0u) v[9] = 100000 + task->pid;
        c->asid = v[9];
        c->aflags = v[10];
        if (c->aflags & GRAPHIC) K->console = task;
        return ok(0);
    }
    return fail(ENOSYS);
}

static Ret io_policy(u32 cmd, u32 *p)
{
    enum { GET = 1, SET };
    u32 scope = p[0], type = p[1];
    if (type >= IO_POLICIES || (cmd != GET && cmd != SET)) return fail(EINVAL);
    u32 *at = (scope == 1 ? self->io_policy : task->io_policy) + type;
    if (cmd == GET) p[2] = *at;
    else *at = p[2];
    return ok(0);
}

static Ret region_path(u32 winpid, u64 at, u64 buf, u32 size)
{
    struct {
        u64 start, size;
        char path[1024];
    } out = {.path = "/"};
    if (size < sizeof out) return fail(ENOMEM);
    HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, winpid);
    MEMORY_BASIC_INFORMATION m;
    i32 err = p && VirtualQueryEx(p, (void *)at, &m, sizeof m) ? vfs_mapped(p, at, out.path + 1, sizeof out.path - 1) : EINVAL;
    if (p) CloseHandle(p);
    if (err) return fail(err);
    out.start = (u64)m.BaseAddress;
    out.size = m.RegionSize;
    memcpy((void *)buf, &out, sizeof out);
    return ok(sizeof out);
}

static Ret process_info(u32 call, u32 pid, u32 flavor, u64 arg, u64 buf, u32 size)
{
    if (call == 15) task->dyld_info = buf;
    if (call == 5 || call == 8 || call == 15) return ok(0);
    lock();
    Ret r = fail(ESRCH);
    u8 b[232] = {};
    u32 n = 0;
    if (call == 1) {
        for (Task *t = K->tasks; t; t = t->next) {
            if (t->state == TASK_GONE || (flavor == 2 && t->pgid != pid) || (flavor == 6 && (!t->parent || t->parent->pid != pid))) continue;
            if (buf && n + 4 <= size) *(u32 *)(buf + n) = t->pid;
            n += 4;
        }
        unlock();
        return ok(buf ? min(n, size) : n + 80);
    }
    Task *t = task_find(pid ? pid : task->pid);
    if (call == 2 && t) {
        u32 parent = t->parent ? t->parent->pid : 0;
        u64 start[2] = {t->start / 1000000, t->start % 1000000}, id[7] = {0, 0, t->pid, parent, t->pid};
        r = fail(EINVAL);
        switch (flavor) {
        case 2: case 3: case 18: {
            u32 w[12] = {0x4000, t->state == TASK_ZOMBIE ? 5 : 2, 0, t->pid, parent, t->cred.euid, t->cred.egid, t->cred.uid, t->cred.gid, t->cred.suid, t->cred.sgid};
            memcpy(b, w, 48);
            strncpy((char *)b + 48, leaf(t), 15);
            strncpy((char *)b + 64, leaf(t), 31);
            memcpy(b + 96, &t->nfds, 4);
            memcpy(b + 100, &t->pgid, 4);
            memcpy(b + 120, start, 16);
            if (flavor == 18) memcpy(b + 136, id, 56);
            n = flavor == 2 ? 232 : flavor == 3 ? 136 : 192;
            break;
        }
        case 4: n = 96; break;
        case 11: {
            n = (u32)strlen(t->path) + 1;
            if (size >= n) memcpy((void *)buf, t->path, n), r = ok(n);
            else r = fail(ENOMEM);
            unlock();
            return r;
        }
        case 13: {
            u32 s[4] = {t->pid, parent, t->pgid, 2}, ids[7] = {0x4000, t->cred.euid, t->cred.egid, t->cred.uid, t->cred.gid, t->cred.suid, t->cred.sgid};
            memcpy(b, s, 16);
            strncpy((char *)b + 16, leaf(t), 15);
            memcpy(b + 32, ids, 28);
            n = 64;
            break;
        }
        case 17:
            memcpy(b, id, 56);
            n = 56;
            break;
        case 20: n = 40; break;
        case 31: {
            u32 winpid = t->winpid;
            unlock();
            return region_path(winpid, arg, buf, size);
        }
        case 30: memcpy(b, &t->platform, 4), n = 4; break;
        }
        if (n && size >= n) memcpy((void *)buf, b, n), r = ok(n);
        else if (n) r = fail(ENOMEM);
    }
    unlock();
    if (!n) tracef("proc_info %u flavor %u\n", call, flavor);
    return r;
}

static DWORD WINAPI start_thread(void *p)
{
    Cpu *c = p;
    self = (Thread *)c->ex_addr;
    c->ex_addr = 0;
    self->wintid = GetCurrentThreadId();
    run(c);
    return 0;
}

static Ret thread_create(u64 func, u64 arg, u64 stack, u64 pthread, u32 flags)
{
    Cpu *c = _aligned_malloc(sizeof *c, 64);
    memset(c, 0, sizeof *c);
    lock();
    Thread *t = thread_new(task);
    t->pthread = pthread;
    t->sigmask = self->sigmask;
    u32 port = give_right(task, t->self, RIGHT_SEND);
    unlock();
    c->pc = starts.start;
    c->x[0] = pthread;
    c->x[1] = port;
    c->x[2] = func;
    c->x[3] = arg;
    c->x[4] = stack;
    c->x[5] = (flags & ~0x20000000u) | 0x10000000;
    c->x[31] = stack;
    c->tpidrro = pthread + starts.tsd;
    if (starts.port) *(u64 *)(c->tpidrro + starts.port) = port;
    c->ex_addr = (u64)t;
    HANDLE h = CreateThread(nullptr, 1 << 20, start_thread, c, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) return fail(EAGAIN);
    CloseHandle(h);
    return ok(pthread);
}

static Ret thread_finish(Cpu *c, u64 stack, u64 size, u32 port, u32 sem)
{
    if (size) vm_unmap(stack, size);
    lock();
    if (port) drop_entry(task, port, RIGHT_SEND, -1);
    unlock();
    if (sem) mach_trap(c, 33, &(u64){sem});
    thread_end();
    _aligned_free(c);
    ExitThread(0);
}

u64 wall_time(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return (((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) - 116444736000000000) * 100;
}

static Ret time_of_day(u64 tv, u64 zone, u64 mach)
{
    u64 us = wall_time() / 1000;
    if (tv) {
        *(u64 *)tv = us / 1000000;
        *(u32 *)(tv + 8) = (u32)(us % 1000000);
    }
    if (zone) memset((void *)zone, 0, 8);
    if (mach) *(u64 *)mach = mach_ticks();
    return ok(0);
}

static Ret rlimit(u32 which, u64 out)
{
    u64 v[2] = {~0ull >> 1, ~0ull >> 1};
    which &= 0xFFF;
    if (which == 3) v[0] = 8 << 20, v[1] = 64 << 20;
    if (which == 8) v[0] = FDS;
    if (which == 7) v[0] = v[1] = 4000;
    memcpy((void *)out, v, 16);
    return ok(0);
}

static Ret usage(u64 out)
{
    FILETIME t[4];
    GetProcessTimes(GetCurrentProcess(), t, t + 1, t + 2, t + 3);
    u64 k = ((u64)t[2].dwHighDateTime << 32 | t[2].dwLowDateTime) / 10, u = ((u64)t[3].dwHighDateTime << 32 | t[3].dwLowDateTime) / 10;
    u64 v[18] = {u / 1000000, u % 1000000, k / 1000000, k % 1000000, 64 << 20};
    memcpy((void *)out, v, 144);
    return ok(0);
}

enum { WORK_DESTROY = 2, WORK_NOTIFY, WORK_CREATE, WORK_JOIN, WORK_FLAGS = 9, WORK_NAME, WORK_LOAD, WORK_JOINABLE = 1 };

static Ret work_interval(u32 op, u64 id, u64 arg)
{
    struct { u64 id; u32 port, flags; } *w = (void *)arg;
    if (op == WORK_DESTROY || op == WORK_NOTIFY) return ok(0);
    lock();
    Entry *e = op == WORK_CREATE ? nullptr : entry_of(task, (u32)id);
    const Port *p = e && e->port->kind == PORT_WORK ? e->port : nullptr;
    i32 err = op == WORK_CREATE || p ? 0 : EINVAL;
    if (op == WORK_CREATE) {
        w->id = ++K->intervals;
        if (w->flags & WORK_JOINABLE) w->port = give_right(task, port_new(PORT_WORK, 1ull << 32 | w->flags), RIGHT_SEND);
    } else if (p && op == WORK_FLAGS) {
        w->flags = (u32)p->object;
    } else if (op != WORK_JOIN && op != WORK_NAME && op != WORK_LOAD) {
        err = ENOTSUP;
    }
    unlock();
    return op == WORK_JOIN && !id ? ok(0) : (Ret){.err = err};
}

Ret bsd_call(Cpu *c, u32 n, const u64 *a)
{
    bool known = true;
    Ret r = file_call(n, a, &known);
    if (known) return r;
    if (known = true, r = sync_call(n, a, &known), known) return r;
    if (known = true, r = event_call(c, n, a, &known), known) return r;
    if (known = true, r = pool_call(c, n, a, &known), known) return r;
    if (known = true, r = sock_call(n, a, &known), known) return r;
    if (known = true, r = signal_call(c, n, a, &known), known) return r;
    if (known = true, r = task_call(c, n, a, &known), known) return r;
    switch (n) {
    case 286: if (a[0]) *(u32 *)a[0] = 501, *(u32 *)a[1] = 20; return fail(ESRCH);
    case 24: return ok(task->cred.uid);
    case 25: return ok(task->cred.euid);
    case 47: return ok(task->cred.gid);
    case 43: return ok(task->cred.egid);
    case 23: case 181: case 183: case 182: case 126: case 127: return change_ids(n, a);
    case 79: if (a[0]) *(u32 *)a[1] = task->cred.gid; return ok(1);
    case 80: case 243: return ok(0);
    case 351: case 353: case 354: case 355: case 356: case 357: case 358: return audit_call(n, a);
    case 428: case 432: {
        lock();
        const Task *t = n == 428 ? task : K->tasks;
        while (t && n == 432 && t->cred.asid != (u32)a[0]) t = t->next;
        u32 name = t ? give_right(task, session_port(&t->cred), RIGHT_SEND) : 0;
        unlock();
        if (!t) return fail(EINVAL);
        if (n == 428) return ok(name);
        *(u32 *)a[1] = name;
        return ok(0);
    }
    case 429: {
        lock();
        Entry *e = entry_of(task, (u32)a[0]);
        bool found = e && e->port->kind == PORT_SESSION;
        if (found) session_join(&task->cred, e->port);
        unlock();
        return found ? ok(task->cred.asid) : fail(EINVAL);
    }
    case 430: {
        File *f = file_get((i32)a[0]);
        if (!f) return fail(EBADF);
        f = file_export(f);
        lock();
        *(u32 *)a[1] = give_right(task, port_new(PORT_FILE, (u64)f), RIGHT_SEND);
        unlock();
        return ok(0);
    }
    case 431: {
        lock();
        Entry *e = entry_of(task, (u32)a[0]);
        File *f = e && e->port->kind == PORT_FILE ? (File *)e->port->object : nullptr;
        if (f) f->refs++;
        unlock();
        if (!f) return fail(EINVAL);
        i32 fd = fd_add(file_import(f), true, 0);
        lock();
        file_drop(f);
        unlock();
        return fd < 0 ? fail(EMFILE) : ok((u32)fd);
    }
    case 75: return a[2] == 11 && !vm_zero(a[0], a[1]) ? fail(EPERM) : ok(0);
    case 65: case 78: case 203: case 204: case 324: case 325: return ok(0);
    case 73: return vm_unmap(a[0], a[1]) ? fail(EINVAL) : ok(0);
    case 74: return vm_protect(a[0], a[1], (u32)a[2] & 7) ? fail(ENOMEM) : ok(0);
    case 96: case 100: return ok(0);
    case 116: return time_of_day(a[0], a[1], a[2]);
    case 117: return usage(a[1]);
    case 169: case 170: return sign_call((u32)a[0], (u32)a[1], a[2], a[3]);
    case 194: return rlimit((u32)a[0], a[1]);
    case 195: return ok(0);
    case 197: return map(a[0], a[1], (u32)a[2], (u32)a[3], (i32)a[4], a[5]);
    case 202: return sysctl((const u32 *)a[0], (u32)a[1], a[2], a[3], a[4], a[5]);
    case 274: {
        const Node *d = node_named((const char *)a[0], a[1]);
        if (d) return give_node(d, a[2], a[3]);
        tracef("sysctl %.*s is missing\n", (int)a[1], (const char *)a[0]);
        return fail(ENOENT);
    }
    case 294: if (a[0] + 1 > 1) *(u64 *)a[0] = cache_base; return ok(0);
    case 327: return ok(0);
    case 89: return ok(FDS);
    case 322: return io_policy((u32)a[0], (u32 *)a[1]);
    case 545: return process_info((u32)a[0], (u32)a[1], (u32)a[2], a[5], a[6], (u32)a[7]);
    case 26: return do_ptrace((u32)a[0], (u32)a[1], a[2], (u32)a[3]);
    case 36: case 180: case 440: case 445: case 446: case 454: case 444: case 530: case 535: case 552: return ok(0);
    case 49: strncpy((char *)a[0], task->login, a[1]); return ok(0);
    case 50: strncpy(task->login, (const char *)a[0], sizeof task->login - 1); return ok(0);
    case 293:
        if (a[0] & 2) {
            lock();
            sleep_on(&K->directory, FOREVER);
            unlock();
            return fail(EINTR);
        }
        return ok(0);
    case 142: memcpy((void *)a[0], "\x3E\x1E\x5D\x0C\x27\xA3\x4B\x0E\x9C\x55Quince", 16); return ok(0);
    case 458: return coalition((u32)a[0], (u64 *)a[1], (u32)a[2]);
    case 459: return ok(0);
    case 494: return fail(ESRCH);
    case 334: case 423: {
        i32 e = semaphore_sleep((u32)a[0], (u32)a[1], a[2], a[3], (i64)a[4], (u32)a[5]);
        return e ? fail(e) : ok(0);
    }
    case 336: return process_info((u32)a[0], (u32)a[1], (u32)a[2], a[3], a[4], (u32)a[5]);
    case 360: return thread_create(a[0], a[1], a[2], a[3], (u32)a[4]);
    case 361: return thread_finish(c, a[0], a[1], (u32)a[2], (u32)a[3]);
    case 366: {
        starts = (Starts){a[0], a[1], (u32)a[2], 0, 0};
        if (a[3] && a[4] >= 48) {
            u8 *d = (u8 *)a[3];
            u64 qos = 0x10FF, hint = 0x16F000000000;
            starts.tsd = rd32(d + 24);
            starts.port = rd32(d + 32);
            memcpy(d + 16, &qos, 8);
            memcpy(d + 36, &hint, 8);
            *(u32 *)(d + 44) = 0x100 | 3;
        }
        return ok(0x400000DF);
    }
    case 372: return ok(self->tid);
    case 381: {
        constexpr u32 CONTAINER_PATH = 4, ISSUE = 5, QUARANTINE_PATH = 0x50, QUARANTINE_FD = 0x52, QUARANTINE_MOUNT = 0x58;
        const char *policy = (const char *)a[0];
        if (!strcmp(policy, "AMFI") && a[1] == 0x5A) {
            *(u64 *)((u64 *)a[2])[1] = 0x1FF;
            return ok(0);
        }
        if (!strcmp(policy, "Sandbox") && a[1] == CONTAINER_PATH) return fail(ENOENT);
        if (!strcmp(policy, "Sandbox") && a[1] == ISSUE) {
            const u64 *v = (const u64 *)a[2];
            snprintf((char *)v[4], 16368, "quince;%s;%s", (const char *)v[0], v[2] ? (const char *)v[2] : "");
            return ok(0);
        }
        if (!strcmp(policy, "Quarantine") && (a[1] == QUARANTINE_PATH || a[1] == QUARANTINE_FD || a[1] == QUARANTINE_MOUNT)) return fail(ENOATTR);
        if (!strcmp(policy, "Sandbox") || !strcmp(policy, "Quarantine")) return ok(0);
        tracef("mac_syscall %s %llu\n", policy, a[1]);
        return fail(ENOSYS);
    }
    case 427: {
        char real[1024];
        i32 err = vfs_by_id(a[3], real, sizeof real);
        if (err) return fail(err);
        u64 size = strlen(real) + 2;
        if (size > a[1]) return fail(ENOSPC);
        snprintf((char *)a[0], a[1], "/%s", real);
        return ok(size);
    }
    case 38: return fail(ENOSYS);
    case 483: {
        constexpr u32 allowed = 0x6F;
        u32 *v = (u32 *)a[1];
        if (!a[0]) return *v & ~allowed ? fail(EPERM) : ok(0);
        *v = allowed;
        return ok(0);
    }
    case 478: return ok(0);
    case 479: {
        char path[64];
        snprintf(path, sizeof path, "/.vol/%u/%llu", *(const u32 *)a[0], *(const u64 *)a[1]);
        return do_open(AT_FDCWD, path, (u32)a[2], 0);
    }
    case 499: return work_interval((u32)a[0], a[1], a[2]);
    case 501: return path_open();
    case 502: return path_act(a);
    case 500: return file_random(a[0], a[1]);
    case 521: tracef("abort: %s\n", (const char *)a[4]); dump(c); task_exit(6);
    case 550: return map_with_linking((const u8 *)a[0], (u32)a[1], (const u8 *)a[2], (u32)a[3]);
    }
    tracef("[%u] %s (%u) is missing\n", task->pid, call_name(n), n);
    return fail(ENOSYS);
}
