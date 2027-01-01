#include "file.h"

NTSYSAPI NTSTATUS NTAPI RtlWaitOnAddress(const volatile void *, const void *, SIZE_T, LARGE_INTEGER *);
NTSYSAPI void NTAPI RtlWakeAddressSingle(const void *);
NTSYSAPI void NTAPI RtlWakeAddressAll(const void *);

static u64 thread_start, worker_start;
static u32 pthread_size, tsd_offset;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

enum { NUM, NUM64, STR, TIME };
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
    {"kern.osversion", "26D5", 0, STR, 1, 65},
    {"kern.boottime", nullptr, 0, TIME, 1, 21},
    {"kern.safeboot", nullptr, 0, NUM, 1, 66},
    {"kern.osproductversion", "27.3.1", 0, STR},
    {"kern.osproductversioncompat", "27.3.1", 0, STR},
    {"kern.osvariant_status", nullptr, 0x70000000AAAAAAAA, NUM64},
    {"kern.secure_kernel", nullptr, 0, NUM},
    {"kern.hv_support", nullptr, 0, NUM},
    {"kern.hv_vmm_present", nullptr, 0, NUM},
    {"kern.willshutdown", nullptr, 0, NUM},
    {"kern.bootargs", "", 0, STR},
    {"kern.tcsm_available", nullptr, 0, NUM},
    {"kern.tcsm_enable", nullptr, 0, NUM},
    {"kern.singleuser", nullptr, 0, NUM},
    {"kern.iossupportversion", "27.3", 0, STR},
    {"kern.development", nullptr, 0, NUM},
    {"kern.ostypecode", nullptr, 0, NUM},
    {"vm.malloc_ranges", nullptr, 0, NUM},
    {"security.mac.lockdown_mode_state", nullptr, 0, NUM},
    {"sysctl.proc_translated", nullptr, 0, NUM},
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
    {"hw.tbfrequency", nullptr, 1000000000, NUM64},
    {"hw.memsize", nullptr, ~0ull - 1, NUM64, 6, 24},
    {"hw.memsize_usable", nullptr, ~0ull - 1, NUM64},
    {"hw.targettype", "J274", 0, STR},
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

