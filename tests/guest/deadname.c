#include <mach/mach.h>
#include <stdio.h>
typedef struct {
    mach_msg_header_t h;
    mach_msg_body_t b;
    mach_msg_port_descriptor_t d;
} Out;
typedef struct {
    Out m;
    mach_msg_max_trailer_t t;
} In;
static mach_port_urefs_t refs(mach_port_t p, mach_port_right_t r)
{
    mach_port_urefs_t n = 0;
    return mach_port_get_refs(mach_task_self(), p, r, &n) ? ~0u : n;
}
int main(void)
{
    mach_port_t self = mach_task_self(), q, p;
    mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &q);
    mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &p);
    mach_port_insert_right(self, p, p, MACH_MSG_TYPE_MAKE_SEND);
    mach_port_mod_refs(self, p, MACH_PORT_RIGHT_SEND, 2);
    int bad = refs(p, MACH_PORT_RIGHT_SEND) != 3;
    Out o = {{MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MAKE_SEND, 0, 0, MACH_MSGH_BITS_COMPLEX), sizeof o, q}, {1}, {.name = p, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
    bad += mach_msg(&o.h, MACH_SEND_MSG, sizeof o, 0, 0, 0, 0) != 0;
    mach_port_mod_refs(self, p, MACH_PORT_RIGHT_RECEIVE, -1);
    bad += refs(p, MACH_PORT_RIGHT_DEAD_NAME) != 3;
    In i = {};
    bad += mach_msg(&i.m.h, MACH_RCV_MSG, 0, sizeof i, q, 0, 0) != 0;
    bad += i.m.d.name != MACH_PORT_DEAD;
    bad += refs(p, MACH_PORT_RIGHT_DEAD_NAME) != 3;
    bad += mach_port_mod_refs(self, p, MACH_PORT_RIGHT_SEND, 1) != KERN_INVALID_RIGHT;
    printf("deadname: %d bad\n", bad);
    return bad;
}
