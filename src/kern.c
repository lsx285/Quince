#include "kern.h"
#include "file.h"
#include <bcrypt.h>


Task *task;
thread_local Thread *self;
static HANDLE events[THREADS];
static wchar_t prefix[32];

enum { MAGIC = 0x51434E31, CHUNK = 1 << 20 };

static u64 clock_scale;
u64 tick_scale;

static void clock_open(void)
{
    i32 r[4];
    __cpuidex(r, 0x15, 0);
    if (!r[0] || !r[1] || !r[2]) die("the processor does not report its clock rate");
    u64 rest;
    __asm__("divq %2" : "=a"(clock_scale), "=d"(rest) : "r"((u64)r[1] * r[2]), "a"(0ull), "d"((u64)r[0] * 1000000000) : "cc");
    tick_scale = clock_scale / 125 * 3 + clock_scale % 125 * 3 / 125;
}

u64 mach_time(void) { return __umulh(__rdtsc(), clock_scale); }
u64 mach_ticks(void) { return __umulh(__rdtsc(), tick_scale); }

static bool owner_gone(u32 tid)
{
    HANDLE h = OpenThread(SYNCHRONIZE, FALSE, tid);
    bool gone = h ? WaitForSingleObject(h, 0) == WAIT_OBJECT_0 : GetLastError() == ERROR_INVALID_PARAMETER;
    if (h) CloseHandle(h);
    return gone;
}

void lock(void)
{
    u32 me = GetCurrentThreadId(), owner;
    for (u32 n = 1; (owner = (u32)_InterlockedCompareExchange((volatile long *)&K->lock, (long)me, 0)); n++) {
        if (n % 1024 == 0 && owner_gone(owner) && (u32)_InterlockedCompareExchange((volatile long *)&K->lock, (long)me, (long)owner) == owner) return;
        for (u32 i = 0; K->lock && i < 200; i++) _mm_pause();
        if (K->lock) SwitchToThread();
    }
}

void unlock(void) { _InterlockedExchange((volatile long *)&K->lock, 0); }

bool lock_held(void) { return K->lock == GetCurrentThreadId(); }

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

static void unchain(Thread *t)
{
    Thread **slot = channel(t->chan);
    while (*slot != t) slot = &(*slot)->chan_next;
    *slot = t->chan_next;
    t->chan = nullptr;
}

static HANDLE event_of(const Thread *t)
{
    HANDLE *h = &events[t->slot];
    if (!*h) {
        wchar_t name[64];
        swprintf(name, countof(name), L"%ls-%u", prefix, t->slot);
        if (!(*h = CreateEventW(nullptr, FALSE, FALSE, name))) die("cannot create an event (%lu)", GetLastError());
    }
    return *h;
}

HANDLE frame_event(Display d)
{
    static HANDLE all[DISPLAYS];
    HANDLE h = all[d];
    if (!h) {
        wchar_t name[64];
        swprintf(name, countof(name), L"%ls-frame-%u", prefix, d);
        if (!(h = CreateEventW(nullptr, FALSE, FALSE, name))) die("cannot create an event (%lu)", GetLastError());
    }
    return all[d] = h;
}

static void release(Thread *t) { SetEvent(event_of(t)); }

void interrupt(Thread *t)
{
    if (!t->chan) return;
    unchain(t);
    t->interrupted = true;
    release(t);
}

static NTSTATUS wait_until(HANDLE event, u64 deadline)
{
    static thread_local HANDLE timer;
    u64 now = mach_time();
    LARGE_INTEGER wait = {.QuadPart = deadline > now ? -(i64)((deadline - now + 99) / 100) : 0};
    if (!wait.QuadPart || deadline - now > 1000000000) return NtWaitForSingleObject(event, FALSE, &wait);
    if (!timer && !(timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS))) die("cannot create a timer (%lu)", GetLastError());
    SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE);
    DWORD r = WaitForMultipleObjects(2, (HANDLE[]){event, timer}, FALSE, INFINITE);
    return r == WAIT_OBJECT_0 ? 0 : STATUS_TIMEOUT;
}

