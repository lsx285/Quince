#include "mig.h"

enum { NULL_EVENT, BUTTON = 2, KEYBOARD = 3, SCROLL = 6, POINTER = 17, ON_SCREEN = 1, QUEUE = 0x3FF4 };

typedef struct {
    u32 room;
    volatile u32 head, tail;
    u8 data[];
} Queue;

typedef struct {
    u32 size, type, options;
    u8 depth, gap[3];
    union {
        struct { double x, y, z; u32 buttons; } pointer;
        struct { u32 x, y, z; } scroll;
        struct { u16 page, usage; u32 down, flags; } key;
        struct { u32 mask, pressure; u8 number, clicks; u16 gap; u32 down; } button;
    };
} Event;

typedef struct {
    u64 time, sender;
    u32 options, attributes, count;
} Head;

static u32 fixed(double v) { return (u32)(i32)(v * 65536); }

static Queue *queue(u32 device)
{
    static Queue *at[HID_DEVICES];
    HANDLE h;
    if (!at[device] && K->hid[device].queue && DuplicateHandle(server(), K->hid[device].queue->section, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        at[device] = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0);
        CloseHandle(h);
    }
    return at[device];
}

static void send(u32 device, const Event *e, u32 count)
{
    Head h = {.time = mach_ticks(), .sender = hid_entry(device), .count = count};
    u32 n = 0;
    for (u32 i = 0; i < count; i++) n += 28 + e[i].size;
    lock();
    Queue *q = queue(device);
    Port *p = K->hid[device].notify;
    if (q && p && !p->dead) {
        u32 tail = q->tail, head = q->head, at = tail, need = n + 4;
        if (tail >= head && need > q->room - tail) {
            if (q->room - tail >= 4) memcpy(q->data + tail, &n, 4);
            at = 0;
        }
        if (at == tail && tail >= head ? need <= q->room - tail : at + need < head) {
            u8 *to = q->data + at;
            memcpy(to, &n, 4);
            to += 4;
            for (u32 i = 0; i < count; to += e[i++].size) {
                memcpy(to, &h, 28);
                memcpy(to += 28, &e[i], e[i].size);
            }
            _InterlockedExchange((volatile long *)&q->tail, (long)(at + need));
            if (q->head == tail) {
                Msg *m = msg_new(24, 0);
                port_ref(p), p->srights++;
                m->remote = p;
                m->remote_type = MOVE_SEND;
                msg_post(p, m);
            }
        }
    }
    unlock();
}

void hid_pointer(double x, double y, u32 buttons)
{
    static u32 old;
    Event e[4] = {{.size = 48, .type = POINTER, .options = ON_SCREEN, .pointer = {x, y, 0, buttons}}};
    u32 n = 1;
    for (u32 i = 0; i < 3; i++)
        if ((buttons ^ old) >> i & 1) e[n++] = (Event){.size = 32, .type = BUTTON, .options = 1, .depth = 1, .button = {buttons, (buttons >> i & 1) << 16, (u8)(i + 1), 1, 0, buttons >> i & 1}};
    old = buttons;
    send(HID_POINTER, e, n);
}

void hid_scroll(double x, double y)
{
    send(HID_POINTER, &(Event){.size = 28, .type = SCROLL, .scroll = {fixed(x), fixed(y)}}, 1);
}

void hid_key(u32 usage, bool down)
{
    send(HID_KEYBOARD, &(Event){.size = 32, .type = KEYBOARD, .key = {7, (u16)usage, down, 0}}, 1);
}

u32 hid_device(Call *c, u32 device, u32 id)
{
    enum { MEMORY = 2863, METHOD = 2865, NOTIFY = 2867 };
    typeof(K->hid[0]) *d = &K->hid[device];
    u64 at = arg64(c, 4);
    switch (id) {
    case MEMORY: {
        if (!d->queue) d->queue = memory_new(0, PAGE);
        u32 err = map_memory(&at, PAGE, arg32(c, 20) & 1, 3, d->queue, 0, false);
        if (err) return err;
        *(Queue *)at = (Queue){.room = QUEUE};
        put64(c, at), put64(c, PAGE);
        return 0;
    }
    case METHOD:
        if (arg32(c, 0) > 1) return (u32)0xE00002C7;
        put32(c, 0), put32(c, 0), put64(c, 0);
        return 0;
    case NOTIFY:
        if (d->notify) drop_right(d->notify, MOVE_SEND);
        d->notify = c->m->desc[0].port;
        c->m->desc[0].port = nullptr;
        return 0;
    }
    return MIG_BAD_ID;
}
