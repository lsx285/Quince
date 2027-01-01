#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>

typedef struct {
    mach_msg_header_t h;
    mach_msg_body_t b;
    mach_msg_port_descriptor_t d;
    char room[128];
} Message;

static mach_port_t me, box, port;
static int user;

static int notices(void)
{
    Message m;
    mach_msg_audit_trailer_t *t;
    int n = 0;
    while (!mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), 0, sizeof m, port, 0, 0)) {
        if (m.h.msgh_id == MACH_NOTIFY_NO_SENDERS) {
            n++;
            t = (void *)((char *)&m + round_msg(m.h.msgh_size));
            user += t->msgh_audit.val[5] != 0;
        }
        mach_msg_destroy(&m.h);
    }
    return n;
}

static int pass(int how)
{
    mach_port_t old;
    mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
    mach_port_request_notification(me, port, MACH_NOTIFY_NO_SENDERS, 1, port, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old);
    mach_port_insert_right(me, port, port, MACH_MSG_TYPE_MAKE_SEND);
    Message m = {.h = {MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0), sizeof m - sizeof m.room, box}, .b = {1}, .d = {port, 0, 0, how, MACH_MSG_PORT_DESCRIPTOR}};
    kern_return_t sent = mach_msg(&m.h, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0);
    int early = notices();
    kern_return_t got = mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, box, 0, 0);
    bool same = m.d.name == port;
    mach_msg_header_t plain = {MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), sizeof plain, port, 0, 0, 7};
    kern_return_t again = mach_msg(&plain, MACH_SEND_MSG, sizeof plain, 0, 0, 0, 0);
    int late = notices();
    mach_port_urefs_t refs = 0;
    mach_port_get_refs(me, port, MACH_PORT_RIGHT_SEND, &refs);
    mach_port_mod_refs(me, port, MACH_PORT_RIGHT_SEND, -(int)refs);
    int last = notices();
    printf("type %d: sent %x got %x same %d again %x refs %u, notices %d %d %d\n", how, sent, got, same, again, refs, early, late, last);
    mach_port_mod_refs(me, port, MACH_PORT_RIGHT_RECEIVE, -1);
    return sent || got || !same || again || early || late || last != 1 || refs != (how == MACH_MSG_TYPE_MOVE_SEND ? 1 : 2);
}

int main(void)
{
    me = mach_task_self();
    mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &box);
    int bad = pass(MACH_MSG_TYPE_MOVE_SEND) + pass(MACH_MSG_TYPE_COPY_SEND) + pass(MACH_MSG_TYPE_MAKE_SEND);
    printf("%d notices not from the kernel\n", user);
    bad += user;
    printf("%d bad\n", bad);
    return bad;
}
