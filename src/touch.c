#include "kern.h"

enum { BUILT_IN = 0x32, FINGER = 11, EDGE_UP = 0x1040000, EDGE_DOWN = 0x2040000 };

#pragma pack(push, 1)
typedef struct {
    u32 type;
    u64 time;
    u32 options, index, identity, mask;
    double x, y, z, pressure, twist;
    u32 range, touch, target, integrated, kind;
    double quality, density, irregularity, major, minor;
    u32 children;
    u8 gap[12];
    i8 parent;
    bool nanoseconds;
    u8 end[14];
} Contact;

typedef struct {
    u32 stride;
    u8 count, gap[3];
    Contact hand, finger;
} Touch;
#pragma pack(pop)
static_assert(sizeof(Contact) == 0xA0 && offsetof(Contact, target) == 0x4C && offsetof(Contact, parent) == 0x90);

void touch_register(Port *p)
{
    port_ref(p), p->srights++;
    if (K->touch) drop_right(K->touch, MOVE_SEND);
    K->touch = p;
}

void touch_send(double x, double y, Phase phase)
{
    static u32 edge;
    if (phase == TOUCH_DOWN) edge = y > 0.985 ? EDGE_UP : y < 0.015 ? EDGE_DOWN : 0;
    Contact c = {
        .type = FINGER, .time = mach_ticks(), .index = 0x400002, .identity = 1, .mask = edge | (phase == TOUCH_MOVE ? 4 : 3), .x = x, .y = y,
        .range = phase != TOUCH_UP, .touch = phase != TOUCH_UP, .target = BUILT_IN, .integrated = 1, .kind = 2, .parent = -1, .nanoseconds = true,
    };
    Touch t = {.stride = sizeof c, .count = 2, .hand = c, .finger = c};
    t.finger.index = 1, t.finger.identity = 2, t.finger.twist = 90;
    t.finger.quality = t.finger.density = 1.5, t.finger.major = 4.6, t.finger.minor = 3.8;
    lock();
    Port *p = K->touch;
    if (p && !p->dead) {
        Msg *m = msg_new(24 + sizeof t, 0);
        port_ref(p), p->srights++;
        m->remote = p;
        m->remote_type = MOVE_SEND;
        memcpy(m->body, &t, sizeof t);
        msg_post(p, m);
    }
    unlock();
}
