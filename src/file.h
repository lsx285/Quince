#pragma once
#include "kern.h"
#include "errno.h"

enum { F_FILE, F_DIR, F_TTY, F_PIPE, F_NULL, F_ZERO, F_RANDOM, F_KQUEUE, F_SOCKET, F_LINK };
enum {
    O_ACCMODE = 3, O_NONBLOCK = 4, O_APPEND = 8, O_NOFOLLOW = 0x100, O_CREAT = 0x200, O_TRUNC = 0x400, O_EXCL = 0x800, O_EVTONLY = 0x8000,
    O_DIRECTORY = 0x100000, O_SYMLINK = 0x200000, O_CLOEXEC = 0x1000000, O_NOFOLLOW_ANY = 0x20000000,
    AT_FDCWD = -2, FDS = 10240,
};

typedef struct {
    HANDLE h, at;
    u32 kind, flags;
    volatile long refs;
    u8 *dir;
    u32 dir_pos, dir_len;
    bool dir_end;
    u64 cookie;
    char path[];
} File;

typedef struct {
    u64 ino, size, alloc, rdev;
    i64 atime, mtime, ctime, btime;
    u32 mode, nlink, attrs;
} Stat;

void files_init(void);
File *file_get(i32 fd);
i32 fd_add(File *f, bool cloexec, i32 from);
extern char cwd[1024];
i32 path_at(i32 dir, const char *path, bool follow, char *real);
Ret file_call(u32 n, const u64 *a, bool *known);
i32 stat_handle(HANDLE h, Stat *s);
Ret file_random(u64 buf, u64 n);
