#include "file.h"
#include "jit.h"
#include <psapi.h>
#include <io.h>

NTSYSAPI NTSTATUS NTAPI NtTerminateProcess(HANDLE, NTSTATUS);

enum { READY = 6, OPEN_ACT = 0, CLOSE_ACT, DUP_ACT, INHERIT_ACT, PORT_ACT, CHDIR_ACT, FCHDIR_ACT, HIDDEN = FDS - 64, SETPGROUP = 2, SETSIGDEF = 4, SETSIGMASK = 8, SETEXEC = 0x40, SUSPENDED = 0x80, SETSID = 0x400, CLOEXEC_DEFAULT = 0x4000 };

typedef struct {
    File *f;
    i32 fd;
    bool cloexec;
} Passed;

struct Job {
    Task *task, *from;
    Passed *files;
    u32 nfiles, args_size, argc, envc, acts_size, flags;
    char path[1024];
    u8 *args, *acts;
    i32 err;
    bool done, fork;
    Region *regions;
    u32 nregions, regions_size;
    Cpu cpu;
    Thread thread;
    Starts starts;
};

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static wchar_t root_dir[MAX_PATH];
static Cpu *main_cpu;

static void unlink_task(Task *t)
{
    Task **p = &K->tasks;
    while (*p != t) p = &(*p)->next;
    *p = t->next;
    kfree(t, sizeof *t);
}

_Noreturn void task_exit(u32 status)
{
    lock();
    NtTerminateProcess(nullptr, 0);
    tty_leave(task);
    task_cleanup(task, status);
    unlock();
    TerminateProcess(GetCurrentProcess(), status);
    for (;;) Sleep(INFINITE);
}

