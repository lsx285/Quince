#include "file.h"

enum { READ_LOCK = 1, UNLOCK, WRITE_LOCK };

typedef struct {
    i64 start, len;
    i32 pid;
    i16 type, whence;
} Flock;

struct FileLock {
    FileLock *next;
    u64 ino;
    i64 start, end;
    const void *owner;
    u32 pid;
    bool write;
};

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static FileLock *conflict(u64 ino, i64 start, i64 end, const void *owner, bool write)
{
    for (FileLock *l = K->file_locks; l; l = l->next)
        if (l->ino == ino && l->owner != owner && l->start <= end && start <= l->end && (write || l->write)) return l;
    return nullptr;
}

static void add(u64 ino, i64 start, i64 end, const void *owner, u32 pid, bool write)
{
    FileLock *l = kalloc(sizeof *l);
    *l = (FileLock){K->file_locks, ino, start, end, owner, pid, write};
    K->file_locks = l;
}

static void cut(u64 ino, i64 start, i64 end, const void *owner)
{
    for (FileLock **p = &K->file_locks, *l; (l = *p);) {
        if (l->owner != owner || (ino && l->ino != ino) || l->start > end || start > l->end) {
            p = &l->next;
            continue;
        }
        if (l->end > end) add(l->ino, end + 1, l->end, owner, l->pid, l->write);
        if (l->start < start) {
            l->end = start - 1;
            p = &l->next;
            continue;
        }
        while (*p != l) p = &(*p)->next;
        *p = l->next;
        kfree(l, sizeof *l);
    }
}

void locks_drop(u64 ino, const void *owner)
{
    if (!K->file_locks) return;
    cut(ino, 0, INT64_MAX, owner);
    wake_all(&K->file_locks);
}

static i32 set_lock(File *f, const void *owner, i64 start, i64 end, i32 type, u64 deadline)
{
    i32 err = 0;
    u64 ino = f->open->ino;
    lock();
    if (type != UNLOCK)
        while (!err && conflict(ino, start, end, owner, type == WRITE_LOCK)) {
            if (!deadline) err = EAGAIN;
            else err = sleep_on(&K->file_locks, deadline);
        }
    if (!err) {
        cut(ino, start, end, owner);
        if (type != UNLOCK) add(ino, start, end, owner, task->pid, type == WRITE_LOCK);
        wake_all(&K->file_locks);
    }
    unlock();
    return err;
}

static i32 identify(File *f, Stat *s)
{
    if (f->kind != F_FILE) return EBADF;
    i32 err = stat_handle(f->h, s);
    f->open->ino = s->ino;
    return err;
}

Ret file_flock(File *f, u32 op)
{
    Stat s;
    i32 err = identify(f, &s);
    if (!err) err = set_lock(f, f->open, 0, INT64_MAX, op & 8 ? UNLOCK : op & 2 ? WRITE_LOCK : READ_LOCK, op & 4 ? 0 : FOREVER);
    return err ? fail(err) : ok(0);
}

Ret file_lock(File *f, u32 cmd, u64 arg)
{
    Flock *k = (Flock *)arg;
    bool open = cmd >= 90;
    const void *owner = open ? (void *)f->open : task;
    Stat s;
    i32 err = identify(f, &s);
    if (err) return fail(err);
    i64 start = k->start;
    if (k->whence == 1) start += file_seek(f, 0, 1).v0;
    else if (k->whence == 2) start += (i64)s.size;
    i64 end = k->len > 0 ? start + k->len - 1 : k->len < 0 ? start - 1 : INT64_MAX;
    if (k->len < 0) start += k->len;
    if (start < 0 || k->type < READ_LOCK || k->type > WRITE_LOCK) return fail(EINVAL);
    if (cmd == 7 || cmd == 66 || cmd == 92 || cmd == 94) {
        lock();
        FileLock *l = conflict(s.ino, start, end, owner, k->type == WRITE_LOCK);
        if (l) *k = (Flock){l->start, l->end == INT64_MAX ? 0 : l->end - l->start + 1, (i32)l->pid, l->write ? WRITE_LOCK : READ_LOCK, 0};
        else k->type = UNLOCK;
        unlock();
        return ok(0);
    }
    const i64 *limit = (const i64 *)(k + 1);
    u64 deadline = cmd == 8 || cmd == 90 ? 0 : cmd == 10 || cmd == 93 ? mach_time() + (u64)limit[0] * 1000000000 + (u64)limit[1] : FOREVER;
    err = set_lock(f, owner, start, end, k->type, deadline);
    return err ? fail(err) : ok(0);
}
