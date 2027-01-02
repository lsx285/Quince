#pragma once
#include "guest.h"

#define KERNEL_BASE 0x5F0000000000ull
#define KERNEL_SIZE (1ull << 30)
#define FOREVER (~0ull)

enum { NAMES = 64, CHANNELS = 1024, THREADS = 16384, PTYS = 64 };
enum {
    RIGHT_SEND = 1 << 16, RIGHT_RECEIVE = 1 << 17, RIGHT_ONCE = 1 << 18, RIGHT_SET = 1 << 19, RIGHT_DEAD = 1 << 20,
    MOVE_RECEIVE = 16, MOVE_SEND, MOVE_ONCE, COPY_SEND, MAKE_SEND, MAKE_ONCE,
    DESC_PORT = 0, DESC_OOL, DESC_OOL_PORTS, DESC_OOL_VOLATILE, DESC_GUARDED,
    NOTE_PORT_DELETED = 65, NOTE_SEND_POSSIBLE, NOTE_DESTROYED = 69, NOTE_NO_SENDERS, NOTE_SEND_ONCE, NOTE_DEAD_NAME,
};
enum { PORT_MSG, PORT_SET, PORT_TASK, PORT_THREAD, PORT_HOST, PORT_SEMAPHORE, PORT_CLOCK, PORT_VOUCHER, PORT_MEMORY, PORT_TIMER, PORT_FILE, PORT_IDENTITY, PORT_WORK, PORT_SESSION, PORT_IOMAIN, PORT_IOENTRY, PORT_IOITER, PORT_IOCONNECT, PORT_SURFACES, PORT_SURFACE };
enum {
    KERN_SUCCESS, KERN_INVALID_ADDRESS, KERN_NO_SPACE = 3, KERN_INVALID_ARGUMENT, KERN_FAILURE, KERN_RESOURCE_SHORTAGE,
    KERN_NAME_EXISTS = 13, KERN_ABORTED, KERN_INVALID_NAME, KERN_INVALID_TASK, KERN_INVALID_RIGHT, KERN_INVALID_VALUE, KERN_INVALID_CAPABILITY = 20,
    KERN_TERMINATED = 37, KERN_NOT_SUPPORTED = 46, KERN_OPERATION_TIMED_OUT = 49, MIG_BAD_ID = -303, SEND_INVALID_DEST = 0x10000003,
};

typedef struct Task Task;
typedef struct Thread Thread;
typedef struct Port Port;
typedef struct Msg Msg;
typedef struct Entry Entry;
typedef struct File File;
typedef struct FileLock FileLock;
typedef struct Sock Sock;
typedef struct Net Net;
typedef struct Pty Pty;
typedef struct Note Note;
typedef struct Kq Kq;
typedef struct Link Link;
typedef struct Job Job;
typedef struct Timer Timer;
typedef struct Remote Remote;

typedef struct {
    u64 id[2];
    HANDLE section, guard, file;
} Stored;

struct Port {
    u32 kind, refs, srights, sorights, qlimit, count, seqno, make_count;
    bool dead;
    u64 object, context;
    Task *receiver;
    u32 name;
    Msg *head, *tail;
    Link *sets, *members;
    Note *notes;
    Port *no_senders, *destroyed;
    Entry *requests;
};

struct Link {
    Port *port, *set;
    Link *port_next, *set_next;
};

struct Entry {
    Port *port, *dead_name;
    u32 bits, urefs, hash_next, request_id;
    u8 gen;
    bool possible, armed;
    Entry *request_next;
    Task *task;
};

typedef struct {
    u64 handler, tramp;
    u32 mask, flags;
} Action;

typedef struct {
    Port *port;
    u32 behavior, flavor;
} Handler;

typedef struct {
    File *f;
    bool cloexec;
} Fd;

typedef struct {
    u32 plain[2][8], coop[8], nthreads, nactive, creating;
    Thread *idle;
    Kq *kq, *loops, *ready, *ready_tail;
    bool open, manager;
} Pool;

enum { TASK_LIVE, TASK_ZOMBIE, TASK_GONE };

typedef struct {
    u32 uid, gid, euid, egid, suid, sgid, auid, asid, aflags;
} Cred;

#define LOCAL_USER ((Cred){501, 20, 501, 20, 501, 20, 501, 100000})
#define LOCAL_ROOT ((Cred){0, 0, 0, 0, 0, 0, 501, 100000})

constexpr u32 IO_POLICIES = 16;

struct Task {
    Task *next, *parent;
    Port *self, *special[16];
    Cred cred;
    u32 pid, pgid, sid, winpid, platform, state, status, hash[256], cap, free;
    Entry *names;
    Thread *threads;
    Port *registered[3];
    u64 dyld_info, start;
    Handler exc[16];
    Task *tracer, *real_parent;
    u32 suspends;
    Action act[33];
    u32 sigpend, umask, io_policy[IO_POLICIES];
    bool dying, stopped, traced, client, watched, sigexc;
    Fd *fds;
    u32 nfds;
    HANDLE log;
    Thread *controller;
    Note *notes;
    Pool pool;
    u32 control;
    Remote *remote;
    Timer *timers;
    u8 *args;
    u32 args_size;
    u64 cpu_time, child_time;
    char path[1024], cwd[1024], login[32];
};

