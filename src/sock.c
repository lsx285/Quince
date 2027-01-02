#include "file.h"

enum { PF_SYSTEM = 32, SYSPROTO_EVENT = 1, MSG_PEEK = 2, MSG_WAITALL = 0x40, MSG_DONTWAIT = 0x80, SIGPIPE = 13, ROOM = 65536 };

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static void fire(Sock *s, i32 filter)
{
    for (Note *n = s->notes, *next; n; n = next) {
        next = n->peer;
        if (n->filter == filter) notes_fire(n, ~0u);
    }
    poll_wake();
}

Sock *sock_new(u32 type)
{
    Sock *s = kalloc(sizeof *s);
    s->type = type;
    s->refs = s->users = 1;
    s->limit = ROOM;
    s->ino = ++K->next_tid;
    s->pid = task ? task->pid : 1;
    return s;
}

void sock_pair(Sock *a, Sock *b)
{
    a->peer = b;
    b->peer = a;
    a->refs++;
    b->refs++;
}

static void chunk_free(Chunk *c)
{
    for (u32 i = 0; i < c->nfiles; i++)
        if (c->files[i]) file_drop(c->files[i]);
    if (c->files) kfree(c->files, c->nfiles * sizeof(File *));
    kfree(c, sizeof *c + c->cap);
}

static void sock_unref(Sock *s)
{
    if (!--s->refs) kfree(s, sizeof *s);
}

static void forget_name(Sock *s)
{
    if (!s->name[0]) return;
    Sock **p = &K->names;
    while (*p && *p != s) p = &(*p)->name_next;
    if (*p) *p = s->name_next;
}

static void shut(Sock *s)
{
    s->closed = true;
    forget_name(s);
    while (s->head) {
        Chunk *c = s->head;
        s->head = c->next;
        chunk_free(c);
    }
    s->tail = nullptr;
    while (s->pending) {
        Sock *p = s->pending;
        s->pending = p->pending_next;
        shut(p);
        sock_unref(p);
    }
    Sock *p = s->peer;
    s->peer = nullptr;
    if (p) {
        wake_all(p);
        wake_all(&s->queued);
        fire(p, -1);
        fire(p, -2);
        sock_unref(p);
    }
    note_detach_all(&s->notes);
}

void sock_shut(Sock *s)
{
    shut(s);
    sock_unref(s);
}

void sock_close(Sock *s)
{
    if (--s->users || (s->pty && !tty_close(s))) return;
    sock_shut(s);
}

void sock_wake(Sock *s)
{
    wake_all(s);
    fire(s, -1);
}

static bool at_end(const Sock *s) { return s->shut_read || !s->peer || s->peer->closed || s->peer->shut_write; }

static i32 push(Sock *to, const void *buf, u64 n, File **files, u32 nfiles)
{
    Chunk *t = to->tail;
    bool apart = to->type == SOCK_DGRAM || to->lines;
    if (!apart && !nfiles && t && t->cap - t->at - t->len >= n) {
        memcpy(t->data + t->at + t->len, buf, n);
        t->len += (u32)n;
    } else {
        u32 cap = (u32)max(n, 4096 - sizeof(Chunk));
        if (apart) cap = (u32)n;
        Chunk *c = kalloc(sizeof *c + cap);
        c->cap = cap;
        c->len = (u32)n;
        c->files = files;
        c->nfiles = nfiles;
        memcpy(c->data, buf, n);
        if (t) t->next = c;
        else to->head = c;
        to->tail = c;
    }
    to->queued += (u32)n;
    wake_all(to);
    fire(to, -1);
    return 0;
}

static void pop(Sock *s)
{
    Chunk *c = s->head;
    s->head = c->next;
    if (!s->head) s->tail = nullptr;
    chunk_free(c);
}

void sock_push(Sock *to, const void *buf, u64 n) { push(to, buf, n, nullptr, 0); }

void sock_flush(Sock *s)
{
    while (s->head) pop(s);
    s->queued = 0;
    wake_all(&s->queued);
    if (s->peer) fire(s->peer, -2);
}

static i32 wait_data(Sock *s, bool block)
{
    while (!s->head) {
        if (s->error) {
            i32 e = s->error;
            s->error = 0;
            return e;
        }
        if (at_end(s) && s->type != SOCK_DGRAM) return 0;
        if (!block) return EAGAIN;
        i32 r = sleep_on(s, FOREVER);
        if (r) return r;
    }
    return 0;
}

