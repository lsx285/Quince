#include "file.h"
#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ntdll.lib")

NTSYSAPI NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG, ULONG, BOOLEAN, UNICODE_STRING *, BOOLEAN);
NTSYSAPI NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG, LARGE_INTEGER *, ULONG *);
NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);
NTSYSAPI NTSTATUS NTAPI NtQueryInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);

enum { INFO_BASIC = 4, INFO_POSITION = 14, INFO_EOF = 20, INFO_ID_FULL_DIR = 38, INFO_DISPOSITION_EX = 64, INFO_RENAME_EX = 65, INFO_LX_STAT = 70, DIR_BUF = 65536, DEVICE = 0x1000005 };
#define PREBOOT "System/Volumes/Preboot"

static thread_local File *held[FDS_PASSED + 16];
static thread_local u32 nheld;
static thread_local char *thread_dir;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

const char *work_dir(void) { return thread_dir ? thread_dir : task->cwd; }

File *file_get(i32 fd)
{
    if (fd < 0) return nullptr;
    lock();
    File *f = fd < task->nfds ? task->fds[fd].f : nullptr;
    if (f) f->refs++;
    unlock();
    if (f) held[nheld++] = f;
    return f;
}

static void file_put(File *f)
{
    lock();
    HANDLE h = f->h, at = f->at;
    bool last = f->refs == 1;
    file_drop(f);
    unlock();
    if (last && h) NtClose(h);
    if (last && at) NtClose(at);
}

void files_release(void)
{
    while (nheld) file_put(held[--nheld]);
}

File *file_new(HANDLE h, u32 kind, u32 flags, const char *path, void *obj)
{
    u32 n = (u32)strlen(path) + 1, size = sizeof(File) + n;
    lock();
    File *f = kalloc(size);
    if (kind == F_FILE) f->open = kalloc(sizeof *f->open), f->open->refs = 1;
    unlock();
    f->h = h;
    f->kind = kind;
    f->flags = flags;
    f->size = size;
    f->obj = obj;
    memcpy(f->path, path, n);
    return f;
}

HANDLE server(void)
{
    static HANDLE h;
    static u32 pid;
    if (pid != K->server) {
        h = OpenProcess(PROCESS_DUP_HANDLE, FALSE, K->server);
        if (!h) die("cannot open the server process (%lu)", GetLastError());
        pid = K->server;
    }
    return h;
}