static Ret process_args(u64 old, u64 len)
{
    extern u64 arg_lo, arg_hi;
    extern u32 arg_count;
    static u8 buf[1 << 18];
    u64 n = 4, path = (strlen(exec_path) + 8) & ~7ull, strings = min(arg_hi - arg_lo, sizeof buf - path - 4);
    if (!old) return give(0, len, nullptr, strings + path + 4);
    memset(buf, 0, 4 + path);
    memcpy(buf, &arg_count, 4);
    strcpy((char *)buf + 4, exec_path);
    n += path;
    memcpy(buf + n, (void *)arg_lo, strings);
    return give(old, len, buf, n + strings);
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
    if (n == 2 && mib[0] == 0x7000) return give_node(&nodes[mib[1]], old, len);
    if (n == 2 && mib[0] == 1 && mib[1] == 59) return give(old, len, &(u64){ARENA_HI - (56 << 20)}, 8);
    if (n == 3 && mib[0] == 1 && (mib[1] == 49 || mib[1] == 38)) return mib[2] == task->pid ? process_args(old, len) : fail(EINVAL);
    if (n == 4 && mib[0] == 1 && mib[1] == 14) {
        u8 k[648] = {};
        memcpy(k + 40, &task->pid, 4);
        k[36] = 2;
        memcpy(k + 560, &task->ppid, 4);
        const char *leaf = strrchr(exec_path, '/');
        strncpy((char *)k + 243, leaf ? leaf + 1 : exec_path, 16);
        return give(old, len, k, sizeof k);
    }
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

static Ret code_sign(u32 op, u64 buf, u64 size)
{
    switch (op) {
    case 0: *(u32 *)buf = 0x26000001 | 0x200 | 0x4000000; return ok(0);
    case 5: memset((void *)buf, 0x51, min(size, 20ull)); return ok(0);
    case 17: if (buf) *(u32 *)buf = 1; return ok(0);
    case 7: case 10: case 11: case 14: case 16: return fail(ENOENT);
    }
    return op == 1 || op == 2 || op == 3 || op == 8 || op == 9 || op == 12 ? ok(0) : fail(EINVAL);
}

static Ret process_info(u32 call, u32 pid, u32 flavor, u64 arg, u64 buf, u32 size)
{
    (void)arg;
    if (call == 2 && pid != task->pid && pid) return fail(ESRCH);
    if (call == 2) {
        if (flavor == 11) {
            u32 n = (u32)strlen(exec_path) + 1;
            if (size < n) return fail(ENOMEM);
            memcpy((void *)buf, exec_path, n);
            return ok(n);
        }
        if (flavor == 3 || flavor == 13) {
            u8 b[136] = {};
            u32 w[10] = {0x4000, 2, 0, task->pid, task->ppid, 501, 20, 501, 20, 501};
            memcpy(b, w, 40);
            const char *leaf = strrchr(exec_path, '/');
            strncpy((char *)b + 48, leaf ? leaf + 1 : exec_path, 15);
            strncpy((char *)b + 64, leaf ? leaf + 1 : exec_path, 31);
            u32 n = min(size, 136u);
            if (flavor == 13) {
                u32 s[8] = {task->pid, task->ppid, task->pid, 2};
                u8 o[64] = {};
                memcpy(o, s, 16);
                strncpy((char *)o + 16, leaf ? leaf + 1 : exec_path, 15);
                n = min(size, 64u);
                memcpy((void *)buf, o, n);
                return ok(n);
            }
            memcpy((void *)buf, b, n);
            return ok(n);
        }
        if (flavor == 17) {
            memset((void *)buf, 0, size);
            return ok(size);
        }
    }
    if (call == 5 || call == 8 || call == 15) return ok(0);
    tracef("proc_info %u flavor %u\n", call, flavor);
    return fail(EINVAL);
}

static DWORD WINAPI start_thread(void *p)
{
    Cpu *c = p;
    self = (Thread *)c->ex_addr;
    c->ex_addr = 0;
    run(c);
    return 0;
}

static Ret thread_create(u64 func, u64 arg, u64 stack, u64 pthread, u32 flags)
{
    Cpu *c = _aligned_malloc(sizeof *c, 64);
    memset(c, 0, sizeof *c);
    lock();
    Thread *t = thread_new();
    t->pthread = pthread;
    u32 port = give_right(task, t->self, RIGHT_SEND);
    unlock();
    c->pc = thread_start;
    c->x[0] = pthread;
    c->x[1] = port;
    c->x[2] = func;
    c->x[3] = arg;
    c->x[4] = stack;
    c->x[5] = (flags & ~0x20000000u) | 0x10000000;
    c->x[31] = stack;
    c->tpidrro = pthread + tsd_offset;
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

static Ret address_wait(u32 op, u64 at, u64 value, u64 ns, u64 value2)
{
    (void)value2;
    u32 kind = op & 0xFF;
    u64 size = kind >= 4 ? 8 : 4;
    LARGE_INTEGER t = {.QuadPart = -(i64)((ns + 99) / 100)};
    NTSTATUS st = RtlWaitOnAddress((void *)at, &value, size, ns ? &t : nullptr);
    i32 err = st == STATUS_TIMEOUT ? ETIMEDOUT : 0;
    if (!err) return ok(0);
    return op & 0x1000000 ? ok((u64)-(i64)err) : fail(err);
}

static Ret address_wake(u32 op, u64 at)
{
    if (op & 0x100) RtlWakeAddressAll((void *)at);
    else RtlWakeAddressSingle((void *)at);
    return ok(0);
}

static Ret time_of_day(u64 tv, u64 zone, u64 mach)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    u64 us = ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10 - 11644473600000000;
    if (tv) {
        *(u64 *)tv = us / 1000000;
        *(u32 *)(tv + 8) = (u32)(us % 1000000);
    }
    if (zone) memset((void *)zone, 0, 8);
    if (mach) *(u64 *)mach = mach_time();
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

Ret bsd_call(Cpu *c, u32 n, const u64 *a)
{
    bool known = true;
    Ret r = file_call(n, a, &known);
    if (known) return r;
    switch (n) {
    case 1:
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), (UINT)a[0] & 255);
        return ok(0);
    case 20: return ok(task->pid);
    case 39: return ok(task->ppid);
    case 24: case 25: return ok(501);
    case 43: case 47: return ok(20);
    case 79: if (a[0]) *(u32 *)a[1] = 20; return ok(1);
    case 81: case 151: case 310: return ok(task->pid);
    case 82: case 147: return ok(task->pid);
    case 37: case 328: return a[1] ? fail(ESRCH) : ok(0);
    case 46: case 48: case 53: case 329: return n != 53 && a[1] ? ok(0) : ok(0);
    case 52: return ok(0);
    case 65: case 75: case 78: case 203: case 204: case 324: case 325: return ok(0);
    case 73: return vm_unmap(a[0], a[1]) ? fail(EINVAL) : ok(0);
    case 74: return vm_protect(a[0], a[1], (u32)a[2] & 7) ? fail(ENOMEM) : ok(0);
    case 96: case 100: return ok(0);
    case 116: return time_of_day(a[0], a[1], a[2]);
    case 117: return usage(a[1]);
    case 169: case 170: return code_sign((u32)a[1], a[2], a[3]);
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
    case 336: return process_info((u32)a[0], (u32)a[1], (u32)a[2], a[3], a[4], (u32)a[5]);
    case 360: return thread_create(a[0], a[1], a[2], a[3], (u32)a[4]);
    case 361: return thread_finish(c, a[0], a[1], (u32)a[2], (u32)a[3]);
    case 366: {
        thread_start = a[0];
        worker_start = a[1];
        pthread_size = (u32)a[2];
        if (a[3] && a[4] >= 48) {
            u8 *d = (u8 *)a[3];
            u64 qos = 0x10FF, hint = 0x16F000000000;
            tsd_offset = rd32(d + 24);
            memcpy(d + 16, &qos, 8);
            memcpy(d + 36, &hint, 8);
            *(u32 *)(d + 44) = 0x100 | 3;
        }
        return ok(0x400000DF);
    }
    case 372: return ok(self->tid);
    case 381: {
        const char *policy = (const char *)a[0];
        if (!strcmp(policy, "AMFI") && a[1] == 0x5A) {
            *(u64 *)((u64 *)a[2])[1] = 0x1FF;
            return ok(0);
        }
        if (!strcmp(policy, "Sandbox")) return ok(0);
        tracef("mac_syscall %s %llu\n", policy, a[1]);
        return fail(ENOSYS);
    }
    case 427: {
        snprintf((char *)a[0], a[1], "%s", exec_path);
        return fail(ENOENT);
    }
    case 38: return fail(ENOSYS);
    case 483: return fail(EPERM);
    case 478: return ok(0);
    case 500: return file_random(a[0], a[1]);
    case 515: return address_wait((u32)a[0], a[1], a[2], (u32)a[3] * 1000ull, 0);
    case 544: return address_wait((u32)a[0], a[1], a[2], a[3], a[4]);
    case 516: return address_wake((u32)a[0], a[1]);
    case 521: tracef("abort: %s\n", (const char *)a[4]); dump(c); fflush(stdout); TerminateProcess(GetCurrentProcess(), 134);
    case 550: return map_with_linking((const u8 *)a[0], (u32)a[1], (const u8 *)a[2], (u32)a[3]);
    }
    tracef("[%u] %s (%u) is missing\n", task->pid, call_name(n), n);
    return fail(ENOSYS);
}