enum { WORK_NONE, WORK_PLAIN, WORK_EVENTS, WORK_LOOP, WORK_EXIT };

struct Thread {
    Thread *next, *chan_next, *idle_next;
    Task *task;
    const void *chan;
    Port *self, *reply, *special[8];
    u64 tid, pthread, queue, stack;
    u32 sigmask, sigpend, port, wintid, slot, suspended;
    u32 period[4];
    bool interrupted, active, used, step, calling, restated;
    u32 trap, trap_signal, forward;
    u64 trap_code[2];
    u32 io_policy[IO_POLICIES];
    u8 work;
    u32 work_flags, saved_mask;
    bool saved_mask_set;
    u64 alt_sp, alt_size, cpu, call[7];
    i32 number;
    Kq *loop;
    char name[64];
};

typedef struct {
    Port *port;
    void *data;
    u32 size;
    u8 type, carried;
} Desc;

struct Msg {
    Msg *next;
    u32 cap, size, ndesc, pid;
    Cred cred;
    Port *remote, *local;
    Desc *desc;
    u8 remote_type, local_type;
    u32 id, aux_size;
    u8 *aux;
    u8 body[];
};

typedef struct Sem {
    struct Sem *next;
    u32 refs, value;
    bool linked;
    char name[32];
} Sem;

typedef struct Session {
    struct Session *next;
    Port *port;
    u32 auid, asid, aflags;
} Session;

typedef struct Host {
    struct Host *next;
    u32 winpid;
    Job *job;
    Thread *thread;
} Host;

typedef enum { PHONE, DESKTOP, DISPLAYS } Display;
enum { HID_POINTER, HID_KEYBOARD, HID_DEVICES };

typedef struct {
    u64 magic, used, committed;
    void *free[40];
    Thread *chan[CHANNELS];
    Task *tasks;
    Task *kernel, *init, *console;
    Host *idle;
    u32 nidle, server, polls, hosts_starting;
    HANDLE net;
    u64 intervals;
    struct Ring *audio;
    bool stopping;
    Port *host, *host_priv, *clock[2], *host_special[40], *io_main, *io_node[16];
    struct Memory *hid_memory;
    struct {
        struct Memory *queue;
        Port *notify;
    } hid[HID_DEVICES];
    u32 next_pid, next_coalition, directory;
    FileLock *file_locks;
    char boot_id[37];
    Stored stores[4];
    Session *sessions;
    Sem *sems;
    u64 next_activity, next_tid, slots[THREADS / 64];
    Sock *names;
    Pty *ptys[PTYS];
    struct Lock **locks;
    struct Surface *surfaces;
    u32 surface_id;
    u32 shown, dirty[4];
    struct Desk *desk;
    Port *touch;
    alignas(64) volatile u32 lock;
} Kernel;

typedef struct {
    u64 start, worker;
    u32 size, tsd, port;
} Starts;

#define K ((Kernel *)KERNEL_BASE)
extern Task *task;
extern thread_local Thread *self;
extern Starts starts;

void kernel_open(void);
void kernel_thread(void);
void set_port(Port **at, Port *p);
Task *task_new(Task *parent);
void task_cleanup(Task *t, u32 status);
Task *task_find(u32 pid);
Thread *thread_alloc(Task *t);
void thread_drop(Thread *t);
void interrupt(Thread *t);
void names_free(Task *t);
void lock(void);
void unlock(void);
bool lock_held(void);
void unlock_if_held(void);
void *kalloc(u64 size);
void kfree(void *p, u64 size);
HANDLE server(void);
void remote_run(void);
void remote_end(Task *t);
typedef struct Memory Memory;
void memory_free(Memory *m);
void surface_close(Port *p);
typedef struct {
    u32 width, height, row, left, top, right, bottom;
    const u8 *pixels;
} Shown;
void surface_present(const Msg *m);
const u8 *surface_view(u32 id, Shown *out);
bool surface_shown(Shown *out);
typedef enum { TOUCH_DOWN, TOUCH_MOVE, TOUCH_UP } Phase;
void touch_register(Port *p);
void touch_send(double x, double y, Phase phase);
void hid_pointer(double x, double y, u32 buttons);
void hid_scroll(double x, double y);
void hid_key(u32 usage, bool down);
HANDLE frame_event(Display d);
void show_main(const wchar_t *dir);
void desk_main(const wchar_t *dir);
void surface_unport(Port *p);
u32 iokit_trap(const u64 *a);
void iterator_free(Port *p);
i32 sleep_on(const void *chan, u64 deadline);
bool wake_all(const void *chan);
u32 sleepers(const void *chan);
bool wake_thread(Thread *t, const void *chan);
bool wake_one(const void *chan);
Thread *thread_new(Task *t);
void thread_end(void);

