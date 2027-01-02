#include "file.h"

enum { INLCR = 0x40, IGNCR = 0x80, ICRNL = 0x100 };
enum { OPOST = 1, ONLCR = 2, OCRNL = 0x10 };
enum { ECHOKE = 1, ECHOE = 2, ECHO = 8, ECHONL = 0x10, ECHOCTL = 0x40, ISIG = 0x80, ICANON = 0x100, IEXTEN = 0x400 };
enum { VEOF, VEOL, VEOL2, VERASE, VWERASE, VKILL, VREPRINT, VINTR = 8, VQUIT, VSUSP, VLNEXT = 14, VMIN = 16, VTIME, NOFLSH = 1u << 31 };
enum { SIGHUP = 1, SIGINT = 2, SIGQUIT = 3, SIGTSTP = 18, SIGWINCH = 28, O_NOCTTY = 0x20000, OFF = 0xFF };

static const Termios NORMAL = {.in = 0x2B02, .out = 3, .control = 0x4B00, .local = 0x5CB, .speed = {38400, 38400},
    .cc = {4, OFF, OFF, 0x7F, 0x17, 0x15, 0x12, OFF, 3, 0x1C, 0x1A, 0x19, 0x11, 0x13, 0x16, 0x0F, 1, 0, 0x14, OFF}};

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static void signal_group(const Pty *p, u32 sig)
{
    if (!p->group) return;
    for (Task *t = K->tasks; t; t = t->next)
        if (t->pgid == p->group) signal_task(t, sig, nullptr);
}

static Pty *session_tty(void)
{
    for (u32 i = 0; i < PTYS; i++)
        if (K->ptys[i] && K->ptys[i]->session && K->ptys[i]->session == task->sid) return K->ptys[i];
    return nullptr;
}

static Pty *named(const char *name)
{
    if (!strcmp(name, "tty")) return session_tty();
    u32 i = (u32)atoi(name + 4);
    return i < PTYS ? K->ptys[i] : nullptr;
}

bool tty_name(const char *name) { return !strcmp(name, "ptmx") || !strcmp(name, "tty") || (!strncmp(name, "ttys", 4) && name[4]); }

static void adopt(Pty *p)
{
    p->session = task->sid;
    p->group = task->pgid;
}

File *tty_open(const char *name, u32 flags, i32 *err)
{
    char path[24] = "dev/ptmx";
    lock();
    Sock *s = nullptr;
    if (!strcmp(name, "ptmx")) {
        u32 i = 0;
        while (i < PTYS && K->ptys[i]) i++;
        if (i == PTYS) return unlock(), *err = EAGAIN, nullptr;
        Pty *p = K->ptys[i] = kalloc(sizeof *p);
        *p = (Pty){.master = sock_new(SOCK_TTY), .slave = sock_new(SOCK_TTY), .index = i, .uid = task->cred.uid, .set = NORMAL};
        p->master->pty = p->slave->pty = p;
        p->slave->users = 0;
        p->slave->lines = true;
        sock_pair(p->master, p->slave);
        s = p->master;
    } else {
        Pty *p = named(name);
        if (!p) return unlock(), *err = strcmp(name, "tty") ? ENOENT : ENXIO, nullptr;
        if (!p->unlocked) return unlock(), *err = EIO, nullptr;
        s = p->slave;
        s->users++;
        s->shut_write = false;
        if (!(flags & O_NOCTTY) && task->sid == task->pid && !p->session && !session_tty()) adopt(p);
        snprintf(path, sizeof path, "dev/ttys%03u", p->index);
    }
    unlock();
    return file_new(nullptr, F_TTY, flags, path, s);
}

bool tty_close(Sock *s)
{
    Pty *p = s->pty;
    if (s == p->slave) {
        if (!p->master) return kfree(p, sizeof *p), true;
        s->shut_write = true;
        sock_wake(p->master);
        return false;
    }
    K->ptys[p->index] = nullptr;
    p->master = nullptr;
    signal_group(p, SIGHUP);
    if (!p->slave->users) {
        sock_shut(p->slave);
        kfree(p, sizeof *p);
    }
    return true;
}