static u64 take(Sock *s, u8 *buf, u64 n, bool peek)
{
    u64 got = 0;
    for (Chunk *c = s->head, *next; c && got < n; c = next) {
        next = c->next;
        if (got && c->nfiles) break;
        u32 part = (u32)min(n - got, (u64)c->len);
        memcpy(buf + got, c->data + c->at, part);
        got += part;
        if (!peek) {
            c->at += part;
            c->len -= part;
            s->queued -= part;
            if (s->type == SOCK_DGRAM) s->queued -= c->len;
            if (!c->len || s->type == SOCK_DGRAM) pop(s);
        }
        if (s->type == SOCK_DGRAM || s->lines) break;
    }
    if (got && !peek) {
        wake_all(&s->queued);
        if (s->peer) fire(s->peer, -2);
    }
    return got;
}

Ret sock_read(File *f, void *buf, u64 n, u32 flags)
{
    Sock *s = f->obj;
    if (!n) return ok(0);
    lock();
    i32 err = wait_data(s, !(f->flags & O_NONBLOCK || flags & MSG_DONTWAIT));
    u64 got = err ? 0 : take(s, buf, n, flags & MSG_PEEK);
    while (!err && flags & MSG_WAITALL && got < n && !at_end(s)) {
        err = wait_data(s, true);
        if (!err) got += take(s, (u8 *)buf + got, n - got, false);
    }
    unlock();
    return got ? ok(got) : err ? fail(err) : ok(0);
}

static Ret send_files(File *f, const void *buf, u64 n, u32 flags, File **files, u32 nfiles)
{
    Sock *s = f->obj;
    u64 done = 0;
    i32 err = 0;
    lock();
    do {
        Sock *p = s->peer;
        if (!p || p->closed || s->shut_write || p->shut_read) {
            err = p || s->type == SOCK_PIPE || s->type == SOCK_STREAM ? EPIPE : ENOTCONN;
            break;
        }
        u64 part = min(n - done, (u64)ROOM);
        if (p->queued && p->queued + (s->type == SOCK_DGRAM || part <= 512 ? part : 1) > p->limit) {
            if (s->type == SOCK_DGRAM) err = ENOBUFS;
            else if (f->flags & O_NONBLOCK || flags & MSG_DONTWAIT) err = EAGAIN;
            else err = sleep_on(&p->queued, FOREVER);
            continue;
        }
        if (s->type != SOCK_DGRAM) part = min(part, (u64)(p->limit - p->queued));
        push(p, (const u8 *)buf + done, part, files, nfiles);
        files = nullptr;
        nfiles = 0;
        done += part;
    } while (!err && done < n);
    if (err == EPIPE && !(flags & 0x80000)) signal_task(task, SIGPIPE, self);
    unlock();
    return done || !err ? ok(done) : fail(err);
}

Ret sock_write(File *f, const void *buf, u64 n, u32 flags) { return n ? send_files(f, buf, n, flags, nullptr, 0) : ok(0); }

u64 sock_space(const Sock *s, bool *eof)
{
    *eof = at_end(s);
    return !s->peer || s->peer->queued >= s->peer->limit ? 0 : s->peer->limit - s->peer->queued;
}

static File *socket_of(i32 fd, i32 *err)
{
    File *f = file_get(fd);
    *err = !f ? EBADF : f->kind != F_SOCKET ? ENOTSOCK : 0;
    return f;
}

static Ret new_fd(Sock *s, u32 kind, u32 flags)
{
    i32 fd = fd_add(file_new(nullptr, kind, flags, "", s), false, 0);
    return fd < 0 ? fail(EMFILE) : ok((u64)fd);
}

static i32 address(const u8 *sa, u32 len, char *real, bool follow)
{
    if (len < 3 || sa[1] != 1) return sa[1] == 2 || sa[1] == 30 ? ENETUNREACH : EAFNOSUPPORT;
    char path[256] = {};
    memcpy(path, sa + 2, min(len - 2, sizeof path - 1));
    return path_at(AT_FDCWD, path, follow, real);
}

static Sock *named(const char *real)
{
    Sock *s = K->names;
    while (s && strncmp(s->name, real, sizeof s->name)) s = s->name_next;
    return s;
}

static Ret bind_name(Sock *s, const u8 *sa, u32 len)
{
    char real[1024];
    if (sa[1] == 2 || sa[1] == 30) return ok(0);
    i32 err = address(sa, len, real, true);
    if (err) return fail(err);
    HANDLE h = vfs_open_real(real, FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA, FILE_CREATE, FILE_NON_DIRECTORY_FILE, 0140755, &err);
    if (!h) return fail(err == EEXIST ? EADDRINUSE : err);
    NtClose(h);
    vfs_forget(real);
    lock();
    strncpy(s->name, real, sizeof s->name - 1);
    s->name_next = K->names;
    K->names = s;
    unlock();
    return ok(0);
}