void file_drop(File *f)
{
    if (--f->refs) return;
    notes_forget(f, -1);
    if (f->away && f->h) DuplicateHandle(server(), f->h, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    if (f->kind == F_SEM) sem_drop((Sem *)f->cookie);
    else if (f->kind == F_KQUEUE) kq_close(f->obj);
    else if (f->obj) sock_close(f->obj);
    if (f->dir) kfree(f->dir, DIR_BUF);
    if (f->open && !--f->open->refs) {
        if (f->open->ino) locks_drop(f->open->ino, f->open);
        kfree(f->open, sizeof *f->open);
    }
    kfree(f, f->size);
}

static File *file_move(File *f, bool away)
{
    lock();
    File *n = kalloc(f->size);
    memcpy(n, f, f->size);
    n->refs = 1;
    n->at = nullptr;
    n->dir = nullptr;
    n->dir_pos = n->dir_len = 0;
    n->away = away;
    if (n->open) n->open->refs++;
    if (f->kind == F_SEM) ((Sem *)f->cookie)->refs++;
    if (f->obj) {
        if (f->kind == F_KQUEUE) ((Kq *)f->obj)->refs++;
        else ((Sock *)f->obj)->users++;
    }
    unlock();
    HANDLE me = GetCurrentProcess();
    if (f->h && !(away ? DuplicateHandle(me, f->h, server(), &n->h, 0, FALSE, DUPLICATE_SAME_ACCESS)
                       : DuplicateHandle(server(), f->h, me, &n->h, 0, FALSE, DUPLICATE_SAME_ACCESS)))
        die("cannot pass %s between processes (%lu)", f->path, GetLastError());
    return n;
}

File *file_export(File *f) { return file_move(f, true); }

File *file_import(File *f)
{
    File *n = file_move(f, false);
    n->refs = 0;
    return n;
}

static void grow(u32 need)
{
    u32 n = task->nfds;
    if (need < n) return;
    while (n <= need) n *= 2;
    Fd *v = kalloc(n * sizeof *v);
    memcpy(v, task->fds, task->nfds * sizeof *v);
    kfree(task->fds, task->nfds * sizeof *v);
    task->fds = v;
    task->nfds = n;
}

i32 fd_add(File *f, bool cloexec, i32 from)
{
    lock();
    i32 fd = from;
    while (fd < task->nfds && task->fds[fd].f) fd++;
    if (fd < FDS) {
        grow((u32)fd);
        f->refs++;
        task->fds[fd] = (Fd){f, cloexec};
    }
    unlock();
    return fd < FDS ? fd : -1;
}

i32 fd_put(i32 fd, File *f, bool cloexec)
{
    lock();
    grow((u32)fd);
    File *old = task->fds[fd].f;
    if (old) notes_forget(old, fd);
    f->refs++;
    task->fds[fd] = (Fd){f, cloexec};
    unlock();
    if (old) file_put(old);
    return fd;
}

i32 fd_close(i32 fd)
{
    lock();
    File *f = fd >= 0 && fd < task->nfds ? task->fds[fd].f : nullptr;
    if (f) task->fds[fd].f = nullptr, notes_forget(f, fd);
    if (f && f->open && f->open->ino) locks_drop(f->open->ino, task);
    unlock();
    if (!f) return EBADF;
    file_put(f);
    return 0;
}

i32 path_at(i32 dir, const char *path, bool follow, char *real)
{
    char full[4096];
    if (*path == '/') return vfs_real(path, follow, real, 1024);
    if (!*path) return ENOENT;
    const char *base = work_dir();
    if (dir != AT_FDCWD) {
        File *f = file_get(dir);
        if (!f) return EBADF;
        if (f->kind != F_DIR) return ENOTDIR;
        base = f->path;
    }
    if ((size_t)snprintf(full, sizeof full, "/%s/%s", base, path) >= sizeof full) return ENAMETOOLONG;
    return vfs_real(full, follow, real, 1024);
}

static i64 unix_ns(i64 t) { return t ? (t - 116444736000000000) * 100 : 0; }
static i64 nt_time(const i64 *ts) { return (ts[0] * 1000000000 + ts[1]) / 100 + 116444736000000000; }

static u32 device_of(const char *real) { return DEVICE + !strncmp(real, PREBOOT, sizeof PREBOOT - 1); }

i32 stat_handle(HANDLE h, Stat *s)
{
    struct {
        i64 id, birth, access, write, change, alloc, eof;
        u32 attrs, tag, links, granted, lx, uid, gid, mode, major, minor;
    } i;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtQueryInformationFile(h, &io, &i, sizeof i, INFO_LX_STAT);
    if (st == STATUS_ACCESS_DENIED) {
        HANDLE own = reopen(h, FILE_READ_ATTRIBUTES | FILE_READ_EA);
        if (!own) return EACCES;
        st = NtQueryInformationFile(own, &io, &i, sizeof i, INFO_LX_STAT);
        NtClose(own);
    }
    if (st < 0) return nt_errno(st);
    *s = (Stat){.dev = 0x2000000, .ino = vfs_inode((u64)i.id), .size = (u64)i.eof, .alloc = (u64)i.alloc, .atime = unix_ns(i.access), .mtime = unix_ns(i.write), .ctime = unix_ns(i.change), .btime = unix_ns(i.birth), .nlink = i.links, .attrs = i.attrs};
    if (i.lx & 1) s->uid = i.uid;
    if (i.lx & 2) s->gid = i.gid;
    if (i.lx & 8) s->flags = i.major;
    bool dir = i.attrs & FILE_ATTRIBUTE_DIRECTORY;
    if (i.tag == 0xA000001D) s->mode = S_LNK | 0755;
    else s->mode = i.lx & 4 ? i.mode : dir ? S_DIR | 0755 : S_REG | 0644;
    if (dir) s->nlink = 2, s->size = 64;
    return 0;
}

static u32 device_kind(const char *real)
{
    if (strncmp(real, "dev/", 4)) return ~0u;
    real += 4;
    if (!strcmp(real, "null") || !strcmp(real, "fsevents")) return F_NULL;
    if (!strcmp(real, "zero")) return F_ZERO;
    if (!strcmp(real, "random") || !strcmp(real, "urandom")) return F_RANDOM;
    if (tty_name(real)) return F_TTY;
    if (!strcmp(real, "console")) return F_CONSOLE;
    if (!strcmp(real, "audio")) return F_AUDIO;
    if (!strcmp(real, "windows")) return F_DESK;
    return ~0u;
}

static void device_stat(u32 kind, Stat *s)
{
    static const u32 rdev[] = {[F_NULL] = 0x3000002, [F_ZERO] = 0x3000003, [F_RANDOM] = 0x11000000, [F_CONSOLE] = 0, [F_AUDIO] = 0x12000000, [F_DESK] = 0x13000000};
    *s = (Stat){.ino = 300 + kind, .mode = 0020666, .nlink = 1};
    if (kind == F_PIPE) s->mode = 0010600;
    else if (kind == F_SOCKET) s->mode = 0140666;
    else if (kind < countof(rdev)) s->rdev = rdev[kind];
}

static i32 stat_real(const char *real, Stat *s)
{
    i32 err;
    u32 kind = device_kind(real);
    if (kind == F_TTY) return tty_stat(real + 4, nullptr, s);
    if (kind != ~0u) {
        device_stat(kind, s);
        return 0;
    }
    HANDLE h = vfs_open_real(real, FILE_READ_ATTRIBUTES | FILE_READ_EA, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err);
    if (!h) return err;
    err = stat_handle(h, s);
    s->dev = device_of(real);
    NtClose(h);
    return err;
}

i32 stat_path(i32 dir, const char *path, bool follow, Stat *s)
{
    char real[1024];
    i32 err = path_at(dir, path, follow, real);
    return err ? err : stat_real(real, s);
}

static i32 stat_file(File *f, Stat *s)
{
    if (f->kind == F_FILE || f->kind == F_DIR || f->kind == F_LINK) {
        i32 err = stat_handle(f->h, s);
        s->dev = device_of(f->path);
        return err;
    }
    if (f->kind == F_TTY) return tty_stat(nullptr, f->obj, s);
    device_stat(f->kind, s);
    return 0;
}

static void put_stat(const Stat *s, u64 to)
{
    struct {
        i32 dev;
        u16 mode, nlink;
        u64 ino;
        u32 uid, gid, rdev, pad;
        i64 t[8];
        i64 size, blocks;
        i32 blksize;
        u32 flags, gen, spare;
        i64 qspare[2];
    } o = {s->dev, (u16)s->mode, (u16)s->nlink, s->ino, s->uid, s->gid, (u32)s->rdev, 0};
    const i64 t[4] = {s->atime, s->mtime, s->ctime, s->btime};
    for (u32 i = 0; i < 4; i++) o.t[i * 2] = t[i] / 1000000000, o.t[i * 2 + 1] = t[i] % 1000000000;
    o.size = (i64)s->size;
    o.blocks = (i64)(s->alloc + 511) / 512;
    o.blksize = 4096;
    o.flags = s->flags;
    memcpy((void *)to, &o, sizeof o);
}

Ret do_open(i32 dir, const char *path, u32 flags, u32 mode)
{
    char real[1024];
    i32 err = path_at(dir, path, !(flags & (O_NOFOLLOW | O_NOFOLLOW_ANY | O_SYMLINK)), real);
    if (err) return fail(err);
    u32 acc = flags & O_ACCMODE, kind = device_kind(real);
    if (!strncmp(real, "dev/fd/", 7)) {
        File *f = file_get(atoi(real + 7));
        return f ? ok((u64)fd_add(f, flags & O_CLOEXEC, 0)) : fail(EBADF);
    }
    File *f;
    if (kind == F_TTY) {
        if (!(f = tty_open(real + 4, flags, &err))) return fail(err);
    } else if (kind != ~0u) {
        f = file_new(nullptr, kind, flags, real, nullptr);
    } else {
        ACCESS_MASK access = FILE_READ_ATTRIBUTES | FILE_READ_EA;
        if (!(flags & O_EVTONLY)) access |= acc == 1 ? 0 : GENERIC_READ;
        if (acc) access |= (flags & O_APPEND ? FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES : GENERIC_WRITE) | DELETE;
        u32 disp = flags & O_CREAT ? flags & O_EXCL ? FILE_CREATE : FILE_OPEN_IF : FILE_OPEN;
        u32 opts = FILE_OPEN_REPARSE_POINT | (flags & O_CREAT ? FILE_NON_DIRECTORY_FILE : 0) | (flags & O_DIRECTORY ? FILE_DIRECTORY_FILE : 0);
        HANDLE h = vfs_open_real(real, access, disp, opts, S_REG | (mode & 07777 & ~task->umask), &err);
        if (!h && err == EACCES && !acc) h = vfs_open_real(real, FILE_GENERIC_READ, disp, opts, 0, &err);
        if (!h) return fail(err);
        if (flags & O_CREAT) vfs_forget(real);
        Stat s;
        if ((err = stat_handle(h, &s))) return NtClose(h), fail(err);
        u32 type = s.mode & S_FMT;
        if (type == S_LNK && !(flags & O_SYMLINK)) return NtClose(h), fail(ELOOP);
        if (type == S_DIR && acc) return NtClose(h), fail(EISDIR);
        if (flags & O_TRUNC && acc && type == S_REG && s.size) {
            i64 zero = 0;
            IO_STATUS_BLOCK io;
            NTSTATUS st = NtSetInformationFile(h, &io, &zero, 8, INFO_EOF);
            if (st < 0) return NtClose(h), fail(nt_errno(st));
        }
        f = file_new(h, type == S_DIR ? F_DIR : type == S_LNK ? F_LINK : F_FILE, flags & ~(O_CREAT | O_TRUNC | O_EXCL), real, nullptr);
    }
    i32 fd = fd_add(f, flags & O_CLOEXEC, 0);
    if (fd < 0) return fail(EMFILE);
    if (flags & (O_SHLOCK | O_EXLOCK) && f->kind == F_FILE) {
        Ret r = file_flock(f, (flags & O_EXLOCK ? 2 : 1) | (flags & O_NONBLOCK ? 4 : 0));
        if (r.err) return fd_close(fd), r;
    }
    return ok((u64)fd);
}

static Ret rw(i32 fd, void *buf, u64 n, const i64 *at, bool write)
{
    File *f = file_get(fd);
    if (!f) return fail(EBADF);
    n = min(n, 1ull << 30);
    switch (f->kind) {
    case F_NULL:
        if (write && trace) tracef("[%u] says %.*s\n", task->pid, (int)n, (char *)buf);
        return ok(write ? n : 0);
    case F_ZERO:
        if (!write) memset(buf, 0, n);
        return ok(n);
    case F_RANDOM:
        if (!write) BCryptGenRandom(nullptr, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        return ok(n);
    case F_DIR: return fail(EISDIR);
    case F_AUDIO: return ok(write ? audio_write(buf, n) : audio_read(buf, n));
    case F_DESK: {
        i32 e = 0;
        if (write) desk_write(buf, n);
        else e = desk_read(buf, n);
        return e ? fail(e) : ok(n);
    }
    case F_CONSOLE:
        if (write) tracef("%.*s", (int)n, (char *)buf);
        return ok(write ? n : 0);
    }
    vm_touch(buf, n);
    if (f->kind == F_TTY) return write ? tty_write(f, buf, n) : tty_read(f, buf, n);
    if (f->kind != F_FILE) return write ? sock_write(f, buf, n, 0) : sock_read(f, buf, n, 0);
    HANDLE h = f->h;
    LARGE_INTEGER off, *po = nullptr;
    HANDLE ev = nullptr;
    if (at) {
        if (!f->at) {
            HANDLE n2 = ReOpenFile(f->h, (f->flags & O_ACCMODE) == 1 ? GENERIC_WRITE : f->flags & O_ACCMODE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_OVERLAPPED);
            if (n2 == INVALID_HANDLE_VALUE) return fail(EIO);
            if (_InterlockedCompareExchangePointer(&f->at, n2, nullptr)) CloseHandle(n2);
        }
        h = f->at;
        off.QuadPart = *at;
        po = &off;
        ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else if (write && f->flags & O_APPEND) {
        off.QuadPart = -1;
        po = &off;
    }
    IO_STATUS_BLOCK io = {};
    NTSTATUS st = write ? NtWriteFile(h, ev, nullptr, nullptr, &io, buf, (ULONG)n, po, nullptr) : NtReadFile(h, ev, nullptr, nullptr, &io, buf, (ULONG)n, po, nullptr);
    if (st == STATUS_PENDING) {
        WaitForSingleObject(ev, INFINITE);
        st = io.Status;
    }
    if (ev) CloseHandle(ev);
    if (st == STATUS_END_OF_FILE) return ok(0);
    return st < 0 ? fail(st == STATUS_ACCESS_VIOLATION ? EFAULT : nt_errno(st)) : ok(io.Information);
}

static Ret rwv(i32 fd, const u64 *iov, u32 n, const i64 *at, bool write)
{
    u64 total = 0, done = 0;
    if (n > 1024) return fail(EINVAL);
    if (n == 1) return rw(fd, (void *)iov[0], iov[1], at, write);
    for (u32 i = 0; i < n; i++) total += iov[i * 2 + 1];
    if (total > 1u << 30) return fail(EINVAL);
    u8 *buf = malloc(total + 1);
    if (!buf) return fail(ENOMEM);
    for (u32 i = 0; write && i < n; done += iov[i * 2 + 1], i++) memcpy(buf + done, (void *)iov[i * 2], iov[i * 2 + 1]);
    Ret r = rw(fd, buf, total, at, write);
    done = 0;
    for (u32 i = 0; !write && !r.err && i < n && done < r.v0; i++) {
        u64 part = min(iov[i * 2 + 1], r.v0 - done);
        vm_touch((void *)iov[i * 2], part);
        memcpy((void *)iov[i * 2], buf + done, part);
        done += part;
    }
    free(buf);
    return r;
}

Ret file_seek(File *f, i64 off, u32 whence)
{
    if (f->kind == F_DIR) {
        f->dir_pos = f->dir_len = 0;
        f->dir_end = false;
        f->cookie = 0;
        return ok(0);
    }
    if (f->kind != F_FILE) return fail(ESPIPE);
    i64 base = 0;
    IO_STATUS_BLOCK io;
    Stat s;
    if (whence == 1) NtQueryInformationFile(f->h, &io, &base, 8, INFO_POSITION);
    if (whence >= 2 && !stat_handle(f->h, &s)) base = (i64)s.size;
    if (whence == SEEK_HOLE || whence == SEEK_DATA) {
        if (off < 0 || off >= base) return fail(ENXIO);
        if (whence == SEEK_DATA) base = 0;
        else off = 0;
    }
    off += base;
    if (off < 0) return fail(EINVAL);
    NtSetInformationFile(f->h, &io, &off, 8, INFO_POSITION);
    return ok((u64)off);
}

static bool next_entry(File *f)
{
    if (!f->dir) {
        lock();
        f->dir = kalloc(DIR_BUF);
        unlock();
    }
    if (f->dir_end) return false;
    if (f->dir_pos < f->dir_len) return true;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtQueryDirectoryFile(f->h, nullptr, nullptr, nullptr, &io, f->dir, DIR_BUF, INFO_ID_FULL_DIR, FALSE, nullptr, !f->cookie);
    f->dir_end = st < 0;
    f->dir_pos = 0;
    f->dir_len = (u32)io.Information;
    return !f->dir_end;
}

static void skip_entry(File *f)
{
    u32 next = rd32(f->dir + f->dir_pos);
    f->dir_pos = next ? f->dir_pos + next : f->dir_len;
    f->cookie++;
}

static u32 put_entry(u64 at, u64 ino, u64 next, const char *name, u32 len, u8 type)
{
    struct { u64 ino, next; u16 rec, len; u8 type; } head = {ino, next, (u16)((21 + len + 1 + 7) & ~7u), (u16)len, type};
    memset((void *)at, 0, head.rec);
    memcpy((void *)at, &head, 21);
    memcpy((u8 *)at + 21, name, len);
    return head.rec;
}

static bool next_device(File *f, char *name)
{
    static const char *const fixed[] = {".", "..", "null", "zero", "random", "urandom", "console", "audio", "windows", "ptmx", "tty"};
    u64 i = f->cookie;
    while (i >= countof(fixed) && i < countof(fixed) + PTYS && !K->ptys[i - countof(fixed)]) i++;
    f->cookie = i;
    f->dir_end = i == countof(fixed) + PTYS;
    if (i < countof(fixed)) strcpy(name, fixed[i]);
    else if (!f->dir_end) snprintf(name, 16, "ttys%03u", (u32)(i - countof(fixed)));
    return !f->dir_end;
}

static Ret read_devices(File *f, u64 buf, u64 size)
{
    u64 n = 0, limit = size >= 1024 ? size - 4 : size;
    for (char name[16]; next_device(f, name) && n + 40 <= limit; f->cookie++)
        n += put_entry(buf + n, 300 + f->cookie, f->cookie + 1, name, (u32)strlen(name), *name == '.' ? 4 : 2);
    if (size >= 1024) *(u32 *)(buf + size - 4) = f->dir_end;
    return ok(n);
}

static Ret read_dir(i32 fd, u64 buf, u64 size, u64 *base)
{
    File *f = file_get(fd);
    if (!f) return fail(EBADF);
    if (f->kind != F_DIR) return fail(ENOTDIR);
    u64 limit = size >= 1024 ? size - 4 : size, n = 0;
    if (base) *base = f->cookie;
    if (!strcmp(f->path, "dev")) return read_devices(f, buf, size);
    while (next_entry(f)) {
        const u8 *e = f->dir + f->dir_pos;
        char name[800];
        u32 len = from_wide((const wchar_t *)(e + 80), rd32(e + 60) / 2, name, sizeof name), rec = (21 + len + 1 + 7) & ~7u;
        if (n + rec > limit) break;
        u32 attrs = rd32(e + 56), tag = rd32(e + 64);
        u64 ino = vfs_inode(rd64(e + 72));
        skip_entry(f);
        n += put_entry(buf + n, ino, f->cookie, name, len, attrs & FILE_ATTRIBUTE_REPARSE_POINT && tag == 0xA000001D ? 10 : attrs & FILE_ATTRIBUTE_DIRECTORY ? 4 : 8);
    }
    if (size >= 1024) *(u32 *)(buf + size - 4) = f->dir_end;
    return ok(n);
}

static Ret remove_path(i32 dir, const char *path, bool is_dir)
{
    char real[1024];
    i32 err = path_at(dir, path, false, real);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(real, DELETE | FILE_READ_ATTRIBUTES | FILE_READ_EA, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err);
    if (!h) return fail(err);
    Stat s;
    stat_handle(h, &s);
    if (is_dir != ((s.mode & S_FMT) == S_DIR)) return NtClose(h), fail(is_dir ? ENOTDIR : EPERM);
    ULONG how = 0x13;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtSetInformationFile(h, &io, &how, 4, INFO_DISPOSITION_EX);
    NtClose(h);
    vfs_forget(real);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static NTSTATUS rename_to(HANDLE h, const char *to, bool replace)
{
    struct {
        ULONG flags;
        HANDLE root;
        ULONG len;
        wchar_t name[2048];
    } i = {.flags = 0x42 | replace, .root = vfs_handle()};
    i32 w = to_wide(to, (u32)strlen(to), i.name, countof(i.name));
    if (w < 0) return STATUS_OBJECT_NAME_INVALID;
    i.len = (ULONG)w * 2;
    IO_STATUS_BLOCK io;
    return NtSetInformationFile(h, &io, &i, sizeof i, INFO_RENAME_EX);
}

static NTSTATUS swap_files(HANDLE h, const char *a, HANDLE other, const char *b)
{
    char aside[1100];
    snprintf(aside, sizeof aside, "%s.%llx", b, mach_time());
    NTSTATUS st = rename_to(other, aside, false);
    if (st < 0) return st;
    st = rename_to(h, b, false);
    if (st < 0) return rename_to(other, b, false), st;
    return rename_to(other, a, false);
}

static Ret move_path(i32 d1, const char *from, i32 d2, const char *to, u32 flags)
{
    char a[1024], b[1024];
    i32 err = path_at(d1, from, false, a);
    if (!err) err = path_at(d2, to, false, b);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(a, DELETE, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err), other = nullptr;
    if (!h) return fail(err);
    if (flags & 2 && !(other = vfs_open_real(b, DELETE, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err))) return NtClose(h), fail(err);
    NTSTATUS st = other ? swap_files(h, a, other, b) : rename_to(h, b, !(flags & 4));
    NtClose(h);
    if (other) NtClose(other);
    vfs_forget_all();
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret make_dir(i32 dir, const char *path, u32 mode)
{
    char real[1024];
    i32 err = path_at(dir, path, true, real);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(real, FILE_READ_ATTRIBUTES, FILE_CREATE, FILE_DIRECTORY_FILE, S_DIR | (mode & 07777 & ~task->umask), &err);
    if (!h) return fail(err);
    NtClose(h);
    vfs_forget(real);
    return ok(0);
}

static Ret make_link(const char *target, i32 dir, const char *path)
{
    char real[1024];
    i32 err = path_at(dir, path, false, real);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(real, GENERIC_WRITE | DELETE, FILE_CREATE, FILE_OPEN_REPARSE_POINT | FILE_NON_DIRECTORY_FILE, 0, &err);
    if (!h) return fail(err);
    u32 n = (u32)strlen(target);
    u8 buf[2100];
    if (n > 2048) return NtClose(h), fail(ENAMETOOLONG);
    u32 tag = 0xA000001D, version = 2;
    u16 len = (u16)(n + 4);
    memset(buf, 0, 12);
    memcpy(buf, &tag, 4);
    memcpy(buf + 4, &len, 2);
    memcpy(buf + 8, &version, 4);
    memcpy(buf + 12, target, n);
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtFsControlFile(h, nullptr, nullptr, nullptr, &io, 0x900A4, buf, n + 12, nullptr, 0);
    NtClose(h);
    vfs_forget(real);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret hard_link(i32 d1, const char *from, i32 d2, const char *to, bool follow)
{
    char a[1024], b[1024];
    i32 err = path_at(d1, from, follow, a);
    if (!err) err = path_at(d2, to, false, b);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(a, FILE_WRITE_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err);
    if (!h) return fail(err);
    struct {
        ULONG replace;
        HANDLE root;
        ULONG len;
        wchar_t name[2048];
    } i = {.root = vfs_handle()};
    i.len = (ULONG)to_wide(b, (u32)strlen(b), i.name, countof(i.name)) * 2;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtSetInformationFile(h, &io, &i, sizeof i, 11);
    NtClose(h);
    vfs_forget(b);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret set_mode(HANDLE h, u32 mode)
{
    Stat s;
    i32 err = stat_handle(h, &s);
    if (err) return fail(err);
    u32 v = (s.mode & S_FMT) | (mode & 07777);
    NTSTATUS st = set_lx(h, LX_MODE, v);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret set_times(HANDLE h, const i64 *t)
{
    struct {
        i64 birth, access, write, change;
        ULONG attrs;
    } b = {};
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    i64 n = (i64)((u64)now.dwHighDateTime << 32 | now.dwLowDateTime);
    b.access = t ? nt_time(t) : n;
    b.write = t ? nt_time(t + 2) : n;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtSetInformationFile(h, &io, &b, sizeof b, INFO_BASIC);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret on_path(i32 dir, const char *path, bool follow, ACCESS_MASK access, Ret (*fn)(HANDLE, const void *), const void *arg)
{
    char real[1024];
    i32 err = path_at(dir, path, follow, real);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(real, access, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err);
    if (!h) return fail(err);
    Ret r = fn(h, arg);
    NtClose(h);
    return r;
}

static Ret owner_fn(HANDLE h, const void *p)
{
    const u32 *v = p;
    NTSTATUS st = v[0] == ~0u ? 0 : set_lx(h, LX_UID, v[0]);
    if (st >= 0 && v[1] != ~0u) st = set_lx(h, LX_GID, v[1]);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret flags_fn(HANDLE h, const void *p)
{
    NTSTATUS st = set_lx(h, LX_FLAGS, *(const u32 *)p);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret mode_fn(HANDLE h, const void *p) { return set_mode(h, *(const u32 *)p); }
static Ret times_fn(HANDLE h, const void *p) { return set_times(h, p); }

typedef struct {
    u32 common;
    const u8 *at, *end;
} NewAttributes;

static Ret attributes_fn(HANDLE h, const void *arg)
{
    NewAttributes a = *(const NewAttributes *)arg;
    struct {
        i64 birth, access, write, change;
        ULONG attrs;
    } b = {};
    for (u32 left = a.common; left; left &= left - 1) {
        u32 bit = left & -left, size = bit & 0x40078100 ? 4 : bit & 0x10003E00 ? 16 : bit == 0x4000 ? 32 : bit == 0x400000 ? 8 : 0;
        if (!size || a.at + size > a.end) return fail(EINVAL);
        u32 v = rd32(a.at);
        i64 t[2];
        if (size == 16) memcpy(t, a.at, 16);
        Ret r = {};
        switch (bit) {
        case 0x200: b.birth = nt_time(t); break;
        case 0x400: b.write = nt_time(t); break;
        case 0x1000: b.access = nt_time(t); break;
        case 0x8000: r = owner_fn(h, (u32[]){v, ~0u}); break;
        case 0x10000: r = owner_fn(h, (u32[]){~0u, v}); break;
        case 0x20000: r = set_mode(h, v); break;
        case 0x40000: r = flags_fn(h, &v); break;
        }
        if (r.err) return r;
        a.at += size;
    }
    if (!(a.common & 0x1600)) return ok(0);
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtSetInformationFile(h, &io, &b, sizeof b, INFO_BASIC);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret set_attributes(i32 dir, const char *path, i32 fd, const u32 *list, u64 from, u64 size, u32 opts)
{
    constexpr ACCESS_MASK ACCESS = FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA;
    NewAttributes a = {list[1], (const u8 *)from, (const u8 *)from + size};
    if (path) return on_path(dir, path, !(opts & 1), ACCESS, attributes_fn, &a);
    File *f = file_get(fd);
    HANDLE h = f && f->h ? reopen(f->h, ACCESS) : nullptr;
    if (!h) return fail(f ? EINVAL : EBADF);
    Ret r = attributes_fn(h, &a);
    NtClose(h);
    return r;
}

static Ret truncate_handle(HANDLE h, const void *p)
{
    i64 size = *(const i64 *)p;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtSetInformationFile(h, &io, &size, 8, INFO_EOF);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret control(i32 fd, u32 cmd, u64 arg)
{
    File *f = file_get(fd);
    if (!f) return fail(EBADF);
    switch (cmd) {
    case 0: case 67: {
        i32 n = fd_add(f, cmd == 67, (i32)arg);
        return n < 0 ? fail(EMFILE) : ok((u64)n);
    }
    case 1: return ok(task->fds[fd].cloexec);
    case 2: task->fds[fd].cloexec = arg & 1; return ok(0);
    case 3: return ok(f->flags & (O_ACCMODE | O_NONBLOCK | O_APPEND));
    case 4: f->flags = (f->flags & ~(O_NONBLOCK | O_APPEND)) | ((u32)arg & (O_NONBLOCK | O_APPEND)); return ok(0);
    case 7: case 8: case 9: case 10: case 66: case 90: case 91: case 92: case 93: case 94: return file_lock(f, cmd, arg);
    case 42: case 44: case 45: case 48: case 51: case 62: case 64: case 68: case 73: case 74: case 85: case 95: case 99: case 104: return ok(0);
    case 50: case 102: snprintf((char *)arg, 1024, "/%s", f->path); return ok(0);
    case 59: return ok(0);
    case 61: case 83: case 97: *(u64 *)arg = ((u64 *)arg)[1]; return ok(0);
    case 98: return ok(0);
    case 63: return ok(0);
    }
    tracef("fcntl %u\n", cmd);
    return fail(EINVAL);
}

static Ret ioctl(i32 fd, u32 cmd, u64 arg)
{
    File *f = file_get(fd);
    if (!f) return fail(EBADF);
    if (cmd == 0x80187301 && !strcmp(f->path, "dev/fsevents")) {
        lock();
        Sock *s = sock_new(SOCK_DGRAM);
        unlock();
        i32 n = fd_add(file_new(nullptr, F_SOCKET, 0, "fsevents", s), false, 0);
        if (n < 0) return fail(EMFILE);
        **(i32 **)(arg + 16) = n;
        return ok(0);
    }
    if ((cmd >> 8 & 0xFF) == 's' && !strcmp(f->path, "fsevents")) return ok(0);
    if (f->kind == F_SOCKET && cmd == 0xC0644E03) return sock_control(f->obj, arg);
    if (f->kind == F_SOCKET && (cmd >> 8 & 0xFF) == 'i') return net_control(cmd, arg);
    switch (cmd) {
    case 0x20006601: case 0x20006602: case 0x800C6502: return ok(0);
    case 0x4004667F: {
        i64 n;
        bool eof;
        lock();
        file_ready(f, false, &n, &eof);
        unlock();
        *(u32 *)arg = (u32)n;
        return ok(0);
    }
    case 0x8004667E: f->flags = *(u32 *)arg ? f->flags | O_NONBLOCK : f->flags & ~O_NONBLOCK; return ok(0);
    }
    return f->kind == F_TTY ? tty_control(f, cmd, arg) : fail(ENOTTY);
}

static u32 entry_count(const char *real)
{
    i32 err;
    u32 n = 0;
    u8 buf[DIR_BUF];
    IO_STATUS_BLOCK io;
    HANDLE h = vfs_open_real(real, FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, 0, &err);
    if (!h) return 0;
    while (NtQueryDirectoryFile(h, nullptr, nullptr, nullptr, &io, buf, sizeof buf, INFO_ID_FULL_DIR, FALSE, nullptr, FALSE) >= 0)
        for (u32 at = 0, next = 1; next; at += next, n++) next = rd32(buf + at);
    NtClose(h);
    return n > 2 ? n - 2 : 0;
}

static u64 parent_of(const char *real)
{
    char up[1024];
    Stat s;
    strcpy(up, real);
    char *slash = strrchr(up, '/');
    *(slash ? slash : up) = 0;
    return *real && !stat_real(up, &s) ? s.ino : 1;
}

static u32 pack_attributes(const Stat *s, const char *real, const u32 *list, u32 opts, u8 *tmp)
{
    if (trace) tracef("  attributes %x %x %x %x %x options %x of %s\n", list[1], list[2], list[3], list[4], list[5], opts, real);
    u32 common = list[1], vol = list[2], dirs = list[3], files = list[4], more = opts & 0x20 ? list[5] : 0, type = s->mode & S_FMT;
    const char *leaf = strrchr(real, '/'), *volume = "Macintosh HD";
    char full[1040];
    snprintf(full, sizeof full, "/%s", real);
    struct {
        u8 *at;
        const char *text;
    } refs[6];
    u32 nrefs = 0;
    bool dir = type == S_DIR, all = opts & 8;
    u8 *p = tmp + 4;
#define REF(v) (refs[nrefs].at = p, refs[nrefs++].text = (v), p += 8)
#define PUT(T, v) do { T x_ = (v); memcpy(p, &x_, sizeof x_); p += sizeof x_; } while (0)
    if (common & 0x80000000) {
        u32 got[5] = {common & 0xDFFFFFFF, vol, dir ? dirs : 0, dir ? 0 : files, more};
        memcpy(p, got, 20), p += 20;
    }
    if (common & 1) REF(*real ? leaf ? leaf + 1 : real : volume);
    if (common & 2) PUT(u32, s->dev);
    if (common & 4) PUT(u64, s->dev | 26ull << 32);
    if (common & 8) PUT(u32, type == S_DIR ? 2 : type == S_LNK ? 5 : type == 0020000 ? 4 : 1);
    if (common & 0x10) PUT(u32, 24);
    if (common & 0x20) PUT(u64, s->ino);
    if (common & 0x40) PUT(u64, s->ino);
    u64 parent = common & 0x4000080 ? parent_of(real) : 0;
    if (common & 0x80) PUT(u64, parent);
    if (common & 0x100) PUT(u32, 0x7E);
    const i64 t[4] = {s->btime, s->mtime, s->ctime, s->atime};
    for (u32 i = 0; i < 4; i++)
        if (common & 0x200 << i) {
            PUT(i64, t[i] / 1000000000);
            PUT(i64, t[i] % 1000000000);
        }
    if (common & 0x2000) memset(p, 0, 16), p += 16;
    if (common & 0x4000) memset(p, 0, 32), p += 32;
    if (common & 0x8000) PUT(u32, s->uid);
    if (common & 0x10000) PUT(u32, s->gid);
    if (common & 0x20000) PUT(u32, s->mode);
    if (common & 0x40000) PUT(u32, s->flags);
    if (common & 0x80000) PUT(u32, 0);
    if (common & 0x100000) PUT(u32, 0);
    if (common & 0x200000) PUT(u32, 7);
    if (common & 0x400000) PUT(u64, 8);
    if (common & 0x800000) memset(p, 0, 16), p += 16;
    if (common & 0x1000000) memset(p, 0, 16), p += 16;
    if (common & 0x2000000) PUT(u64, s->ino);
    if (common & 0x4000000) PUT(u64, parent);
    if (common & 0x8000000) REF(full);
    if (common & 0x10000000) {
        PUT(i64, s->btime / 1000000000);
        PUT(i64, s->btime % 1000000000);
    }
    if (common & 0x40000000) PUT(u32, 0);
    if (vol) {
        static const u64 cap[4] = {0x3FFFFF000A6E07, 0, 0x3FFFFF03FFFFFF, 0};
        static const u32 sets[10] = {0xFFFFFFFF, 0xFFFFFFFF, 0x3F, 0x3FFF, 0x7FC, 0xFFFFFFFF, 0xFFFFFFFF, 0x3F, 0x3FFF, 0x7FC};
        if (vol & 1) PUT(u32, 26);
        if (vol & 2) PUT(u32, 0x4244);
        if (vol & 4) PUT(u64, 1ull << 40);
        if (vol & 8) PUT(u64, 1ull << 39);
        if (vol & 0x10) PUT(u64, 1ull << 39);
        if (vol & 0x800000) PUT(u64, 1ull << 39);
        if (vol & 0x20) PUT(u64, 4096);
        if (vol & 0x40) PUT(u64, 4096);
        if (vol & 0x80) PUT(u32, 1 << 20);
        if (vol & 0x100) PUT(u32, 1000000);
        if (vol & 0x200) PUT(u32, 900000);
        if (vol & 0x400) PUT(u32, 100000);
        if (vol & 0x800) PUT(u32, ~0u);
        if (vol & 0x1000) REF("/");
        if (vol & 0x2000) REF(volume);
        if (vol & 0x4000) PUT(u32, 0x4800D000);
        if (vol & 0x8000) REF("/dev/disk1s1");
        if (vol & 0x10000) PUT(u64, 0);
        if (vol & 0x20000) memcpy(p, cap, 32), p += 32;
        if (vol & 0x40000) memcpy(p, "QuinceRootVolume", 16), p += 16;
        if (vol & 0x80000) PUT(u32, 0);
        if (vol & 0x10000000) PUT(u64, 0);
        if (vol & 0x20000000) PUT(u64, 0);
        if (vol & 0x40000000) memcpy(p, sets, 40), p += 40;
        if (vol & 0x100000) REF("apfs");
        if (vol & 0x200000) PUT(u32, 0);
        if (vol & 0x400000) PUT(u32, 0);
    }
    if (dir || all) {
        if (dirs & 1) PUT(u32, s->nlink);
        if (dirs & 2) PUT(u32, dir ? entry_count(real) : 0);
        if (dirs & 4) PUT(u32, !*real);
        if (dirs & 8) PUT(u64, s->alloc);
        if (dirs & 0x10) PUT(u32, 4096);
        if (dirs & 0x20) PUT(u64, s->size);
    }
    if (!dir || all) {
        if (files & 1) PUT(u32, s->nlink);
        if (files & 2) PUT(u64, s->size);
        if (files & 4) PUT(u64, s->alloc);
        if (files & 8) PUT(u32, 4096);
        if (files & 0x20) PUT(u32, 0);
        if (files & 0x200) PUT(u64, s->size);
        if (files & 0x400) PUT(u64, s->alloc);
        if (files & 0x1000) PUT(u64, 0);
        if (files & 0x2000) PUT(u64, 0);
    }
    if (more & 4) REF(*real ? real : ".");
    if (more & 8) PUT(u64, s->alloc);
    if (more & 0x10) PUT(u64, s->ino);
    if (more & 0x20) REF(full);
    if (more & 0x40) PUT(u32, s->dev);
    if (more & 0x80) PUT(u64, s->dev | 26ull << 32);
    if (more & 0x100) PUT(u64, s->ino);
    if (more & 0x200) PUT(u64, 0);
    if (more & 0x400) PUT(u64, 0);
    for (u32 i = 0; i < nrefs; i++) {
        u32 n = (u32)strlen(refs[i].text) + 1, ref[2] = {(u32)(p - refs[i].at), n};
        memcpy(refs[i].at, ref, 8);
        memcpy(p, refs[i].text, n);
        memset(p + n, 0, 4);
        p += (n + 3) & ~3u;
    }
    return (u32)(p - tmp);
}

static Ret attributes(i32 dir, const char *path, i32 fd, const u32 *list, u64 buf, u64 size, u32 opts)
{
    Stat s;
    char real[1024];
    i32 err;
    if (path) {
        bool follow = !(opts & 1);
        err = stat_path(dir, path, follow, &s);
        if (!err) err = path_at(dir, path, follow, real);
    } else {
        File *f = file_get(fd);
        if (!f) return fail(EBADF);
        err = stat_file(f, &s);
        strcpy(real, f->path);
    }
    if (err) return fail(err);
    u8 tmp[4096];
    u32 total = pack_attributes(&s, real, list, opts, tmp);
    memcpy(tmp, &total, 4);
    memcpy((void *)buf, tmp, min(size, (u64)total));
    return ok(0);
}

static Ret path_limit(u32 what)
{
    static const u32 v[28] = {0, 32767, 1024, 1024, 255, 1024, 512, 200112, 200112, 255, 0, 0, 1, 1, 1, 1, 4096, 0, 64, 4096, 4096, 4096, 1 << 30, 4096, 1024, 1, 64, 4096};
    return what && what < countof(v) ? ok(v[what]) : fail(EINVAL);
}

static Ret bulk_attributes(i32 fd, const u32 *list, u64 buf, u64 size, u32 opts)
{
    File *f = file_get(fd);
    if (!f) return fail(EBADF);
    if (f->kind != F_DIR) return fail(ENOTDIR);
    u64 count = 0, n = 0;
    char real[1900], name[800];
    bool devices = !strcmp(f->path, "dev");
    while (devices ? next_device(f, name) : next_entry(f)) {
        const u8 *e = f->dir + f->dir_pos;
        if (!devices) name[from_wide((const wchar_t *)(e + 80), rd32(e + 60) / 2, name, sizeof name - 1)] = 0;
        snprintf(real, sizeof real, "%s%s%s", f->path, *f->path ? "/" : "", name);
        Stat s;
        u8 tmp[4096];
        if (strcmp(name, ".") && strcmp(name, "..") && !stat_real(real, &s)) {
            u32 total = pack_attributes(&s, real, list, opts, tmp), full = (total + 7) & ~7u;
            if (n + full > size) return count ? ok(count) : fail(ERANGE);
            memset(tmp + total, 0, full - total);
            memcpy(tmp, &full, 4);
            memcpy((u8 *)buf + n, tmp, full);
            n += full;
            count++;
        }
        if (devices) f->cookie++;
        else skip_entry(f);
    }
    return ok(count);
}

static void put_statfs(u64 to, u32 dev)
{
    ULARGE_INTEGER avail, total, free_;
    wchar_t dir[MAX_PATH];
    vfs_root(dir);
    GetDiskFreeSpaceExW(dir, &avail, &total, &free_);
    u8 *b = (u8 *)to;
    memset(b, 0, 2168);
    u32 head[2] = {4096, 1 << 20}, tail[6] = {dev, 26, 0, 26, dev == DEVICE ? 0x5000 : 0x1000, 1};
    u64 n[5] = {total.QuadPart / 4096, free_.QuadPart / 4096, avail.QuadPart / 4096, 1ull << 32, 1ull << 32};
    memcpy(b, head, 8);
    memcpy(b + 8, n, 40);
    memcpy(b + 48, tail, 24);
    strcpy((char *)b + 72, "apfs");
    strcpy((char *)b + 88, dev == DEVICE ? "/" : "/" PREBOOT);
    snprintf((char *)b + 1112, 16, "/dev/disk1s%u", dev - DEVICE + 1);
}

static Ret dup_to(i32 from, i32 to)
{
    File *f = file_get(from);
    if (!f || to < 0 || to >= FDS) return fail(EBADF);
    if (from != to) fd_put(to, f, false);
    return ok((u64)to);
}

static Ret make_pipe(u32 flags)
{
    lock();
    Sock *r = sock_new(SOCK_PIPE), *w = sock_new(SOCK_PIPE);
    sock_pair(r, w);
    unlock();
    bool gone = flags & O_CLOEXEC;
    i32 a = fd_add(file_new(nullptr, F_PIPE, flags & O_NONBLOCK, "", r), gone, 0), b = fd_add(file_new(nullptr, F_PIPE, 1 | (flags & O_NONBLOCK), "", w), gone, 0);
    return b < 0 ? fail(EMFILE) : (Ret){.v0 = (u64)a, .v1 = (u64)b};
}

static i32 find_dir(const char *path, char *real)
{
    Stat s;
    i32 err = stat_path(AT_FDCWD, path, true, &s);
    if (err) return err;
    if ((s.mode & S_FMT) != S_DIR) return ENOTDIR;
    path_at(AT_FDCWD, path, true, real);
    return 0;
}

Ret change_dir(const char *path)
{
    char real[1024];
    i32 err = find_dir(path, real);
    if (err) return fail(err);
    strcpy(task->cwd, real);
    return ok(0);
}

static Ret change_thread_dir(const char *path)
{
    char real[1024];
    i32 err = path ? find_dir(path, real) : 0;
    if (err) return fail(err);
    free(thread_dir);
    thread_dir = path ? _strdup(real) : nullptr;
    return ok(0);
}

static Ret stat_to(i32 err, const Stat *s, u64 to)
{
    if (err) return fail(err);
    put_stat(s, to);
    return ok(0);
}

static Ret access_path(i32 dir, const char *path, u32 want)
{
    Stat s;
    i32 err = stat_path(dir, path, true, &s);
    if (err) return fail(err);
    return want & 1 && !(s.mode & 0111) ? fail(EACCES) : ok(0);
}

static Ret access_list(const u8 *list, u64 size, i32 *result)
{
    const struct {
        u32 name;
        i32 want, pad[2];
    } *item = (const void *)list;
    u32 count = size < sizeof *item ? 0 : item->name / sizeof *item, name = 0;
    if (!count || item->name > size) return fail(EINVAL);
    for (u32 i = 0; i < count; i++) {
        if (item[i].name) name = item[i].name;
        if (name >= size) return fail(EINVAL);
        result[i] = access_path(AT_FDCWD, (const char *)list + name, (u32)item[i].want).err;
    }
    return ok(0);
}

static Ret read_link(i32 dir, const char *path, char *buf, u64 size)
{
    char real[1024], full[1040];
    i32 err = path_at(dir, path, false, real);
    if (err) return fail(err);
    snprintf(full, sizeof full, "/%s", real);
    i32 n = vfs_readlink(full, buf, (u32)size);
    return n < 0 ? fail(-n) : ok((u64)n);
}

static void shm_path(char out[1100], const char *name)
{
    char *p = out + sprintf(out, SHM "/");
    if (*name == '/') name++;
    for (; *name && p < out + 1000; name++) *p++ = *name == '/' ? '_' : *name;
    *p = 0;
}

Ret file_call(u32 n, const u64 *a, bool *known)
{
    i32 fd = (i32)a[0];
    const char *p0 = (const char *)a[0], *p1 = (const char *)a[1];
    File *f;
    Stat s;
    u32 mode;
    switch (n) {
    case 3: case 396: return rw(fd, (void *)a[1], a[2], nullptr, false);
    case 4: case 397: return rw(fd, (void *)a[1], a[2], nullptr, true);
    case 153: case 414: return rw(fd, (void *)a[1], a[2], (const i64 *)&a[3], false);
    case 154: case 415: return rw(fd, (void *)a[1], a[2], (const i64 *)&a[3], true);
    case 120: case 411: return rwv(fd, (const u64 *)a[1], (u32)a[2], nullptr, false);
    case 121: case 412: return rwv(fd, (const u64 *)a[1], (u32)a[2], nullptr, true);
    case 540: return rwv(fd, (const u64 *)a[1], (u32)a[2], (const i64 *)&a[3], false);
    case 541: return rwv(fd, (const u64 *)a[1], (u32)a[2], (const i64 *)&a[3], true);
    case 5: case 398: return do_open(AT_FDCWD, p0, (u32)a[1], (u32)a[2]);
    case 441: return do_open(AT_FDCWD, p0, (u32)a[3], (u32)a[4]);
    case 484: return do_open(AT_FDCWD, p0, (u32)a[3], (u32)a[6]);
    case 442: return file_call(6, a, known);
    case 485: return file_call(4, (u64[]){a[0], a[2], a[3]}, known);
    case 486: return file_call(154, (u64[]){a[0], a[2], a[3], a[4]}, known);
    case 487: return file_call(121, (u64[]){a[0], a[2], a[3]}, known);
    case 266: case 267: {
        char path[1100];
        shm_path(path, p0);
        return n == 266 ? do_open(AT_FDCWD, path, (u32)a[1], (u32)a[2]) : file_call(10, (u64[]){(u64)path}, known);
    }
    case 463: case 464: return do_open(fd, p1, (u32)a[2], (u32)a[3]);
    case 216: return do_open(AT_FDCWD, p0, (u32)a[1], (u32)a[4]);
    case 6: case 399: {
        i32 err = fd_close(fd);
        return err ? fail(err) : ok(0);
    }
    case 9: return hard_link(AT_FDCWD, p0, AT_FDCWD, p1, true);
    case 471: return hard_link(fd, p1, (i32)a[2], (const char *)a[3], a[4] & 0x40);
    case 10: return remove_path(AT_FDCWD, p0, false);
    case 137: return remove_path(AT_FDCWD, p0, true);
    case 472: return remove_path(fd, p1, a[2] & (AT_REMOVEDIR | AT_REMOVEDIR_DATALESS));
    case 12: return change_dir(p0);
    case 13: if (!(f = file_get(fd))) return fail(EBADF); strcpy(task->cwd, f->path); return ok(0);
    case 348: return change_thread_dir(p0);
    case 349:
        if (fd == -1) return change_thread_dir(nullptr);
        return (f = file_get(fd)) ? change_thread_dir(f->path) : fail(EBADF);
    case 15: mode = (u32)a[1]; return on_path(AT_FDCWD, p0, true, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA, mode_fn, &mode);
    case 467: mode = (u32)a[2]; return on_path(fd, p1, !(a[3] & AT_NOFOLLOW), FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA, mode_fn, &mode);
    case 124: return (f = file_get(fd)) ? set_mode(f->h, (u32)a[1]) : fail(EBADF);
    case 282:
        if ((i32)a[3] == -1) return ok(0);
        mode = (u32)a[3];
        return on_path(AT_FDCWD, p0, true, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA, mode_fn, &mode);
    case 283:
        if (!(f = file_get(fd))) return fail(EBADF);
        return (i32)a[3] == -1 ? ok(0) : set_mode(f->h, (u32)a[3]);
    case 16: case 364: return on_path(AT_FDCWD, p0, n == 16, FILE_READ_EA | FILE_WRITE_EA, owner_fn, (u32[]){(u32)a[1], (u32)a[2]});
    case 468: return on_path(fd, p1, !(a[4] & AT_NOFOLLOW), FILE_READ_EA | FILE_WRITE_EA, owner_fn, (u32[]){(u32)a[2], (u32)a[3]});
    case 123:
        if (!(f = file_get(fd))) return fail(EBADF);
        return f->kind == F_FILE || f->kind == F_DIR ? owner_fn(f->h, (u32[]){(u32)a[1], (u32)a[2]}) : ok(0);
    case 34: return on_path(AT_FDCWD, p0, true, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA, flags_fn, &(u32){(u32)a[1]});
    case 35: {
        File *f = file_get(fd);
        return f && f->h ? flags_fn(f->h, &(u32){(u32)a[1]}) : fail(EBADF);
    }
    case 33: return access_path(AT_FDCWD, p0, (u32)a[1]);
    case 466: return access_path(fd, p1, (u32)a[2]);
    case 284: return access_list((const u8 *)a[0], a[1], (i32 *)a[2]);
    case 41: return (f = file_get(fd)) ? ok((u64)fd_add(f, false, 0)) : fail(EBADF);
    case 90: return dup_to(fd, (i32)a[1]);
    case 42: return make_pipe(0);
    case 148: return make_pipe((u32)a[1]);
    case 54: return ioctl(fd, (u32)a[1], a[2]);
    case 57: return make_link(p0, AT_FDCWD, p1);
    case 474: return make_link(p0, (i32)a[1], (const char *)a[2]);
    case 58: return read_link(AT_FDCWD, p0, (char *)a[1], a[2]);
    case 473: return read_link(fd, p1, (char *)a[2], a[3]);
    case 60: mode = task->umask; task->umask = (u32)a[0] & 0777; return ok(mode);
    case 92: case 406: return control(fd, (u32)a[1], a[2]);
    case 95: case 408: case 187: return file_get(fd) ? ok(0) : fail(EBADF);
    case 131: return (f = file_get(fd)) ? file_flock(f, (u32)a[1]) : fail(EBADF);
    case 128: return move_path(AT_FDCWD, p0, AT_FDCWD, p1, 0);
    case 465: return move_path(fd, p1, (i32)a[2], (const char *)a[3], 0);
    case 488: return move_path(fd, p1, (i32)a[2], (const char *)a[3], (u32)a[4]);
    case 136: return make_dir(AT_FDCWD, p0, (u32)a[1]);
    case 475: return make_dir(fd, p1, (u32)a[2]);
    case 138: case 139: {
        i64 t[4], *tv = (i64 *)a[1];
        if (tv) t[0] = tv[0], t[1] = (i32)tv[1] * 1000, t[2] = tv[2], t[3] = (i32)tv[3] * 1000;
        if (n == 138) return on_path(AT_FDCWD, p0, true, FILE_WRITE_ATTRIBUTES, times_fn, tv ? t : nullptr);
        return (f = file_get(fd)) ? set_times(f->h, tv ? t : nullptr) : fail(EBADF);
    }
    case 199: return (f = file_get(fd)) ? file_seek(f, (i64)a[1], (u32)a[2]) : fail(EBADF);
    case 200: return on_path(AT_FDCWD, p0, true, GENERIC_WRITE, truncate_handle, &a[1]);
    case 201: return (f = file_get(fd)) ? truncate_handle(f->h, &a[1]) : fail(EBADF);
    case 220: return attributes(AT_FDCWD, p0, -1, (const u32 *)a[1], a[2], a[3], (u32)a[4]);
    case 461: return bulk_attributes(fd, (const u32 *)a[1], a[2], a[3], (u32)a[4]);
    case 191: case 192: return path_limit((u32)a[1]);
    case 228: return attributes(AT_FDCWD, nullptr, fd, (const u32 *)a[1], a[2], a[3], (u32)a[4]);
    case 476: return attributes(fd, p1, -1, (const u32 *)a[2], a[3], a[4], (u32)a[5]);
    case 221: return set_attributes(AT_FDCWD, p0, -1, (const u32 *)a[1], a[2], a[3], (u32)a[4]);
    case 229: return set_attributes(AT_FDCWD, nullptr, fd, (const u32 *)a[1], a[2], a[3], (u32)a[4]);
    case 524: return set_attributes(fd, p1, -1, (const u32 *)a[2], a[3], a[4], (u32)a[5]);
    case 234: case 235: case 236: case 237: case 238: case 239: case 240: case 241: return xattr_call(n, a);
    case 242: case 245:
        if (a[1] == 0x40084A6A) return *(u64 *)a[2] = 0, ok(0);
        tracef("[%u] fsctl %llx\n", task->pid, a[1]);
        return fail(ENOTTY);
    case 341: case 342: case 343:
        if (a[3]) *(u64 *)a[3] = 0;
        return file_call((u32[]){338, 340, 339}[n - 341], a, known);
    case 462: case 517: return fail(ENOTSUP);
    case 338: return stat_to(stat_path(AT_FDCWD, p0, true, &s), &s, a[1]);
    case 340: return stat_to(stat_path(AT_FDCWD, p0, false, &s), &s, a[1]);
    case 339: return (f = file_get(fd)) ? stat_to(stat_file(f, &s), &s, a[1]) : fail(EBADF);
    case 469: case 470: return stat_to(stat_path(fd, p1, !(a[3] & AT_NOFOLLOW), &s), &s, a[2]);
    case 344: return read_dir(fd, a[1], a[2], (u64 *)a[3]);
    case 345: case 346: {
        if (n == 346 && !(f = file_get(fd))) return fail(EBADF);
        i32 e = n == 345 ? stat_path(AT_FDCWD, p0, true, &s) : stat_file(f, &s);
        if (e) return fail(e);
        put_statfs(a[1], s.dev);
        return ok(0);
    }
    case 347: {
        if (!a[0]) return ok(2);
        u32 i = 0;
        for (; i < 2 && a[1] >= 2168 * (i + 1ull); i++) put_statfs(a[0] + i * 2168ull, DEVICE + i);
        return ok(i);
    }
    }
    *known = false;
    return fail(ENOSYS);
}

Ret file_random(u64 buf, u64 n)
{
    vm_touch((void *)buf, n);
    return BCryptGenRandom(nullptr, (u8 *)buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ? fail(EIO) : ok(0);
}
