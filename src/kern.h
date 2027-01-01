#pragma once
#include "guest.h"

#define KERNEL_BASE 0x5F0000000000ull
#define KERNEL_SIZE (4ull << 30)
#define FOREVER (~0ull)

enum { NAMES = 64, CHANNELS = 1024 };
enum {
    RIGHT_SEND = 1 << 16, RIGHT_RECEIVE = 1 << 17, RIGHT_ONCE = 1 << 18, RIGHT_SET = 1 << 19, RIGHT_DEAD = 1 << 20,
    MOVE_RECEIVE = 16, MOVE_SEND, MOVE_ONCE, COPY_SEND, MAKE_SEND, MAKE_ONCE,
};
enum { PORT_MSG, PORT_SET, PORT_TASK, PORT_THREAD, PORT_HOST, PORT_SEMAPHORE, PORT_CLOCK, PORT_VOUCHER, PORT_MEMORY, PORT_TIMER, PORT_LAUNCHD };
enum {
    KERN_SUCCESS, KERN_INVALID_ADDRESS, KERN_NO_SPACE = 3, KERN_INVALID_ARGUMENT, KERN_FAILURE, KERN_RESOURCE_SHORTAGE,
    KERN_NAME_EXISTS = 13, KERN_INVALID_NAME = 15, KERN_INVALID_TASK, KERN_INVALID_RIGHT, KERN_INVALID_VALUE, KERN_INVALID_CAPABILITY = 20,
    KERN_TERMINATED = 37, KERN_NOT_SUPPORTED = 46, KERN_OPERATION_TIMED_OUT = 49, MIG_BAD_ID = -303,
};

typedef struct Task Task;
typedef struct Thread Thread;
typedef struct Port Port;
typedef struct Msg Msg;
typedef struct Entry Entry;

struct Port {
    u32 kind, refs, srights, sorights, qlimit, count, seqno, make_count;
    bool dead;
    u64 object, context;
    Task *receiver;
    u32 name;
    Msg *head, *tail;
    Port *set, *members, *set_next;
    Port *no_senders;
    Entry *requests;
};

struct Entry {
    Port *port, *dead_name;
    u32 bits, urefs, hash_next, request_id;
    u8 gen;
    Entry *request_next;
    Task *task;
};

struct Task {
    Task *next;
    Port *self, *bootstrap, *special[16];
    u32 pid, ppid, winpid, hash[256], cap, free;
    Entry *names;
    Thread *threads;
    Port *registered[3];
    u64 dyld_info;
    u64 exc_ports[16][2];
    char path[1024];
};

struct Thread {
    Thread *next, *chan_next;
    Task *task;
    const void *chan;
    Port *self, *reply, *special[8];
    u64 key, tid, pthread, queue;
    u32 wake, signals;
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
    Port *remote, *local;
    Desc *desc;
    u8 remote_type, local_type;
    u32 id, aux_size;
    u8 *aux;
    u8 body[];
};

typedef struct {
    u64 magic, used, committed;
    void *free[40];
    Thread *chan[CHANNELS];
    Task *tasks;
    Port *host, *host_priv, *clock[2], *launchd;
    u32 next_pid, boots;
    u64 next_tid, lock_waiters;
    alignas(64) volatile u32 lock;
} Kernel;

#define K ((Kernel *)KERNEL_BASE)
extern Task *task;
extern thread_local Thread *self;

void kernel_init(const char *path);
void lock(void);
void unlock(void);
void *kalloc(u64 size);
void kfree(void *p, u64 size);
i32 sleep_on(const void *chan, u64 deadline);
void wake_all(const void *chan);
bool wake_one(const void *chan);
Thread *thread_new(void);
void thread_end(void);

Port *port_new(u32 kind, u64 object);
void port_ref(Port *p);
void port_unref(Port *p);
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
u32 mach_msg2(const u64 *x);
Msg *msg_new(u32 size, u32 ndesc);
Msg *mig_call(Port *p, Msg *req);
Msg *launchd_call(Msg *m);
u32 give_carried(Task *t, Port *p, u8 carried);
void msg_post(Port *p, Msg *m);
void msg_free(Msg *m);
void port_join(Port *p, Port *set);
i32 request_dead_name(Task *t, u32 name, Port *to, Port **previous);
Port *request_no_senders(Port *p, Port *to);
void run(Cpu *c);
void dump(const Cpu *c);
const char *call_name(u32 n);
int run_program(const wchar_t *dir, int argc, char **argv);
void symbol(u64 at, char *out, size_t cap);