void tty_leave(const Task *t)
{
    for (u32 i = 0; i < PTYS; i++) {
        Pty *p = K->ptys[i];
        if (!p || p->session != t->pid) continue;
        signal_group(p, SIGHUP);
        p->session = p->group = 0;
    }
}

i32 tty_stat(const char *name, const Sock *s, Stat *out)
{
    if (name && !strcmp(name, "tty")) return *out = (Stat){.ino = 398, .mode = 0020666, .nlink = 1, .rdev = 0x2000000}, 0;
    const Pty *p = s ? s->pty : strcmp(name, "ptmx") ? named(name) : nullptr;
    if (!p && name && strcmp(name, "ptmx")) return ENOENT;
    bool master = s ? p->slave != s : !p;
    *out = (Stat){.ino = 400 + (p ? p->index * 2 + master : 999), .mode = master ? 0020666 : 0020620, .nlink = 1, .gid = 4,
        .uid = p && !master ? p->uid : 0, .rdev = (master ? 0x0F000000u : 0x10000000u) | (p ? p->index : 0)};
    return 0;
}

static void emit(Pty *p, const u8 *buf, u32 n)
{
    u8 t[4096];
    u32 k = 0;
    if (!p->master) return;
    for (u32 i = 0; i < n; i++) {
        u8 c = buf[i];
        if (p->set.out & OPOST) {
            if (c == '\n' && p->set.out & ONLCR) t[k++] = '\r';
            else if (c == '\r' && p->set.out & OCRNL) c = '\n';
        }
        t[k++] = c;
        if (k >= sizeof t - 2) sock_push(p->master, t, k), k = 0;
    }
    if (k) sock_push(p->master, t, k);
}

static void echo(Pty *p, u8 c)
{
    if (!(p->set.local & ECHO) && !(c == '\n' && p->set.local & ECHONL)) return;
    if (p->set.local & ECHOCTL && (c < 32 || c == 127) && c != '\n' && c != '\t') emit(p, (u8[]){'^', c ^ 64}, 2);
    else emit(p, &c, 1);
}

static void erase(Pty *p)
{
    u8 c = p->line[--p->nline];
    if (p->set.local & ECHO && p->set.local & ECHOE) emit(p, (const u8 *)"\b \b\b \b", p->set.local & ECHOCTL && c < 32 ? 6 : 3);
}

static void send_line(Pty *p)
{
    sock_push(p->slave, p->line, p->nline);
    p->nline = 0;
}

static void input(Pty *p, u8 c)
{
    const Termios *t = &p->set;
    if (c == '\r') {
        if (t->in & IGNCR) return;
        if (t->in & ICRNL) c = '\n';
    } else if (c == '\n' && t->in & INLCR) c = '\r';
    bool set = c != OFF;
    if (t->local & ISIG && set) {
        u32 sig = c == t->cc[VINTR] ? SIGINT : c == t->cc[VQUIT] ? SIGQUIT : c == t->cc[VSUSP] ? SIGTSTP : 0;
        if (sig) {
            if (!(t->local & NOFLSH)) sock_flush(p->slave), p->nline = 0;
            echo(p, c);
            signal_group(p, sig);
            return;
        }
    }
    if (!(t->local & ICANON)) {
        echo(p, c);
        sock_push(p->slave, &c, 1);
        return;
    }
    if (set && c == t->cc[VERASE]) {
        if (p->nline) erase(p);
    } else if (set && c == t->cc[VKILL]) {
        while (p->nline) erase(p);
    } else if (set && c == t->cc[VWERASE] && t->local & IEXTEN) {
        while (p->nline && p->line[p->nline - 1] == ' ') erase(p);
        while (p->nline && p->line[p->nline - 1] != ' ') erase(p);
    } else if (set && c == t->cc[VEOF]) send_line(p);
    else {
        if (p->nline < sizeof p->line) p->line[p->nline++] = c;
        echo(p, c);
        if (c == '\n' || (set && (c == t->cc[VEOL] || c == t->cc[VEOL2]))) send_line(p);
    }
}