static void adopt_log(void)
{
    HANDLE h, s = OpenProcess(PROCESS_DUP_HANDLE, FALSE, K->server);
    if (!task->log || !DuplicateHandle(s, task->log, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    SetStdHandle(STD_ERROR_HANDLE, h);
    _dup2(_open_osfhandle((intptr_t)h, 0), 2);
    setvbuf(stderr, nullptr, _IONBF, 0);
    CloseHandle(s);
    trace = task->traced;
}

static DWORD WINAPI controller(void *arg)
{
    (void)arg;
    lock();
    self = thread_alloc(task);
    self->sigmask = ~0u;
    task->controller = self;
    for (;;) {
        if (task->pool.creating == 1) {
            task->pool.creating = 2;
            unlock();
            pool_create(task);
            lock();
            continue;
        }
        remote_run();
        for (Thread *t = task->threads; t; t = t->next)
            if (t->cpu && !t->chan && (jit_moved || signal_due(t) || on_hold(t))) ((Cpu *)t->cpu)->irq = 1;
        jit_moved = false;
        u64 next = pool_timers(task);
        if (task->pool.creating != 1) sleep_on(&task->control, next);
    }
}

static i32 run_actions(const u8 *p, u32 flags)
{
    bool keep[FDS] = {};
    if (p)
        for (u32 i = 0, n = rd32(p + 4); i < n; i++) {
            const u8 *a = p + 8 + i * 1040ull;
            u32 type = rd32(a);
            i32 fd = (i32)rd32(a + 4);
            Ret r = {};
            if (type == OPEN_ACT) {
                r = do_open(AT_FDCWD, (const char *)a + 14, rd32(a + 8), (u16)rd32(a + 12));
                if (!r.err && (i32)r.v0 != fd) {
                    fd_put(fd, file_get((i32)r.v0), false);
                    fd_close((i32)r.v0);
                }
                keep[fd] = true;
            } else if (type == CLOSE_ACT) {
                fd_close(fd);
            } else if (type == DUP_ACT || type == PORT_ACT) {
                File *f = file_get(fd);
                i32 to = (i32)rd32(a + 8);
                if (!f || to < 0 || to >= FDS) return EBADF;
                fd_put(to, f, false);
                keep[to] = true;
            } else if (type == INHERIT_ACT) {
                if (!file_get(fd)) return EBADF;
                task->fds[fd].cloexec = false;
                keep[fd] = true;
            } else if (type == CHDIR_ACT) {
                r = change_dir((const char *)a + 8);
            } else if (type == FCHDIR_ACT) {
                File *f = file_get(fd);
                if (!f) return EBADF;
                strcpy(task->cwd, f->path);
            }
            files_release();
            if (r.err) return r.err;
        }
    for (u32 i = 0; i < task->nfds; i++)
        if (task->fds[i].f && (task->fds[i].cloexec || (flags & CLOEXEC_DEFAULT && !keep[i]))) fd_close((i32)i);
    return 0;
}

static void finish(Job *j, i32 err)
{
    lock();
    j->err = err;
    j->done = true;
    wake_all(j);
    unlock();
}

static void take_over(Job *j)
{
    Task *t = task, *o = j->from;
    lock();
    t->pid = o->pid;
    t->pgid = o->pgid;
    t->sid = o->sid;
    t->start = o->start;
    t->parent = o->parent;
    t->sigpend = o->sigpend;
    t->child_time = o->child_time;
    for (Task *c = K->tasks; c; c = c->next)
        if (c->parent == o) c->parent = t;
    t->notes = o->notes;
    for (Note *n = t->notes; n; n = n->peer) n->obj = t;
    o->notes = nullptr;
    o->state = TASK_GONE;
    o->pid = 0;
    notes_fire(t->notes, NOTE_EXEC);
    unlock();
}

static void begin(Job *j)
{
    static Cpu c;
    main_cpu = &c;
    lock();
    task = j->task;
    Thread *host = self;
    self = thread_new(task);
    self->wintid = GetCurrentThreadId();
    self->port = give_right(task, self->self, RIGHT_SEND);
    self->cpu = (u64)&c;
    thread_drop(host);
    unlock();
    adopt_log();
    vfs_forget_all();
    for (u32 i = 0; i < j->nfiles; i++) fd_put(j->files[i].fd, file_import(j->files[i].f), j->files[i].cloexec);
    strcpy(exec_path, j->path);
    strcpy(task->path, j->path);
    if (j->fork) {
        lock();
        while (!j->regions) sleep_on(&j->regions, FOREVER);
        unlock();
        HANDLE p = OpenProcess(PROCESS_ALL_ACCESS, FALSE, j->from->winpid);
        vm_adopt(j->regions, j->nregions, p);
        CloseHandle(p);
        c = j->cpu;
        c.x[0] = j->from->pid;
        c.x[1] = 1;
        c.nzcv &= ~FC;
        c.stop = c.irq = 0;
        self->sigmask = j->thread.sigmask;
        self->pthread = j->thread.pthread;
        self->alt_sp = j->thread.alt_sp;
        self->alt_size = j->thread.alt_size;
        starts = j->starts;
        finish(j, 0);
    } else {
        i32 err = run_actions(j->acts, j->flags);
        char **v = malloc((j->argc + j->envc + 2ull) * sizeof *v), *s = (char *)j->args;
        for (u32 i = 0; i < j->argc + j->envc + 2; i++) {
            bool gap = i == j->argc || i == j->argc + 1 + j->envc;
            v[i] = gap ? nullptr : s;
            if (!gap) s += strlen(s) + 1;
        }
        Image im;
        if (!err) err = load_process(j->path, v, v + j->argc + 1, &im);
        if (!err && j->flags & SETEXEC) take_over(j);
        self->sigmask = j->thread.sigmask;
        finish(j, err);
        if (err) TerminateProcess(GetCurrentProcess(), 0);
        c.pc = im.entry;
        c.x[31] = im.sp;
    }
    CloseHandle(CreateThread(nullptr, 1 << 18, controller, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    run(&c);
}

void guest_main(const wchar_t *dir)
{
    watch_crashes();
    vm_init();
    vfs_init(dir);
    kernel_open();
    load_shared();
    lock();
    task = K->kernel;
    self = thread_alloc(task);
    self->sigmask = ~0u;
    Host *h = kalloc(sizeof *h);
    h->winpid = GetCurrentProcessId();
    h->thread = self;
    h->next = K->idle;
    K->idle = h;
    K->nidle++;
    K->hosts_starting = 0;
    wake_all(&K->idle);
    wake_all(&K->server);
    while (!h->job) sleep_on(h, FOREVER);
    Job *j = h->job;
    kfree(h, sizeof *h);
    unlock();
    begin(j);
}

static bool host_take(Job *j)
{
    while (!K->idle) sleep_on(&K->idle, mach_time() + 1000000000);
    Host *h = K->idle;
    K->idle = h->next;
    K->nidle--;
    h->job = j;
    j->task->winpid = h->winpid;
    wake_all(h);
    wake_all(&K->server);
    return true;
}

static void pass_files(Job *j, bool all)
{
    u32 n = 0;
    lock();
    j->files = kalloc(max(task->nfds, 1u) * sizeof(Passed));
    unlock();
    for (u32 i = 0; i < task->nfds; i++) {
        File *f = file_get((i32)i);
        if (!f) continue;
        bool cloexec = task->fds[i].cloexec;
        if (!cloexec || all) j->files[n++] = (Passed){file_export(f), (i32)i, cloexec};
        files_release();
    }
    j->nfiles = n;
}

static void job_free(Job *j, u32 cap)
{
    for (u32 i = 0; i < j->nfiles; i++) file_drop(j->files[i].f);
    kfree(j->files, cap * sizeof(Passed));
    if (j->args) kfree(j->args, j->args_size);
    if (j->acts) kfree(j->acts, j->acts_size);
    if (j->regions) kfree(j->regions, j->regions_size);
    kfree(j, sizeof *j);
}

static i32 find_program(char *path, char *const **argv, char **extra)
{
    char head[512] = {};
    i32 err;
    Stat s;
    if ((err = stat_path(AT_FDCWD, path, true, &s))) return err;
    if ((s.mode & S_FMT) != S_REG || !(s.mode & 0111)) return EACCES;
    char real[1024];
    path_at(AT_FDCWD, path, true, real);
    HANDLE h = vfs_open_real(real, GENERIC_READ, FILE_OPEN, 0, 0, &err);
    if (!h) return err;
    DWORD got = 0;
    ReadFile(h, head, sizeof head - 1, &got, nullptr);
    NtClose(h);
    if (got < 4) return ENOEXEC;
    u32 magic = rd32((u8 *)head);
    if (magic == 0xFEEDFACF || magic == 0xBEBAFECA) return 0;
    if (head[0] != '#' || head[1] != '!') return ENOEXEC;
    char *p = head + 2, *e = strchr(p, '\n');
    if (!e) return ENOEXEC;
    *e = 0;
    while (*p == ' ' || *p == '\t') p++;
    char *arg = p;
    while (*arg && *arg != ' ' && *arg != '\t') arg++;
    if (*arg) *arg++ = 0;
    while (*arg == ' ' || *arg == '\t') arg++;
    for (char *t = arg + strlen(arg); t > arg && (t[-1] == ' ' || t[-1] == '\t');) *--t = 0;
    u32 n = 0, k = 0;
    while ((*argv)[n]) n++;
    char **v = calloc(n + 4, sizeof *v);
    extra[0] = _strdup(p);
    extra[1] = *arg ? _strdup(arg) : nullptr;
    extra[2] = _strdup(path);
    extra[3] = (char *)v;
    v[k++] = extra[0];
    if (extra[1]) v[k++] = extra[1];
    v[k++] = extra[2];
    for (u32 i = 1; i < n; i++) v[k++] = (*argv)[i];
    *argv = v;
    strcpy(path, p);
    return find_program(path, argv, extra + 4);
}

static void pack_args(Job *j, char *const *argv, char *const *envp)
{
    u64 n = 0;
    for (; argv && argv[j->argc]; j->argc++) n += strlen(argv[j->argc]) + 1;
    for (; envp && envp[j->envc]; j->envc++) n += strlen(envp[j->envc]) + 1;
    j->args_size = (u32)n + 1;
    lock();
    j->args = kalloc(n + 1);
    unlock();
    char *p = (char *)j->args;
    for (u32 i = 0; i < j->argc; i++) p = strcpy(p, argv[i]) + strlen(argv[i]) + 1;
    for (u32 i = 0; i < j->envc; i++) p = strcpy(p, envp[i]) + strlen(envp[i]) + 1;
}

static void port_actions(Task *t, const u8 *p)
{
    for (u32 i = 0, n = rd32(p + 4); i < n; i++) {
        const u32 *a = (const u32 *)(p + 8 + i * 24);
        Port *port = nullptr;
        u8 carried;
        u32 which = a[5];
        if (trace) tracef("[%u] port action %u mask %x name %x which %u\n", task->pid, a[0], a[1], a[2], which);
        if (a[2] && take_right(task, a[2], COPY_SEND, &port, &carried)) continue;
        if (a[0] == 0 && which < countof(t->special)) {
            if (t->special[which]) drop_right(t->special[which], MOVE_SEND);
            t->special[which] = port;
        } else if (a[0] == 4) {
            u32 k = 0;
            while (k < countof(t->registered) && t->registered[k]) k++;
            if (k < countof(t->registered)) t->registered[k] = port;
            else if (port) drop_right(port, carried);
        } else if (port) {
            if (a[0] == 2 && port->kind == PORT_SESSION) session_join(&t->cred, port);
            drop_right(port, carried);
        }
    }
}

static void spawn_cred(Cred *c, const u32 *p, const u32 *ids)
{
    if (!p) return;
    if (p[0] & 0x10000) c->uid = c->euid = c->suid = ids[0];
    if (p[0] & 0x20000) c->gid = c->egid = c->sgid = ids[1];
}

static i32 start(const char *file, char *const *argv, char *const *envp, const u64 *desc, u32 flags, u32 *pid)
{
    char path[1024], *extra[16] = {};
    const u8 *attr = desc && desc[0] ? (const u8 *)desc[1] : nullptr;
    strncpy(path, file, sizeof path - 1);
    path[1023] = 0;
    i32 err = find_program(path, &argv, extra);
    if (err) return err;
    if (attr) flags |= (u16)rd32(attr);
    char real[1024];
    path_at(AT_FDCWD, path, false, real);
    lock();
    Job *j = kalloc(sizeof *j);
    Task *t = j->task = task_new(task);
    bool exec = flags & SETEXEC;
    j->from = task;
    j->flags = flags;
    j->thread.sigmask = self->sigmask;
    for (u32 i = 1; i < 32; i++)
        if (task->act[i].handler == 1 && !(flags & SETSIGDEF && rd32(attr + 4) >> (i - 1) & 1)) t->act[i].handler = 1;
    if (flags & SETSIGMASK) j->thread.sigmask = rd32(attr + 8);
    if (flags & SETPGROUP) t->pgid = rd32(attr + 12) ? rd32(attr + 12) : t->pid;
    if (flags & SETSID) t->pgid = t->sid = t->pid;
    if (flags & SUSPENDED) t->stopped = true;
    if (desc && desc[3]) {
        j->acts_size = (u32)desc[2];
        j->acts = kalloc(desc[2]);
        memcpy(j->acts, (void *)desc[3], desc[2]);
    }
    if (desc && desc[5]) port_actions(t, (const u8 *)desc[5]);
    if (desc && desc[11]) spawn_cred(&t->cred, (const u32 *)desc[11] + 1, (const u32 *)desc[11] + 2);
    if (desc && desc[13]) spawn_cred(&t->cred, (const u32 *)desc[13], (const u32 *)desc[13] + 1);
    unlock();
    snprintf(j->path, sizeof j->path, "%s%s", *path == '/' ? "" : "/", *path == '/' ? path : real);
    pack_args(j, argv, envp);
    pass_files(j, j->acts);
    if (j->acts)
        for (u32 i = 0, n = rd32(j->acts + 4); i < n; i++) {
            u32 *a = (u32 *)(j->acts + 8 + i * 1040ull);
            if (a[0] != PORT_ACT) continue;
            lock();
            Entry *e = entry_of(task, a[1]);
            File *f = e && e->port->kind == PORT_FILE ? (File *)e->port->object : nullptr;
            if (f) {
                f->refs++;
                j->files[j->nfiles++] = (Passed){f, (i32)(HIDDEN + i), true};
                a[1] = HIDDEN + i;
            }
            unlock();
        }
    u32 cap = max(task->nfds, 1u);
    for (u32 i = 0; i < countof(extra); i++) free(extra[i]);
    lock();
    *pid = t->pid;
    host_take(j);
    u32 mask_ = self->sigmask;
    self->sigmask = ~0u;
    while (!j->done) sleep_on(j, FOREVER);
    self->sigmask = mask_;
    err = j->err;
    job_free(j, cap);
    if (err) {
        t->state = TASK_GONE;
        task_cleanup(t, 0);
        unlink_task(t);
    }
    if (!err && exec) {
        NtTerminateProcess(nullptr, 0);
        task_cleanup(task, 0);
        unlink_task(task);
        unlock();
        TerminateProcess(GetCurrentProcess(), 0);
    }
    unlock();
    return err;
}

static Ret do_fork(const Cpu *c)
{
    lock();
    Job *j = kalloc(sizeof *j);
    Task *t = j->task = task_new(task);
    j->from = task;
    j->fork = true;
    j->cpu = *c;
    j->thread = *self;
    memcpy(t->act, task->act, sizeof t->act);
    strcpy(j->path, task->path);
    j->starts = starts;
    unlock();
    pass_files(j, true);
    u32 cap = max(task->nfds, 1u), pid = t->pid;
    lock();
    host_take(j);
    u32 winpid = t->winpid;
    unlock();
    HANDLE p = OpenProcess(PROCESS_DUP_HANDLE, FALSE, winpid);
    vm_export(p, &j->regions, &j->nregions, &j->regions_size);
    CloseHandle(p);
    lock();
    u32 mask_ = self->sigmask;
    self->sigmask = ~0u;
    wake_all(&j->regions);
    while (!j->done) sleep_on(j, FOREVER);
    self->sigmask = mask_;
    job_free(j, cap);
    notes_fire(task->notes, NOTE_FORK);
    unlock();
    return ok(pid);
}

static void fill_usage(u64 to, u64 ns)
{
    u64 v[18] = {ns / 1000000000, ns % 1000000000 / 1000, 0, 0, 32 << 20};
    if (to) memcpy((void *)to, v, 144);
}

static Ret wait_child(i32 pid, u32 *status, u32 options, u64 usage)
{
    lock();
    for (;;) {
        bool any = false;
        for (Task *t = K->tasks; t; t = t->next) {
            if (t->parent != task || t->state == TASK_GONE) continue;
            if (pid > 0 ? t->pid != (u32)pid : pid == 0 ? t->pgid != task->pgid : pid != -1 && t->pgid != (u32)-pid) continue;
            any = true;
            bool stop = (options & 2 || t->tracer == task) && t->stopped && t->status;
            if (t->state != TASK_ZOMBIE && !stop) continue;
            u32 id = t->pid;
            if (status) *status = t->status;
            fill_usage(usage, t->cpu_time);
            if (stop) t->status = 0;
            else if (!trace_over(t)) unlink_task(t);
            unlock();
            return ok(id);
        }
        if (!any || options & 1) {
            unlock();
            return any ? ok(0) : fail(ECHILD);
        }
        i32 r = sleep_on(&task->state, FOREVER);
        if (r) {
            unlock();
            return fail(r);
        }
    }
}

static Ret wait_id(u32 type, u32 id, u32 *info, u32 options)
{
    lock();
    for (;;) {
        bool any = false;
        for (Task *t = K->tasks; t; t = t->next) {
            if (t->parent != task || t->state == TASK_GONE || (type == 1 && t->pid != id) || (type == 2 && t->pgid != id)) continue;
            any = true;
            if (t->state != TASK_ZOMBIE || !(options & 4)) continue;
            u32 st = t->status;
            if (info) {
                memset(info, 0, 104);
                info[0] = 20;
                info[2] = st & 0x7F ? 2 : 1;
                info[3] = t->pid;
                info[4] = t->cred.uid;
                info[5] = st & 0x7F ? st & 0x7F : st >> 8;
            }
            if (!(options & 0x20)) unlink_task(t);
            unlock();
            return ok(0);
        }
        if (!any || options & 1) {
            unlock();
            if (any && info) memset(info, 0, 104);
            return any ? ok(0) : fail(ECHILD);
        }
        i32 r = sleep_on(&task->state, FOREVER);
        if (r) {
            unlock();
            return fail(r);
        }
    }
}

Ret task_call(Cpu *c, u32 n, const u64 *a, bool *known)
{
    i32 err;
    u32 pid;
    switch (n) {
    case 1: task_exit(((u32)a[0] & 255) << 8);
    case 2: case 66: return do_fork(c);
    case 7: case 400: return wait_child((i32)a[0], (u32 *)a[1], (u32)a[2], a[3]);
    case 173: case 416: return wait_id((u32)a[0], (u32)a[1], (u32 *)a[2], (u32)a[3]);
    case 59: return (err = start((const char *)a[0], (char **)a[1], (char **)a[2], nullptr, SETEXEC, &pid)) ? fail(err) : ok(0);
    case 244:
        err = start((const char *)a[1], (char **)a[3], (char **)a[4], (const u64 *)a[2], 0, &pid);
        if (err) return fail(err);
        if (a[0]) *(u32 *)a[0] = pid;
        return ok(0);
    case 20: return ok(task->pid);
    case 39: return ok(task->parent ? task->parent->pid : 1);
    case 81: return ok(task->pgid);
    case 151: case 310: {
        lock();
        Task *t = a[0] ? task_find((u32)a[0]) : task;
        u32 v = t ? n == 151 ? t->pgid : t->sid : 0;
        unlock();
        return t ? ok(v) : fail(ESRCH);
    }
    case 82: {
        lock();
        Task *t = a[0] ? task_find((u32)a[0]) : task;
        if (t) t->pgid = a[1] ? (u32)a[1] : t->pid;
        unlock();
        return t ? ok(0) : fail(ESRCH);
    }
    case 147: task->pgid = task->sid = task->pid; return ok(task->pid);
    }
    *known = false;
    return fail(ENOSYS);
}

static void CALLBACK process_died(void *arg, BOOLEAN timeout)
{
    (void)timeout;
    u32 pid = (u32)(u64)arg;
    bool known = false;
    lock();
    for (Host **p = &K->idle, *h; (h = *p); p = &h->next)
        if (h->winpid == pid) {
            *p = h->next;
            K->nidle--;
            thread_drop(h->thread);
            known = true;
            break;
        }
    for (Task *t = K->tasks; t; t = t->next)
        if (t->winpid == pid) {
            known = true;
            if (t->state == TASK_LIVE) task_cleanup(t, 9);
            break;
        }
    for (Task *t = K->tasks, *next; t; t = next) {
        next = t->next;
        if (t->parent == K->kernel && t->state == TASK_ZOMBIE) unlink_task(t);
    }
    if (!known) K->hosts_starting = 0;
    wake_all(&K->server);
    unlock();
}

static void watch(HANDLE p, u32 pid)
{
    HANDLE w;
    RegisterWaitForSingleObject(&w, p, process_died, (void *)(u64)pid, INFINITE, WT_EXECUTEONLYONCE);
}

static void spawn_host(HANDLE job)
{
    wchar_t exe[MAX_PATH], line[700];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    swprintf(line, countof(line), L"\"%ls\" guest \"%ls\"", exe, root_dir);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(exe, line, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) die("cannot start a guest process (%lu)", GetLastError());
    AssignProcessToJobObject(job, pi.hProcess);
    watch(pi.hProcess, pi.dwProcessId);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
}

void kernel_thread(void)
{
    self = thread_alloc(K->kernel);
    self->sigmask = ~0u;
}

static DWORD WINAPI boot(void *arg)
{
    (void)arg;
    lock();
    kernel_thread();
    unlock();
    char *argv[] = {"/sbin/launchd", nullptr}, *env[] = {nullptr};
    u32 pid;
    i32 err = start(argv[0], argv, env, nullptr, 0, &pid);
    if (err) die("cannot start launchd (error %d)", err);
    lock();
    K->init = task_find(1);
    K->next_pid = max(K->next_pid, 100);
    wake_all(&K->init);
    unlock();
    return 0;
}

static void clear_shm(void)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH * 2];
    WIN32_FIND_DATAW d;
    swprintf(dir, countof(dir), L"%ls\\private\\var\\run\\quince.shm", root_dir);
    CreateDirectoryW(dir, nullptr);
    swprintf(path, countof(path), L"%ls\\*", dir);
    HANDLE h = FindFirstFileW(path, &d);
    if (h == INVALID_HANDLE_VALUE) die("cannot list %ls (%lu)", dir, GetLastError());
    do {
        swprintf(path, countof(path), L"%ls\\%ls", dir, d.cFileName);
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

static void describe_network(void)
{
    wchar_t path[MAX_PATH * 2];
    swprintf(path, countof(path), L"%ls\\private\\var\\run\\quince.network", root_dir);
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) die("cannot write %ls (%lu)", path, GetLastError());
    net_describe(h);
    CloseHandle(h);
}

static void open_log(void)
{
    char path[MAX_PATH * 3];
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    snprintf(path, sizeof path, "%ls/private/var/log/quince.log", root_dir);
    K->kernel->log = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, 0, nullptr);
    SetStdHandle(STD_ERROR_HANDLE, K->kernel->log);
}

void server_main(const wchar_t *dir)
{
    watch_crashes();
    GetFullPathNameW(dir, MAX_PATH, root_dir, nullptr);
    vfs_init(dir);
    kernel_open();
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    lock();
    if (K->server) {
        unlock();
        return;
    }
    kernel_thread();
    task = K->kernel;
    K->server = task->winpid = GetCurrentProcessId();
    K->idle = nullptr;
    memset(K->stores, 0, sizeof K->stores);
    K->nidle = K->hosts_starting = 0;
    u32 seen = 0;
    u64 busy = mach_time();
    wake_all(&K->stopping);
    open_log();
    describe_network();
    net_start();
    audio_start();
    clear_shm();
    task->traced = trace = GetEnvironmentVariableW(L"QUINCE_TRACE", nullptr, 0);
    CloseHandle(CreateThread(nullptr, 0, boot, nullptr, 0, nullptr));
    for (;;) {
        for (Task *t = K->tasks; t; t = t->next)
            if (!t->watched && t->winpid && t != K->kernel) {
                HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, t->winpid);
                t->watched = true;
                if (p && t->client) watch(p, t->winpid);
                busy = mach_time();
            }
        for (Task *t = K->tasks; t; t = t->next)
            if (t->state == TASK_LIVE && (t->client || strstr(t->path, "/launchd_sim"))) busy = mach_time();
        if (K->stopping || mach_time() - busy > 60000000000) break;
        seen = K->nidle;
        if (seen < READY && !K->hosts_starting) {
            K->hosts_starting++;
            unlock();
            spawn_host(job);
            lock();
            continue;
        }
        sleep_on(&K->server, mach_time() + 1000000000);
    }
    K->server = 0;
    unlock();
    CloseHandle(job);
    stores_save();
}

static DWORD WINAPI pump_in(void *arg)
{
    File *f = arg;
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    u8 *buf = malloc(65536);
    DWORD n;
    lock();
    kernel_thread();
    unlock();
    while (ReadFile(h, buf, 65536, &n, nullptr) && n)
        if (sock_write(f, buf, n, 0x80000).err) break;
    lock();
    file_drop(f);
    unlock();
    return 0;
}

typedef struct {
    File *f;
    HANDLE to;
} Pump;

static DWORD WINAPI pump_out(void *arg)
{
    Pump *p = arg;
    u8 *buf = malloc(65536);
    lock();
    kernel_thread();
    unlock();
    for (;;) {
        Ret r = sock_read(p->f, buf, 65536, 0);
        DWORD n;
        if (r.err || !r.v0 || !WriteFile(p->to, buf, (DWORD)r.v0, &n, nullptr)) return 0;
    }
}

static HANDLE std_file(i32 fd)
{
    HANDLE h = GetStdHandle(fd == 0 ? STD_INPUT_HANDLE : fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    DWORD mode;
    if (GetFileType(h) == FILE_TYPE_DISK) {
        HANDLE d;
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
        fd_put(fd, file_new(d, F_FILE, fd ? 1 : 0, "dev/null", nullptr), false);
        return nullptr;
    }
    if (!h || (GetFileType(h) == FILE_TYPE_CHAR && !GetConsoleMode(h, &mode))) {
        fd_put(fd, file_new(nullptr, F_NULL, 2, "dev/null", nullptr), false);
        return nullptr;
    }
    lock();
    Sock *r = sock_new(SOCK_PIPE), *w = sock_new(SOCK_PIPE);
    sock_pair(r, w);
    unlock();
    File *in = file_new(nullptr, F_PIPE, 0, "", r), *out = file_new(nullptr, F_PIPE, 1, "", w);
    if (!fd) {
        fd_put(0, in, false);
        out->refs = 1;
        CloseHandle(CreateThread(nullptr, 0, pump_in, out, 0, nullptr));
        return nullptr;
    }
    fd_put(fd, out, false);
    in->refs = 1;
    Pump *p = malloc(sizeof *p);
    *p = (Pump){in, h};
    return CreateThread(nullptr, 0, pump_out, p, 0, nullptr);
}

static void need_server(const wchar_t *dir)
{
    u32 last = K->server;
    HANDLE p = last ? OpenProcess(SYNCHRONIZE, FALSE, last) : nullptr;
    if (p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT) {
        CloseHandle(p);
        return;
    }
    wchar_t exe[MAX_PATH], line[700];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    swprintf(line, countof(line), L"\"%ls\" serve \"%ls\"", exe, dir);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    lock();
    if (K->server == last) K->server = 0;
    unlock();
    if (!CreateProcessW(exe, line, nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) die("cannot start the server (%lu)", GetLastError());
    lock();
    while (!K->server) {
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0 && !K->server) unlock(), die("the server did not start");
        sleep_on(&K->stopping, mach_time() + 100000000);
    }
    unlock();
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
}

static void CALLBACK server_gone(void *arg, BOOLEAN late)
{
    (void)arg, (void)late;
    TerminateProcess(GetCurrentProcess(), 1);
}

static BOOL WINAPI on_break(DWORD type)
{
    if (type != CTRL_C_EVENT) return FALSE;
    lock();
    for (Task *t = K->tasks; t; t = t->next)
        if (t->pgid == task->pgid && t != task) signal_task(t, 2, nullptr);
    unlock();
    return TRUE;
}

int client_main(const wchar_t *dir, bool root, char **argv)
{
    static char extra[2048];
    char *env[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/Users/quince", "USER=quince", "LOGNAME=quince", "SHELL=/bin/zsh", "TMPDIR=/tmp/", "TERM=xterm-256color", "LANG=en_US.UTF-8", nullptr, nullptr};
    watch_crashes();
    GetFullPathNameW(dir, MAX_PATH, root_dir, nullptr);
    vfs_init(dir);
    kernel_open();
    lock();
    kernel_thread();
    unlock();
    need_server(root_dir);
    lock();
    while (!K->init || !K->init->registered[0]) sleep_on(&K->init, FOREVER);
    unlock();
    if (GetEnvironmentVariableA("QUINCE_ENV", extra, sizeof extra)) env[countof(env) - 2] = extra;
    lock();
    task = task_new(K->kernel);
    task->cred = root ? LOCAL_ROOT : LOCAL_USER;
    strcpy(task->login, "quince");
    bool session = K->console && !root;
    if (session) task->cred.asid = K->console->cred.asid;
    set_port(&task->special[4], session ? K->console->special[4] : K->init->registered[0]);
    task->winpid = GetCurrentProcessId();
    task->client = true;
    task->traced = GetEnvironmentVariableW(L"QUINCE_TRACE", nullptr, 0);
    self = thread_new(task);
    self->sigmask = ~0u;
    wake_all(&K->server);
    unlock();
    HANDLE s = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, K->server), gone;
    RegisterWaitForSingleObject(&gone, s, server_gone, nullptr, INFINITE, WT_EXECUTEONLYONCE);
    DuplicateHandle(task->traced ? GetCurrentProcess() : s, task->traced ? GetStdHandle(STD_ERROR_HANDLE) : K->kernel->log, s, &task->log, 0, FALSE, DUPLICATE_SAME_ACCESS);
    HANDLE pumps[2];
    u32 npumps = 0;
    for (i32 i = 0; i < 3; i++) {
        HANDLE h = std_file(i);
        if (h) pumps[npumps++] = h;
    }
    SetConsoleCtrlHandler(on_break, TRUE);
    SetConsoleOutputCP(CP_UTF8);
    self->sigmask = 0;
    u32 pid, status = 0;
    i32 e = start(argv[0], argv, env, nullptr, 0, &pid);
    for (i32 i = 0; i < 3; i++) fd_close(i);
    self->sigmask = ~0u;
    if (e) fprintf(stderr, "quince: cannot run %s (error %d)\n", argv[0], e), status = 127 << 8;
    else wait_child((i32)pid, &status, 0, 0);
    WaitForMultipleObjects(npumps, pumps, TRUE, e ? INFINITE : 2000);
    lock();
    DuplicateHandle(s, task->log, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    task_cleanup(task, status);
    unlock();
    ExitProcess(status & 0x7F ? 128 + (status & 0x7F) : status >> 8);
}

void stop_main(const wchar_t *dir)
{
    vfs_init(dir);
    kernel_open();
    HANDLE p = K->server ? OpenProcess(SYNCHRONIZE, FALSE, K->server) : nullptr;
    lock();
    K->stopping = true;
    wake_all(&K->server);
    unlock();
    if (p) WaitForSingleObject(p, 5000);
    lock();
    K->stopping = false;
    K->magic = 0;
    unlock();
}

static void print_stack(HANDLE p, u64 cpu, u32 running)
{
    u64 x[33], frame[2];
    if (!ReadProcessMemory(p, (void *)cpu, x, sizeof x, nullptr)) return;
    HANDLE t = running ? OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, running) : nullptr;
    if (t) {
        CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
        SuspendThread(t);
        if (GetThreadContext(t, &c)) {
            HMODULE m;
            DWORD n;
            u64 stack[256] = {};
            K32EnumProcessModules(p, &m, sizeof m, &n);
            ReadProcessMemory(p, (void *)c.Rsp, stack, sizeof stack, nullptr);
            printf("        running at %llx host", c.Rip);
            for (u32 i = 0; i < countof(stack); i++)
                if (stack[i] - (u64)m < 0x200000) printf(" %llx", stack[i] - (u64)m);
            putchar('\n');
            x[29] = c.R13;
        }
        ResumeThread(t);
        CloseHandle(t);
    }
    printf("        %llx %llx", x[32], x[30]);
    for (u32 i = 0; i < 40 && ReadProcessMemory(p, (void *)x[29], frame, 16, nullptr) && frame[0] > x[29]; i++) {
        printf(" %llx", frame[1] & ((1ull << 47) - 1));
        x[29] = frame[0];
    }
    putchar('\n');
}

static void print_queue(const Kq *q, const char *kind)
{
    if (!q || !q->head) return;
    printf("    %s queue %llx qos %u servicer %llu owner %llu\n", kind, q->id, q->qos, q->servicer ? q->servicer->tid : 0, q->owner ? q->owner->tid : 0);
    for (const Note *n = q->head; n; n = n->active_next) printf("        event %d of %llx flags %x qos %x%s\n", n->filter, n->ident, n->flags, n->qos, n->off ? " off" : "");
}

static void print_carrier(const Port *p)
{
    for (Task *t = K->tasks; t; t = t->next)
        for (u32 i = 1; t->names && i < t->cap; i++) {
            Port *q = t->names[i].port;
            if (q == p && t->names[i].bits & RIGHT_ONCE) printf("        reply right held by %u %s\n", t->pid, strrchr(t->path, '/') + 1);
            if (!q || !(t->names[i].bits & RIGHT_RECEIVE)) continue;
            for (Msg *m = q->head; m; m = m->next) {
                if ((m->remote == p || m->local == p)) printf("        reply right in a message to port %p of %u %s, %u queued\n", q, t->pid, strrchr(t->path, '/') + 1, q->count);
                for (u32 k = 0; k < m->ndesc; k++)
                    if (m->desc[k].port == p) printf("        carried by a message to port %p of %u %s, %u queued, %s, %s%s\n", q, t->pid, strrchr(t->path, '/') + 1, q->count, q->sets ? "in a set" : "no set", q->notes ? "watched" : "not watched", q->notes && q->notes->off ? " but off" : "");
            }
        }
}

static void print_peer(Task *t, u32 to, u32 reply)
{
    Entry *e = entry_of(t, to), *r = entry_of(t, reply);
    if (e) printf("        sent to port %p of %u, %u queued%s\n", e->port, e->port->receiver ? e->port->receiver->pid : 0, e->port->count, e->port->dead ? ", dead" : "");
    if (e && !e->port->receiver) print_carrier(e->port);
    if (r) printf("        reply port %p kind %u has %u send, %u send-once rights, %u queued\n", r->port, r->port->kind, r->port->srights, r->port->sorights, r->port->count);
    if (r && r->port->sorights) print_carrier(r->port);
}

void list_main(const wchar_t *dir)
{
    vfs_init(dir);
    kernel_open();
    lock();
    printf("server %u, idle %u, starting %u\n", K->server, K->nidle, K->hosts_starting);
    for (Task *t = K->tasks; t; t = t->next) {
        printf("%u %s parent %u win %u %s status %x pending %x\n", t->pid, t->path, t->parent ? t->parent->pid : 0, t->winpid, t->state == TASK_LIVE ? "live" : t->state == TASK_ZOMBIE ? "zombie" : "gone", t->status, t->sigpend);
        HANDLE p = t->threads ? OpenProcess(PROCESS_VM_READ, FALSE, t->winpid) : nullptr;
        for (Thread *h = t->threads; h; h = h->next) {
            printf("    thread %llu win %u waits for %p mask %x in %s %d", h->tid, h->wintid, h->chan, h->sigmask, h->number < 0 ? "trap" : call_name((u32)h->number), h->number);
            for (u32 i = 0; i < countof(h->call); i++) printf(" %llx", h->call[i]);
            putchar('\n');
            if (h->chan && h->number == -47) print_peer(t, (u32)h->call[3], (u32)(h->call[5] >> 32));
            if (p) print_stack(p, h->cpu, h->chan ? 0 : h->wintid);
        }
        if (p) CloseHandle(p);
        const Pool *w = &t->pool;
        if (w->open) printf("    workers %u active %u creating %u%s\n", w->nthreads, w->nactive, w->creating, w->idle ? " some idle" : "");
        print_queue(w->kq, "shared");
        for (const Kq *q = w->loops; q; q = q->next) print_queue(q, "loop");
    }
    unlock();
}