i32 sleep_on(const void *chan, u64 deadline)
{
    Thread *t = self, **slot = channel(chan);
    if (signal_due(t)) return EINTR;
    while (*slot) slot = &(*slot)->chan_next;
    *slot = t;
    t->chan_next = nullptr;
    t->chan = chan;
    bool active = t->active;
    if (active) {
        t->task->pool.nactive--;
        pool_kick(t->task);
    }
    HANDLE event = event_of(t);
    unlock();
    NTSTATUS st = deadline == FOREVER ? NtWaitForSingleObject(event, FALSE, nullptr) : wait_until(event, deadline);
    lock();
    i32 err = 0;
    if (st == STATUS_TIMEOUT) {
        if (t->chan) {
            unchain(t);
            err = ETIMEDOUT;
        } else {
            unlock();
            WaitForSingleObject(event, INFINITE);
            lock();
        }
    }
    if (active) t->task->pool.nactive++;
    if (t->interrupted) {
        t->interrupted = false;
        err = EINTR;
    }
    return err;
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
        release(t);
        any = true;
        if (!all) break;
    }
    return any;
}

u32 sleepers(const void *chan)
{
    u32 n = 0;
    for (Thread *t = *channel(chan); t; t = t->chan_next) n += t->chan == chan;
    return n;
}

bool wake_all(const void *chan) { return wake(chan, true); }
bool wake_one(const void *chan) { return wake(chan, false); }

bool wake_thread(Thread *t, const void *chan)
{
    if (t->chan != chan) return false;
    unchain(t);
    release(t);
    return true;
}

Thread *thread_alloc(Task *t)
{
    u32 i = 0;
    while (i < countof(K->slots) && !~K->slots[i]) i++;
    if (i == countof(K->slots)) die("too many threads");
    Thread *h = kalloc(sizeof *h);
    h->slot = i * 64 + (u32)_tzcnt_u64(~K->slots[i]);
    K->slots[i] |= 1ull << (h->slot & 63);
    h->task = t;
    ResetEvent(event_of(h));
    return h;
}

void thread_drop(Thread *t)
{
    if (t->chan) unchain(t);
    K->slots[t->slot / 64] &= ~(1ull << (t->slot & 63));
    kfree(t, sizeof *t);
}

Thread *thread_new(Task *t)
{
    Thread *h = thread_alloc(t);
    h->tid = ++K->next_tid;
    h->self = port_new(PORT_THREAD, (u64)h);
    h->next = t->threads;
    t->threads = h;
    return h;
}

static void thread_free(Thread *t)
{
    Thread **p = &t->task->threads;
    while (*p != t) p = &(*p)->next;
    *p = t->next;
    pool_exit(t);
    t->self->object = 0;
    for (u32 i = 0; i < countof(t->special); i++)
        if (t->special[i]) drop_right(t->special[i], MOVE_SEND);
    if (t->reply) port_unref(t->reply);
    port_destroy(t->self);
    thread_drop(t);
}

void thread_end(void)
{
    lock();
    thread_free(self);
    unlock();
    self = nullptr;
}

void kernel_open(void)
{
    wchar_t name[64], dir[MAX_PATH];
    vfs_root(dir);
    clock_open();
    u32 h = 2166136261;
    for (wchar_t *p = dir; *p; p++) h = (h ^ towlower(*p)) * 16777619;
    swprintf(name, countof(name), L"Local\\Quince-%08x", h);
    HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, KERNEL_SIZE >> 32, (u32)KERNEL_SIZE, name);
    if (!s || !MapViewOfFileEx(s, FILE_MAP_ALL_ACCESS, 0, 0, 0, (void *)KERNEL_BASE)) die("cannot map kernel memory (%lu)", GetLastError());
    if (!VirtualAlloc((void *)KERNEL_BASE, CHUNK, MEM_COMMIT, PAGE_READWRITE)) die("cannot commit kernel memory (%lu)", GetLastError());
    swprintf(prefix, countof(prefix), L"Local\\Quince-%08x", h);
    lock();
    if (K->magic != MAGIC) {
        *K = (Kernel){.lock = K->lock};
        K->used = (sizeof(Kernel) + 4095) & ~4095ull;
        K->committed = CHUNK;
        K->next_pid = 0;
        K->next_tid = 1000;
        K->host = port_new(PORT_HOST, 0);
        K->host_priv = port_new(PORT_HOST, 1);
        u16 id[8];
        BCryptGenRandom(nullptr, (u8 *)id, sizeof id, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        snprintf(K->boot_id, sizeof K->boot_id, "%04X%04X-%04X-4%03X-A%03X-%04X%04X%04X", id[0], id[1], id[2], id[3] & 0xFFF, id[4] & 0xFFF, id[5], id[6], id[7]);
        K->io_main = port_new(PORT_IOMAIN, 0);
        K->clock[0] = port_new(PORT_CLOCK, 0);
        K->clock[1] = port_new(PORT_CLOCK, 1);
        K->kernel = task_new(nullptr);
        strcpy(K->kernel->path, "kernel_task");
        K->next_pid = 1;
        K->magic = MAGIC;
    }
    unlock();
}