static Ret connect_to(Sock *s, const u8 *sa, u32 len)
{
    char real[1024];
    i32 err = address(sa, len, real, true);
    if (err) return fail(err);
    lock();
    Sock *l = named(real);
    if (!l) err = ECONNREFUSED;
    else if (s->type == SOCK_DGRAM) s->peer = l, l->refs++;
    else if (s->peer) err = EISCONN;
    else if (!l->listening || l->npending >= max(l->backlog, 1u)) err = ECONNREFUSED;
    else {
        Sock *n = sock_new(SOCK_STREAM);
        strcpy(n->name, "");
        n->pid = l->pid;
        sock_pair(s, n);
        Sock **p = &l->pending;
        while (*p) p = &(*p)->pending_next;
        *p = n;
        l->npending++;
        wake_all(l);
        fire(l, -1);
    }
    unlock();
    return err ? fail(err) : ok(0);
}

static Ret accept_from(File *f, u64 sa, u64 len)
{
    Sock *l = f->obj;
    i32 err = 0;
    lock();
    while (!err && !l->pending) err = f->flags & O_NONBLOCK ? EAGAIN : sleep_on(l, FOREVER);
    Sock *s = l->pending;
    if (!err) {
        l->pending = s->pending_next;
        s->pending_next = nullptr;
        l->npending--;
    }
    unlock();
    if (err) return fail(err);
    if (sa && len) {
        u8 a[16] = {16, 1};
        memcpy((void *)sa, a, min(*(u32 *)len, 16u));
        *(u32 *)len = 16;
    }
    return new_fd(s, F_SOCKET, 2);
}

static Ret name_to(const Sock *s, u64 sa, u64 len)
{
    u8 a[110] = {0, 1};
    if (s && s->name[0]) a[2] = '/', strncpy((char *)a + 3, s->name, 104);
    u32 n = s && s->name[0] ? 2 + (u32)strlen((char *)a + 2) + 1 : 16;
    a[0] = (u8)n;
    memcpy((void *)sa, a, min(*(u32 *)len, n));
    *(u32 *)len = n;
    return ok(0);
}

typedef struct {
    u64 name;
    u32 namelen, pad;
    u64 iov;
    u32 niov, pad2;
    u64 control;
    u32 ncontrol;
    i32 flags;
} Header;

static Ret send_msg(File *f, const Header *h, u32 flags)
{
    const u64 *iov = (const u64 *)h->iov;
    u64 total = 0, at = 0;
    for (u32 i = 0; i < h->niov; i++) total += iov[i * 2 + 1];
    u8 *buf = malloc(total + 1);
    for (u32 i = 0; i < h->niov; at += iov[i * 2 + 1], i++) memcpy(buf + at, (void *)iov[i * 2], iov[i * 2 + 1]);
    File **files = nullptr;
    u32 nfiles = 0;
    const u32 *c = (const u32 *)h->control;
    if (c && h->ncontrol >= 12 && c[1] == 0xFFFF && c[2] == 1) {
        nfiles = (c[0] - 12) / 4;
        if (nfiles > FDS_PASSED) {
            free(buf);
            return fail(EINVAL);
        }
        lock();
        files = kalloc(max(nfiles, 1u) * sizeof *files);
        unlock();
        for (u32 i = 0; i < nfiles; i++) {
            File *s = file_get((i32)c[3 + i]);
            if (s) files[i] = file_export(s);
        }
    }
    if (h->name && !((Sock *)f->obj)->peer) connect_to(f->obj, (const u8 *)h->name, h->namelen);
    Ret r = send_files(f, buf, total, flags, files, nfiles);
    free(buf);
    return r;
}

static Ret receive_msg(File *f, Header *h, u32 flags)
{
    const u64 *iov = (const u64 *)h->iov;
    u64 total = 0, at = 0;
    Sock *s = f->obj;
    for (u32 i = 0; i < h->niov; i++) total += iov[i * 2 + 1];
    lock();
    i32 err = wait_data(s, !(f->flags & O_NONBLOCK || flags & MSG_DONTWAIT));
    File **files = nullptr;
    u32 nfiles = 0;
    if (!err && s->head && s->head->nfiles && !(flags & MSG_PEEK)) {
        files = s->head->files;
        nfiles = s->head->nfiles;
        s->head->files = nullptr;
        s->head->nfiles = 0;
    }
    unlock();
    if (err) return fail(err);
    u8 *buf = malloc(total + 1);
    lock();
    u64 got = take(s, buf, total, flags & MSG_PEEK);
    unlock();
    for (u32 i = 0; i < h->niov && at < got; i++) {
        u64 n = min(iov[i * 2 + 1], got - at);
        memcpy((void *)iov[i * 2], buf + at, n);
        at += n;
    }
    free(buf);
    u32 room = h->control ? h->ncontrol : 0, n = 0;
    u32 *c = (u32 *)h->control;
    for (u32 i = 0; i < nfiles; i++) {
        File *k = files[i];
        if (!k) continue;
        if (room >= 16 + n * 4) c[3 + n++] = (u32)fd_add(file_import(k), false, 0);
        lock();
        file_drop(k);
        unlock();
    }
    if (files) {
        lock();
        kfree(files, nfiles * sizeof *files);
        unlock();
    }
    if (n) c[0] = 12 + n * 4, c[1] = 0xFFFF, c[2] = 1;
    h->ncontrol = n ? 12 + n * 4 : 0;
    h->flags = 0;
    if (h->name) h->namelen = 0;
    return ok(got);
}