Ret tty_write(File *f, const u8 *buf, u64 n)
{
    Sock *s = f->obj;
    Pty *p = s->pty;
    bool master = s == p->master;
    u64 done = 0;
    i32 err = 0;
    lock();
    while (done < n && !err) {
        Sock *to = master ? p->slave : p->master;
        if (!to) err = EIO;
        else if (to->queued >= to->limit) err = f->flags & O_NONBLOCK ? EAGAIN : sleep_on(&to->queued, FOREVER);
        else {
            u32 part = (u32)min(n - done, 2048ull);
            if (!master) emit(p, buf + done, part);
            else if (!(p->set.local & (ICANON | ISIG | ECHO)) && !(p->set.in & (ICRNL | INLCR | IGNCR))) sock_push(to, buf + done, part);
            else for (u32 i = 0; i < part; i++) input(p, buf[done + i]);
            done += part;
        }
    }
    unlock();
    return done || !err ? ok(done) : fail(err);
}

Ret tty_read(File *f, void *buf, u64 n)
{
    Sock *s = f->obj;
    const Pty *p = s->pty;
    if (s != p->slave || s->lines || p->set.cc[VMIN]) return sock_read(f, buf, n, 0);
    lock();
    i32 err = s->head || !p->set.cc[VTIME] ? 0 : sleep_on(s, mach_time() + p->set.cc[VTIME] * 100000000ull);
    unlock();
    if (err == EINTR) return fail(err);
    Ret r = sock_read(f, buf, n, 0x80);
    return r.err == EAGAIN ? ok(0) : r;
}

static Ret control(Pty *p, u32 cmd, u64 arg)
{
    switch (cmd) {
    case 0x20007454: return ok(0);
    case 0x20007452: p->unlocked = true; return ok(0);
    case 0x40807453: snprintf((char *)arg, 128, "/dev/ttys%03u", p->index); return ok(0);
    case 0x40487413: memcpy((void *)arg, &p->set, sizeof p->set); return ok(0);
    case 0x80487416: sock_flush(p->slave), p->nline = 0; [[fallthrough]];
    case 0x80487414: case 0x80487415:
        memcpy(&p->set, (void *)arg, sizeof p->set);
        p->slave->lines = p->set.local & ICANON;
        if (!p->slave->lines && p->nline) send_line(p);
        return ok(0);
    case 0x40087468: memcpy((void *)arg, p->size, 8); return ok(0);
    case 0x80087467:
        if (!memcmp(p->size, (void *)arg, 8)) return ok(0);
        memcpy(p->size, (void *)arg, 8);
        signal_group(p, SIGWINCH);
        return ok(0);
    case 0x40047477: *(u32 *)arg = p->group; return ok(0);
    case 0x80047476: p->group = *(u32 *)arg; return ok(0);
    case 0x40047463: *(u32 *)arg = p->session; return ok(0);
    case 0x20007461:
        if (task->sid != task->pid || (p->session && p->session != task->sid)) return fail(EPERM);
        adopt(p);
        return ok(0);
    case 0x20007471: if (p->session == task->sid) p->session = p->group = 0; return ok(0);
    case 0x80047410: sock_flush(p->slave), p->nline = 0; return ok(0);
    case 0x40047473: *(u32 *)arg = p->master ? p->master->queued : 0; return ok(0);
    case 0x4004741A: *(u32 *)arg = 0; return ok(0);
    case 0x4004667A: *(u32 *)arg = 3; return ok(0);
    case 0x2000745E: case 0x2000740D: case 0x2000740E: case 0x2000746E: case 0x2000746F: return ok(0);
    }
    return fail(ENOTTY);
}

Ret tty_control(File *f, u32 cmd, u64 arg)
{
    lock();
    Ret r = control(((Sock *)f->obj)->pty, cmd, arg);
    unlock();
    return r;
}