void set_port(Port **at, Port *p)
{
    if (p) port_ref(p), p->srights++;
    if (*at) drop_right(*at, MOVE_SEND);
    *at = p;
}

Task *task_new(Task *parent)
{
    Task *t = kalloc(sizeof *t);
    t->pid = K->next_pid++;
    t->parent = parent;
    t->start = mach_time();
    t->cap = NAMES;
    t->names = kalloc(NAMES * sizeof(Entry));
    t->self = port_new(PORT_TASK, (u64)t);
    t->nfds = 64;
    t->fds = kalloc(t->nfds * sizeof(Fd));
    t->umask = 022;
    t->pgid = t->sid = t->pid;
    give_right(t, t->self, RIGHT_SEND);
    if (parent) {
        t->pgid = parent->pgid;
        t->sid = parent->sid;
        t->umask = parent->umask;
        memcpy(t->io_policy, parent->io_policy, sizeof t->io_policy);
        t->cred = parent->cred;
        t->log = parent->log;
        t->traced = parent->traced;
        strcpy(t->cwd, parent == task ? work_dir() : parent->cwd);
        memcpy(t->login, parent->login, sizeof t->login);
        set_port(&t->special[4], parent->special[4]);
        for (u32 i = 0; i < countof(t->registered); i++) set_port(&t->registered[i], parent->registered[i]);
    }
    t->next = K->tasks;
    K->tasks = t;
    return t;
}

Task *task_find(u32 pid)
{
    Task *t = K->tasks;
    while (t && t->pid != pid) t = t->next;
    return t;
}

void task_cleanup(Task *t, u32 status)
{
    if (K->console == t) K->console = nullptr;
    sync_forget(t);
    remote_end(t);
    tracer_gone(t);
    handlers_free(t);
    if (t->controller) {
        thread_drop(t->controller);
        t->controller = nullptr;
    }
    while (t->threads) thread_free(t->threads);
    for (u32 i = 0; i < t->nfds; i++)
        if (t->fds[i].f) file_drop(t->fds[i].f);
    locks_drop(0, t);
    kfree(t->fds, t->nfds * sizeof(Fd));
    t->fds = nullptr;
    t->nfds = 0;
    names_free(t);
    for (u32 i = 0; i < countof(t->special); i++)
        if (t->special[i]) drop_right(t->special[i], MOVE_SEND), t->special[i] = nullptr;
    for (u32 i = 0; i < countof(t->registered); i++)
        if (t->registered[i]) drop_right(t->registered[i], MOVE_SEND), t->registered[i] = nullptr;
    t->self->object = 0;
    port_destroy(t->self);
    t->self = nullptr;
    if (t->args) kfree(t->args, t->args_size), t->args = nullptr;
    for (Task *c = K->tasks; c; c = c->next)
        if (c->parent == t) {
            c->parent = K->init && K->init != t ? K->init : K->kernel;
            if (c->state == TASK_ZOMBIE) wake_all(&c->parent->state);
        }
    t->status = status;
    t->state = TASK_ZOMBIE;
    notes_fire(t->notes, NOTE_EXIT);
    note_detach_all(&t->notes);
    wake_all(&t->status);
    if (t->parent) {
        signal_task(t->parent, 20, nullptr);
        wake_all(&t->parent->state);
    }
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
void kernel_lock(void) { lock(); }
void kernel_unlock(void) { unlock(); }
void unlock_if_held(void)
{
    if (lock_held()) unlock();
}
