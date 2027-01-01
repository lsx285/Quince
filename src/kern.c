#include "kern.h"
#include "errno.h"

NTSYSAPI NTSTATUS NTAPI NtCreateKeyedEvent(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, ULONG);
NTSYSAPI NTSTATUS NTAPI NtWaitForKeyedEvent(HANDLE, void *, BOOLEAN, LARGE_INTEGER *);
NTSYSAPI NTSTATUS NTAPI NtReleaseKeyedEvent(HANDLE, void *, BOOLEAN, LARGE_INTEGER *);

Task *task;
thread_local Thread *self;
static HANDLE keyed;

enum { MAGIC = 0x51434E31, CHUNK = 1 << 20 };

u64 mach_time(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (u64)t.QuadPart * 100;
}

void lock(void)
{
    while (_InterlockedExchange((volatile long *)&K->lock, 1))
        for (u32 n = 0; K->lock; n++) {
            if (n < 200) _mm_pause();
            else SwitchToThread();
        }
}

void unlock(void) { _InterlockedExchange((volatile long *)&K->lock, 0); }

static u32 size_class(u64 size) { return size <= 32 ? 5 : 64 - (u32)_lzcnt_u64(size - 1); }

void *kalloc(u64 size)
{
    u32 c = size_class(size);
    u64 *p = K->free[c];
    if (p) {
        K->free[c] = (void *)*p;
    } else {
        u64 n = 1ull << c, at = K->used;
        if (at + n > KERNEL_SIZE) die("kernel memory exhausted");
        if (at + n > K->committed) {
            u64 to = (at + n + CHUNK - 1) & ~(u64)(CHUNK - 1);
            if (!VirtualAlloc((void *)(KERNEL_BASE + K->committed), to - K->committed, MEM_COMMIT, PAGE_READWRITE)) die("cannot grow kernel memory (%lu)", GetLastError());
            K->committed = to;
        }
        K->used += n;
        p = (u64 *)(KERNEL_BASE + at);
    }
    return memset(p, 0, size);
}

void kfree(void *p, u64 size)
{
    u32 c = size_class(size);
    *(void **)p = K->free[c];
    K->free[c] = p;
}

static Thread **channel(const void *chan) { return &K->chan[((u64)chan >> 4) * 0x9E3779B97F4A7C15 >> 54]; }

i32 sleep_on(const void *chan, u64 deadline)
{
    Thread *t = self, **slot = channel(chan);
    while (*slot) slot = &(*slot)->chan_next;
    *slot = t;
    t->chan_next = nullptr;
    t->chan = chan;
    unlock();
    LARGE_INTEGER wait, *timeout = nullptr;
    if (deadline != FOREVER) {
        u64 now = mach_time();
        wait.QuadPart = deadline > now ? -(i64)((deadline - now + 99) / 100) : 0;
        timeout = &wait;
    }
    NTSTATUS st = NtWaitForKeyedEvent(keyed, &t->key, FALSE, timeout);
    lock();
    if (st != STATUS_TIMEOUT) return 0;
    if (!t->chan) {
        unlock();
        NtWaitForKeyedEvent(keyed, &t->key, FALSE, nullptr);
        lock();
        return 0;
    }
    for (slot = channel(chan); *slot != t;) slot = &(*slot)->chan_next;
    *slot = t->chan_next;
    t->chan = nullptr;
    return ETIMEDOUT;
}

static bool wake(const void *chan, bool all)
{
    Thread **slot = channel(chan);
    bool any = false;
    while (*slot) {
        Thread *t = *slot;
        if (t->chan != chan) {
            slot = &t->chan_next;
            continue;
        }
        *slot = t->chan_next;
        t->chan = nullptr;
        NtReleaseKeyedEvent(keyed, &t->key, FALSE, nullptr);
        any = true;
        if (!all) break;
    }
    return any;
}

void wake_all(const void *chan) { wake(chan, true); }
bool wake_one(const void *chan) { return wake(chan, false); }

Thread *thread_new(void)
{
    Thread *t = kalloc(sizeof *t);
    t->task = task;
    t->tid = ++K->next_tid;
    t->self = port_new(PORT_THREAD, (u64)t);
    t->next = task->threads;
    task->threads = t;
    return t;
}

void thread_end(void)
{
    lock();
    Thread **p = &task->threads;
    while (*p != self) p = &(*p)->next;
    *p = self->next;
    self->self->object = 0;
    port_destroy(self->self);
    kfree(self, sizeof *self);
    unlock();
    self = nullptr;
}

static void open_kernel(void)
{
    wchar_t name[64], dir[MAX_PATH];
    vfs_root(dir);
    u32 h = 2166136261;
    for (wchar_t *p = dir; *p; p++) h = (h ^ towlower(*p)) * 16777619;
    swprintf(name, countof(name), L"Local\\Quince-%08x", h);
    HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, KERNEL_SIZE >> 32, (u32)KERNEL_SIZE, name);
    if (!s || !MapViewOfFileEx(s, FILE_MAP_ALL_ACCESS, 0, 0, 0, (void *)KERNEL_BASE)) die("cannot map kernel memory (%lu)", GetLastError());
    if (!VirtualAlloc((void *)KERNEL_BASE, CHUNK, MEM_COMMIT, PAGE_READWRITE)) die("cannot commit kernel memory (%lu)", GetLastError());
    wchar_t path[80];
    swprintf(path, countof(path), L"\\Sessions\\%lu\\BaseNamedObjects\\Quince-%08x-event", WTSGetActiveConsoleSessionId(), h);
    UNICODE_STRING us = {(u16)(wcslen(path) * 2), (u16)(wcslen(path) * 2), path};
    OBJECT_ATTRIBUTES oa = {sizeof oa, nullptr, &us, OBJ_OPENIF};
    NTSTATUS st = NtCreateKeyedEvent(&keyed, GENERIC_READ | GENERIC_WRITE, &oa, 0);
    if (st < 0) die("cannot create kernel event (%lx)", st);
}

void kernel_init(const char *path)
{
    open_kernel();
    lock();
    if (K->magic != MAGIC) {
        K->used = (sizeof(Kernel) + 4095) & ~4095ull;
        K->committed = CHUNK;
        K->next_pid = 100;
        K->next_tid = 1000;
        K->host = port_new(PORT_HOST, 0);
        K->host_priv = port_new(PORT_HOST, 1);
        K->clock[0] = port_new(PORT_CLOCK, 0);
        K->clock[1] = port_new(PORT_CLOCK, 1);
        K->launchd = port_new(PORT_LAUNCHD, 0);
        K->magic = MAGIC;
    }
    task = kalloc(sizeof *task);
    task->pid = K->next_pid++;
    task->ppid = 1;
    task->winpid = GetCurrentProcessId();
    task->cap = NAMES;
    task->names = kalloc(NAMES * sizeof(Entry));
    task->self = port_new(PORT_TASK, (u64)task);
    strncpy(task->path, path, sizeof task->path - 1);
    task->next = K->tasks;
    K->tasks = task;
    give_right(task, task->self, RIGHT_SEND);
    task->special[4] = K->launchd;
    self = thread_new();
    unlock();
}

u64 boot_time(void)
{
    static u64 us;
    if (!us) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        us = ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10 - 11644473600000000 - mach_time() / 1000;
    }
    return us;
}