Port *port_new(u32 kind, u64 object);
Port *session_port(const Cred *c);
void session_join(Cred *c, const Port *p);
Port *timer_new(Task *t);
u64 timer_arm(Port *p, u64 at);
u64 port_timers(Task *t);
void port_ref(Port *p);
void port_unref(Port *p);
void send_possible(Port *p);
void port_destroy(Port *p);
Entry *entry_of(Task *t, u32 name);
u32 name_of(const Task *t, const Entry *e);
u32 give_right(Task *t, Port *p, u32 right);
i32 take_right(Task *t, u32 name, u32 disposition, Port **out, u8 *carried);
void drop_right(Port *p, u8 carried);
i32 drop_entry(Task *t, u32 name, u32 right, i32 delta);
typedef struct {
    u64 data, rcv, opts;
    u32 bits, send_size, remote, local, id, ndesc, rcv_name, rcv_size;
    u64 timeout, deadline, aux, aux_rcv;
    u32 aux_size, aux_cap;
} MsgArgs;

u32 mach_msg(MsgArgs *a);
u64 wall_time(void);
i32 semaphore_sleep(u32 wait, u32 signal, bool timed, bool relative, i64 sec, u32 nsec);
u32 mach_msg2(const u64 *x);
Msg *msg_new(u32 size, u32 ndesc);
u32 msg_bytes(const Port *p, u64 opts);
u32 msg_take(const MsgArgs *a, Port *p, u32 *aux);
Msg *mig_call(Port *p, Msg *req);
u32 give_carried(Task *t, Port *p, u8 carried);
void msg_post(Port *p, Msg *m);
void msg_free(Msg *m);
void port_join(Port *p, Port *set);
void port_leave(Port *p, Port *set);
void leave_sets(Port *p);
Port *port_ready(Port *p);
i32 request_notice(Task *t, u32 name, u32 id, u32 sync, Port *to, Port **previous);
void run(Cpu *c);
void dump(const Cpu *c);
void watch_crashes(void);
const char *call_name(u32 n);
void install(const wchar_t *ipsw, const wchar_t *xip, const wchar_t *root);
void setup(const wchar_t *dir);
HANDLE quince(const wchar_t *verb, const wchar_t *dir, const wchar_t *rest);
void stop_main(const wchar_t *dir);
void list_main(const wchar_t *dir);
void guest_main(const wchar_t *dir);
void server_main(const wchar_t *dir);
int client_main(const wchar_t *dir, bool root, char **argv);
u64 symbol(u64 at, char *out, size_t cap);
const char *crash_note(u64 notes, u32 which);

struct Note {
    Note *next, *peer, *active_next;
    Kq *kq;
    void *obj;
    u64 ident, udata, ext[4];
    i64 data, saved;
    u32 fflags, hits, xflags;
    i32 qos;
    i16 filter;
    u16 flags;
    bool active, queued, off, doomed;
    u64 deadline, period;
};

enum { KQ_FILE, KQ_POOL, KQ_LOOP };
struct Kq {
    u32 refs, kind;
    Task *task;
    Note *notes, *head, *tail, *watchers;
    Kq *next, *ready_next;
    u64 id;
    Thread *servicer, *owner;
    u32 qos, ntimers;
    bool requested, listed, overcommit;
};

typedef struct Chunk {
    struct Chunk *next;
    u32 at, len, cap, nfiles;
    File **files;
    u8 addr[28];
    u8 data[];
} Chunk;

enum { PF_INET_BSD = 2, PF_INET6_BSD = 30, NET_ROOM = 1 << 18 };
enum { SOCK_PIPE, SOCK_STREAM, SOCK_DGRAM, SOCK_TTY };
struct Sock {
    u32 type, refs, users, queued, limit, pid;
    bool closed, shut_read, shut_write, listening;
    i32 error;
    Sock *peer, *name_next, *pending, *pending_next;
    u32 npending, backlog;
    Chunk *head, *tail;
    Note *notes;
    Pty *pty;
    bool lines, ready, connecting, kicked, stalled;
    u8 family, control, here[28], there[28];
    Net *net;
    u64 ino;
    char name[108];
};

typedef struct {
    u64 in, out, control, local;
    u8 cc[20];
    u64 speed[2];
} Termios;

struct Pty {
    Sock *master, *slave;
    u32 index, uid, session, group, nline;
    bool unlocked;
    u16 size[4];
    Termios set;
    u8 line[1024];
};

enum : u32 { NOTE_EXEC = 0x20000000, NOTE_FORK = 0x40000000, NOTE_EXIT = 0x80000000 };
void notes_fire(Note *list, u32 hint);
void poll_wake(void);
void note_detach_all(Note **list);
void pool_kick(Task *t);
void pool_exit(Thread *t);
void signal_task(Task *t, u32 sig, Thread *to);
void signal_fault(u32 sig);
const char *work_dir(void);
bool on_hold(const Thread *t);
void hold(void);
void trap_set(u32 exc, u64 code, u64 sub, u32 sig);
void trap_raise(void);
u32 trap_stop(u32 sig);
void handlers_free(Task *t);
bool trace_over(Task *t);
void tracer_gone(Task *t);
bool signal_due(const Thread *t);
void signal_deliver(Cpu *c);
void sync_forget(Task *t);