static Ret option(Sock *s, u32 level, u32 name, u64 val, u64 len)
{
    u32 v = 0;
    if (level == 0) {
        u32 pid = s->peer ? s->peer->pid : 0;
        if (name == 1) {
            u32 cred[19] = {0, task->cred.euid, 1, task->cred.egid};
            memcpy((void *)val, cred, min(*(u32 *)len, 76u));
            *(u32 *)len = 76;
            return ok(0);
        }
        if (name == 4 || name == 5) return fail(ENOATTR);
        v = pid;
    } else if (name == 0x1008) {
        v = s->type == SOCK_DGRAM ? 2 : 1;
    } else if (name == 0x1007) {
        v = (u32)s->error, s->error = 0;
    } else if (name == 0x1020) {
        v = s->queued;
    } else if (name == 0x1001 || name == 0x1002) {
        v = s->limit;
    }
    if (*(u32 *)len >= 4) *(u32 *)val = v, *(u32 *)len = 4;
    return ok(0);
}

static Ret shutdown_sock(Sock *s, u32 how)
{
    lock();
    Sock *p = s->peer;
    if (how != 1) s->shut_read = true;
    if (how) s->shut_write = true;
    wake_all(s);
    fire(s, -1);
    if (p) wake_all(p), wake_all(&p->queued), fire(p, -1), fire(p, -2);
    unlock();
    return p ? ok(0) : fail(ENOTCONN);
}

Ret sock_call(u32 n, const u64 *a, bool *known)
{
    i32 err;
    File *f;
    switch (n) {
    case 97:
        bool events = a[0] == PF_SYSTEM && a[2] == SYSPROTO_EVENT;
        if (a[0] != 1 && a[0] != 2 && a[0] != 30 && !events) return fail(EAFNOSUPPORT);
        lock();
        Sock *s = sock_new(a[1] == 2 || events ? SOCK_DGRAM : SOCK_STREAM);
        unlock();
        return new_fd(s, F_SOCKET, 2);
    case 135: {
        lock();
        Sock *x = sock_new(a[1] == 2 ? SOCK_DGRAM : SOCK_STREAM), *y = sock_new(x->type);
        sock_pair(x, y);
        unlock();
        ((i32 *)a[3])[0] = (i32)new_fd(x, F_SOCKET, 2).v0;
        ((i32 *)a[3])[1] = (i32)new_fd(y, F_SOCKET, 2).v0;
        return ok(0);
    }
    case 27: case 401: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : receive_msg(f, (Header *)a[1], (u32)a[2]);
    case 28: case 402: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : send_msg(f, (const Header *)a[1], (u32)a[2]);
    case 29: case 403:
        if (f = socket_of((i32)a[0], &err), err) return fail(err);
        if (a[5]) *(u32 *)a[5] = 0;
        vm_touch((void *)a[1], a[2]);
        return sock_read(f, (void *)a[1], a[2], (u32)a[3]);
    case 133: case 413: {
        if (f = socket_of((i32)a[0], &err), err) return fail(err);
        Sock *k = f->obj;
        if (a[4] && !k->peer) {
            Ret r = connect_to(k, (const u8 *)a[4], (u32)a[5]);
            if (r.err) return r;
        }
        vm_touch((void *)a[1], a[2]);
        return sock_write(f, (void *)a[1], a[2], (u32)a[3]);
    }
    case 30: case 404: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : accept_from(f, a[1], a[2]);
    case 31: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : ((Sock *)f->obj)->peer ? name_to(((Sock *)f->obj)->peer, a[1], a[2]) : fail(ENOTCONN);
    case 32: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : name_to(f->obj, a[1], a[2]);
    case 98: case 409: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : connect_to(f->obj, (const u8 *)a[1], (u32)a[2]);
    case 104: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : bind_name(f->obj, (const u8 *)a[1], (u32)a[2]);
    case 105: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : ok(0);
    case 106:
        if (f = socket_of((i32)a[0], &err), err) return fail(err);
        ((Sock *)f->obj)->listening = true;
        ((Sock *)f->obj)->backlog = (u32)a[1];
        return ok(0);
    case 118: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : option(f->obj, (u32)a[1], (u32)a[2], a[3], a[4]);
    case 134: return (f = socket_of((i32)a[0], &err), err) ? fail(err) : shutdown_sock(f->obj, (u32)a[1]);
    }
    *known = false;
    return fail(ENOSYS);
}
