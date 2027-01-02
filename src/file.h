#pragma once
#include "kern.h"
#include "errno.h"

enum { F_FILE, F_DIR, F_TTY, F_PIPE, F_NULL, F_ZERO, F_RANDOM, F_KQUEUE, F_SOCKET, F_LINK, F_SHM, F_CONSOLE, F_AUDIO, F_DESK, F_SEM };
enum {
    O_ACCMODE = 3, O_NONBLOCK = 4, O_APPEND = 8, O_NOFOLLOW = 0x100, O_CREAT = 0x200, O_TRUNC = 0x400, O_EXCL = 0x800, O_EVTONLY = 0x8000,
    O_DIRECTORY = 0x100000, O_SYMLINK = 0x200000, O_CLOEXEC = 0x1000000, O_SHLOCK = 0x10, O_EXLOCK = 0x20, O_NOFOLLOW_ANY = 0x20000000, AT_NOFOLLOW = 0x820, SEEK_HOLE = 3, SEEK_DATA = 4, AT_REMOVEDIR = 0x80, AT_REMOVEDIR_DATALESS = 0x100,
    AT_FDCWD = -2, FDS = 10240,
};

enum { FDS_PASSED = 512 };

struct File {
    HANDLE h, at;
    u32 kind, flags, refs, size;
    void *obj;
    u8 *dir;
    u32 dir_pos, dir_len;
    bool dir_end, away, lock;
    u64 cookie;
    struct {
        u64 ino;
        u32 refs;
    } *open;
    char path[];
};

typedef struct {
    u64 ino, size, alloc, rdev;
    i64 atime, mtime, ctime, btime;
    u32 mode, nlink, attrs, dev, uid, gid, flags;
} Stat;

File *file_new(HANDLE h, u32 kind, u32 flags, const char *path, void *obj);
File *file_get(i32 fd);
void files_release(void);
void file_drop(File *f);
File *file_export(File *f);
File *file_import(File *f);
i32 fd_add(File *f, bool cloexec, i32 from);
i32 fd_put(i32 fd, File *f, bool cloexec);
i32 fd_close(i32 fd);
Ret do_open(i32 dir, const char *path, u32 flags, u32 mode);
Ret change_dir(const char *path);
i32 path_at(i32 dir, const char *path, bool follow, char *real);
#define SHM "/private/var/run/quince.shm"

void sem_drop(Sem *s);
Ret file_call(u32 n, const u64 *a, bool *known);
i32 stat_handle(HANDLE h, Stat *s);
i32 stat_path(i32 dir, const char *path, bool follow, Stat *s);
Ret file_random(u64 buf, u64 n);
Ret file_seek(File *f, i64 off, u32 whence);
Ret file_lock(File *f, u32 cmd, u64 arg);
Ret sign_call(u32 pid, u32 op, u64 buf, u64 size);
Ret xattr_call(u32 n, const u64 *a);
Ret file_flock(File *f, u32 op);
void locks_drop(u64 ino, const void *owner);

Sock *sock_new(u32 type);
void sock_pair(Sock *a, Sock *b);
void sock_close(Sock *s);
Ret sock_read(File *f, void *buf, u64 n, u32 flags);
Ret sock_write(File *f, const void *buf, u64 n, u32 flags);
Ret sock_call(u32 n, const u64 *a, bool *known);
u64 sock_space(const Sock *s, bool *eof);
u32 sock_state(const Sock *s);
void sock_push(Sock *to, const void *buf, u64 n);
void sock_wake(Sock *s);
void sock_flush(Sock *s);
void sock_shut(Sock *s);
void sock_unref(Sock *s);
u64 sock_take(Sock *s, u8 *buf, u64 n, bool peek);
void sock_pend(Sock *l, Sock *s);

void net_start(void);
Ret net_list(const u32 *mib, u64 old, u64 len);
Ret net_control(u32 cmd, u64 arg);
void net_describe(HANDLE to);
u64 audio_read(void *buf, u64 n);
u64 audio_write(const void *buf, u64 n);
i32 desk_read(void *buf, u64 n);
void desk_write(const void *buf, u64 n);
void audio_start(void);
u32 net_route(const u8 *request, u64 n, u8 *reply, u32 room);
u32 net_source(const u8 *request, u8 *reply);
Ret sock_control(Sock *s, u64 arg);
Ret path_open(void);
Ret path_act(const u64 *a);
void net_kick(Sock *p);
i32 net_open(u32 family, u32 type, u32 protocol, Sock **out);
i32 net_bind(Sock *s, const u8 *sa, u32 len);
i32 net_listen(Sock *s, u32 backlog);
i32 net_connect(Sock *s, const u8 *sa, u32 len, bool wait);
i32 net_set(Sock *s, u32 level, u32 name, const void *data, u32 size);
i32 net_get(Sock *s, u32 level, u32 name, void *data, u32 *size);

bool tty_name(const char *name);
File *tty_open(const char *name, u32 flags, i32 *err);
bool tty_close(Sock *s);
void tty_leave(const Task *t);
i32 tty_stat(const char *name, const Sock *s, Stat *out);
Ret tty_read(File *f, void *buf, u64 n);
Ret tty_write(File *f, const u8 *buf, u64 n);
Ret tty_control(File *f, u32 cmd, u64 arg);

Ret event_call(Cpu *c, u32 n, const u64 *a, bool *known);
void kq_close(Kq *q);
void notes_forget(File *f, i32 fd);
u64 pool_timers(Task *t);
bool file_ready(File *f, bool write, i64 *data, bool *eof);

Ret pool_call(Cpu *c, u32 n, const u64 *a, bool *known);
void pool_create(Task *t);
u32 pool_events(Kq *q, u64 list, u32 room, u64 *top, u32 bucket);
Ret kq_change(Kq *q, const u64 *changes, u32 n, u32 size, u64 out, u32 nout, u32 *errors);

Ret sync_call(u32 n, const u64 *a, bool *known);
Ret signal_call(Cpu *c, u32 n, const u64 *a, bool *known);
Ret do_ptrace(u32 op, u32 pid, u64 at, u32 data);
Ret task_call(Cpu *c, u32 n, const u64 *a, bool *known);
_Noreturn void task_exit(u32 status);
