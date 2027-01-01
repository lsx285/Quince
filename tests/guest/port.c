#include <mach/mach.h>
#include <mach/notify.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    char trailer[64];
} Message;

static mach_port_t receiver(void)
{
    mach_port_t p;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
    mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND);
    return p;
}

static int refs(mach_port_t p, mach_port_right_t r)
{
    mach_port_urefs_t n = 0;
    mach_port_get_refs(mach_task_self(), p, r, &n);
    return (int)n;
}

static kern_return_t post(mach_port_t to, mach_port_t carry, int how, int options, Message *m)
{
    *m = (Message){.h = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX, .msgh_size = offsetof(Message, trailer), .msgh_remote_port = to, .msgh_id = 7},
        .body = {1}, .port = {.name = carry, .disposition = how, .type = MACH_MSG_PORT_DESCRIPTOR}};
    return mach_msg(&m->h, MACH_SEND_MSG | options, m->h.msgh_size, 0, 0, 0, 0);
}

static int take(mach_port_t p, Message *m)
{
    memset(m, 0, sizeof *m);
    return mach_msg(&m->h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof *m, p, 200, 0);
}

int main(void)
{
    Message m;
    mach_port_t to = receiver(), note = receiver(), cargo = receiver(), old = 0;
    kern_return_t r = mach_port_request_notification(mach_task_self(), to, MACH_NOTIFY_SEND_POSSIBLE, 0, note, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old);
    printf("request %x\n", r);
    int n = 0;
    while (!(r = post(to, cargo, MACH_MSG_TYPE_COPY_SEND, MACH_SEND_TIMEOUT | MACH_SEND_NOTIFY, &m))) n++;
    printf("queued %d then %x\n", n, r);
    printf("returned remote %d type %d cargo %d type %d refs %d\n", m.h.msgh_remote_port == to, MACH_MSGH_BITS_REMOTE(m.h.msgh_bits), m.port.name == cargo, m.port.disposition, refs(cargo, MACH_PORT_RIGHT_SEND));
    printf("early %x\n", take(note, &m));
    take(to, &m);
    r = take(note, &m);
    printf("possible %x id %d name %d\n", r, m.h.msgh_id, ((mach_send_possible_notification_t *)&m)->not_port == to);
    r = mach_port_request_notification(mach_task_self(), to, MACH_NOTIFY_SEND_POSSIBLE, 1, note, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old);
    printf("at once %x %x id %d\n", r, take(note, &m), m.h.msgh_id);
    mach_port_t set;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
    for (int i = 0; i < 20; i++) r = post(to, set, MACH_MSG_TYPE_COPY_SEND, MACH_SEND_TIMEOUT, &m);
    printf("bad right %x, set alive %d\n", r, refs(set, MACH_PORT_RIGHT_PORT_SET));
}
