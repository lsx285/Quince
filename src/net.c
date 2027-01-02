#include "file.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <mstcpip.h>

#pragma comment(lib, "ws2_32")

enum { REQUEST = 1, KICK, BUFFER = 65536, GATHER = 16, ADDRESS = 28, ACCEPT_SIZE = sizeof(SOCKADDR_STORAGE) + 16 };
enum { OPEN, BIND, LISTEN, CONNECT, SET, GET };

typedef struct {
    Sock *s;
    u32 op, level, name, size;
    i32 err;
    bool done;
    u8 data[256];
} Call;

struct Net {
    Sock *p;
    SOCKET h, next;
    OVERLAPPED in, out;
    bool receiving, sending, connecting, ready, bound, finished;
    SOCKADDR_STORAGE from;
    int from_size;
    u8 buf[BUFFER];
};

static HANDLE queue;
static LPFN_CONNECTEX connect_ex;
static LPFN_ACCEPTEX accept_ex;

static i32 wsa_errno(u32 e) { return e > WSABASEERR && e <= WSABASEERR + 70 ? (i32)(e - WSABASEERR) : e ? EIO : 0; }
static i32 last(int r) { return r == SOCKET_ERROR ? wsa_errno((u32)WSAGetLastError()) : 0; }

static int to_windows(const u8 *bsd, SOCKADDR_STORAGE *w)
{
    memcpy(w, bsd, ADDRESS);
    w->ss_family = bsd[1] == PF_INET_BSD ? AF_INET : bsd[1] == PF_INET6_BSD ? AF_INET6 : AF_UNSPEC;
    return w->ss_family == AF_INET6 ? sizeof(SOCKADDR_IN6) : sizeof(SOCKADDR_IN);
}

static void from_windows(const SOCKADDR_STORAGE *w, u8 *bsd)
{
    memcpy(bsd, w, ADDRESS);
    bool v6 = w->ss_family == AF_INET6;
    bsd[0] = v6 ? 28 : 16;
    bsd[1] = v6 ? PF_INET6_BSD : PF_INET_BSD;
}

static void name_sock(Net *n)
{
    SOCKADDR_STORAGE w;
    int size = sizeof w;
    if (!getsockname(n->h, (SOCKADDR *)&w, &size)) from_windows(&w, n->p->peer->here);
    size = sizeof w;
    if (!getpeername(n->h, (SOCKADDR *)&w, &size)) from_windows(&w, n->p->peer->there);
}

static i32 bind_any(Net *n)
{
    if (n->bound) return 0;
    n->bound = true;
    SOCKADDR_STORAGE any = {.ss_family = n->p->family == PF_INET6_BSD ? AF_INET6 : AF_INET};
    return last(bind(n->h, (SOCKADDR *)&any, n->p->family == PF_INET6_BSD ? sizeof(SOCKADDR_IN6) : sizeof(SOCKADDR_IN)));
}

static SOCKET new_socket(const Sock *p, u32 protocol)
{
    SOCKET h = WSASocketW(p->family == PF_INET6_BSD ? AF_INET6 : AF_INET, (int)p->type, (int)protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (h != INVALID_SOCKET && p->family == PF_INET6_BSD) setsockopt(h, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&(DWORD){0}, 4);
    return h;
}

static Net *net_new(Sock *p, SOCKET h)
{
    Net *n = calloc(1, sizeof *n);
    *n = (Net){.p = p, .h = h, .next = INVALID_SOCKET};
    p->net = n;
    CreateIoCompletionPort((HANDLE)h, queue, (ULONG_PTR)n, 0);
    return n;
}

static void broken(Net *n, i32 err)
{
    Sock *p = n->p, *s = p->peer;
    s->error = err;
    s->shut_read = s->shut_write = true;
    sock_flush(p);
    sock_wake(s);
}

static void transmit(Net *n)
{
    Sock *p = n->p, *s = p->peer;
    DWORD done;
    if (p->type == SOCK_DGRAM) {
        for (Chunk *c; (c = p->head);) {
            SOCKADDR_STORAGE w;
            int size = c->addr[1] ? to_windows(c->addr, &w) : 0, r = sendto(n->h, (char *)c->data + c->at, (int)c->len, 0, size ? (SOCKADDR *)&w : nullptr, size);
            if (r < 0 && WSAGetLastError() != WSAEWOULDBLOCK) s->error = last(r);
            n->bound = n->ready = true;
            sock_take(p, nullptr, c->len, false);
        }
        if (!s->here[1]) name_sock(n);
        return;
    }
    if (n->sending || !n->ready) return;
    if (!p->head) {
        if ((s->shut_write || s->closed) && !n->finished) n->finished = true, shutdown(n->h, SD_SEND);
        return;
    }
    WSABUF b[GATHER];
    u32 k = 0;
    for (Chunk *c = p->head; c && k < GATHER; c = c->next) b[k++] = (WSABUF){c->len, (char *)c->data + c->at};
    n->sending = true;
    n->out = (OVERLAPPED){};
    if (WSASend(n->h, b, k, &done, 0, &n->out, nullptr) && WSAGetLastError() != WSA_IO_PENDING) n->sending = false, broken(n, last(SOCKET_ERROR));
}

static void receive(Net *n)
{
    Sock *s = n->p->peer;
    DWORD got, flags = 0;
    if (n->receiving || s->closed || (!s->listening && (!n->ready || s->shut_read || n->p->shut_write))) return;
    if (s->listening ? s->npending >= max(s->backlog, 1u) : s->queued >= s->limit) {
        n->p->stalled = true;
        return;
    }
    n->in = (OVERLAPPED){};
    n->from_size = sizeof n->from;
    n->receiving = true;
    WSABUF b = {BUFFER, (char *)n->buf};
    bool ok;
    if (s->listening) {
        n->next = new_socket(n->p, 0);
        ok = accept_ex(n->h, n->next, n->buf, 0, ACCEPT_SIZE, ACCEPT_SIZE, &got, &n->in);
    } else if (s->type == SOCK_DGRAM) ok = !WSARecvFrom(n->h, &b, 1, &got, &flags, (SOCKADDR *)&n->from, &n->from_size, &n->in, nullptr);
    else ok = !WSARecv(n->h, &b, 1, &got, &flags, &n->in, nullptr);
    if (!ok && WSAGetLastError() != WSA_IO_PENDING) n->receiving = false, broken(n, last(SOCKET_ERROR));
}

static void settle(Net *n)
{
    Sock *p = n->p, *s = p->peer;
    if (n->h != INVALID_SOCKET) {
        transmit(n);
        receive(n);
        if (!s->closed || (p->head && n->ready) || n->sending) return;
        closesocket(n->h);
        n->h = INVALID_SOCKET;
    }
    if (n->receiving || n->sending) return;
    if (n->next != INVALID_SOCKET) closesocket(n->next);
    p->net = nullptr;
    sock_shut(p);
    free(n);
}

static void accepted(Net *n)
{
    Sock *l = n->p->peer, *s = sock_new(SOCK_STREAM), *p = sock_new(SOCK_STREAM);
    s->family = p->family = l->family;
    s->limit = p->limit = l->limit;
    s->pid = l->pid;
    s->ready = true;
    sock_pair(s, p);
    setsockopt(n->next, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&n->h, sizeof n->h);
    Net *k = net_new(p, n->next);
    n->next = INVALID_SOCKET;
    k->ready = k->bound = true;
    name_sock(k);
    receive(k);
    sock_pend(l, s);
}

static void connected(Net *n, i32 err)
{
    Sock *s = n->p->peer;
    n->connecting = false;
    s->ready = true;
    if (err) {
        broken(n, err);
        return;
    }
    setsockopt(n->h, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
    n->ready = true;
    name_sock(n);
    sock_wake(s);
}

static void arrived(Net *n, i32 err, u32 got)
{
    Sock *p = n->p, *s = p->peer;
    n->receiving = false;
    if (s->closed) return;
    if (n->connecting) connected(n, err);
    else if (s->listening) {
        if (!err) accepted(n);
        else closesocket(n->next), n->next = INVALID_SOCKET;
    } else if (s->type == SOCK_DGRAM) {
        if (err == ECONNRESET) s->error = s->there[1] ? ECONNREFUSED : 0;
        else if (!err) {
            sock_push(s, n->buf, got);
            from_windows(&n->from, s->tail->addr);
        }
        if (s->error) sock_wake(s);
    } else if (err) broken(n, err);
    else if (got) sock_push(s, n->buf, got);
    else p->shut_write = true, sock_wake(s);
}

static void completed(Net *n, const OVERLAPPED *o)
{
    DWORD got = 0, flags;
    i32 err = n->h == INVALID_SOCKET || WSAGetOverlappedResult(n->h, (OVERLAPPED *)o, &got, FALSE, &flags) ? 0 : last(SOCKET_ERROR);
    if (o == &n->in) arrived(n, err, got);
    else {
        n->sending = false;
        if (err) broken(n, err);
        else if (n->p->head) sock_take(n->p, nullptr, got, false);
    }
    settle(n);
}

static i32 start_connect(Net *n, const u8 *to)
{
    Sock *s = n->p->peer;
    SOCKADDR_STORAGE w;
    int size = to_windows(to, &w);
    if (s->type == SOCK_DGRAM) {
        i32 err = last(connect(n->h, (SOCKADDR *)&w, size));
        memset(s->there, 0, sizeof s->there);
        if (!err) n->bound = n->ready = true, name_sock(n);
        return err;
    }
    i32 err = bind_any(n);
    if (err) return err;
    bool loop = to[1] == PF_INET_BSD ? to[4] == 127 : IN6_IS_ADDR_LOOPBACK(&((SOCKADDR_IN6 *)&w)->sin6_addr);
    TCP_INITIAL_RTO_PARAMETERS once = {TCP_INITIAL_RTO_UNSPECIFIED_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
    DWORD got;
    if (loop) WSAIoctl(n->h, SIO_TCP_INITIAL_RTO, &once, sizeof once, nullptr, 0, &got, nullptr, nullptr);
    memcpy(s->there, to, ADDRESS);
    n->in = (OVERLAPPED){};
    n->connecting = n->receiving = true;
    if (connect_ex(n->h, (SOCKADDR *)&w, size, nullptr, 0, nullptr, &n->in) || WSAGetLastError() == WSA_IO_PENDING) return 0;
    err = last(SOCKET_ERROR);
    n->connecting = n->receiving = false;
    return err;
}

static bool translate(const Sock *s, u32 *level, u32 *name)
{
    static const struct {
        u16 level, name, to;
    } same[] = {
        {0xFFFF, 8, SO_KEEPALIVE}, {0xFFFF, 0x20, SO_BROADCAST}, {0xFFFF, 0x1001, SO_SNDBUF}, {0xFFFF, 0x1002, SO_RCVBUF},
        {6, 1, TCP_NODELAY}, {6, 0x10, TCP_KEEPIDLE}, {6, 0x101, TCP_KEEPINTVL}, {6, 0x102, TCP_KEEPCNT},
        {0, 4, IP_TTL}, {0, 9, IP_MULTICAST_IF}, {0, 10, IP_MULTICAST_TTL}, {0, 11, IP_MULTICAST_LOOP}, {0, 12, IP_ADD_MEMBERSHIP}, {0, 13, IP_DROP_MEMBERSHIP},
        {41, 4, IPV6_UNICAST_HOPS}, {41, 9, IPV6_MULTICAST_IF}, {41, 10, IPV6_MULTICAST_HOPS}, {41, 11, IPV6_MULTICAST_LOOP}, {41, 12, IPV6_ADD_MEMBERSHIP}, {41, 13, IPV6_DROP_MEMBERSHIP}, {41, 27, IPV6_V6ONLY},
    };
    if (*level == 0xFFFF && (*name == 4 || *name == 0x200) && s->type == SOCK_DGRAM) return *name = SO_REUSEADDR, true;
    for (u32 i = 0; i < countof(same); i++)
        if (same[i].level == *level && same[i].name == *name) return *name = same[i].to, true;
    return false;
}

static i32 set_option(Net *n, Call *c)
{
    if (c->level == 0xFFFF && (c->name == 0x80 || c->name == 0x1080) && c->size >= 8) {
        LINGER l = {(u_short)rd32(c->data), (u_short)rd32(c->data + 4)};
        return last(setsockopt(n->h, SOL_SOCKET, SO_LINGER, (char *)&l, sizeof l));
    }
    if (!translate(c->s, &c->level, &c->name)) return 0;
    if (c->size == 1) c->data[1] = c->data[2] = c->data[3] = 0, c->size = 4;
    return last(setsockopt(n->h, (int)c->level, (int)c->name, (char *)c->data, (int)c->size));
}

static i32 get_option(Net *n, Call *c)
{
    memset(c->data, 0, sizeof c->data);
    if (!translate(c->s, &c->level, &c->name)) return 0;
    return last(getsockopt(n->h, (int)c->level, (int)c->name, (char *)c->data, (int *)&c->size));
}

static i32 open_net(Sock *p, u32 protocol)
{
    SOCKET h = new_socket(p, protocol);
    if (h == INVALID_SOCKET) return last(SOCKET_ERROR);
    net_new(p, h);
    if (p->type == SOCK_DGRAM) ioctlsocket(h, FIONBIO, &(u_long){1});
    return 0;
}

static i32 answer(Call *c)
{
    Sock *s = c->s;
    Net *n = s->peer->net;
    SOCKADDR_STORAGE w;
    int size;
    i32 err = 0;
    switch (c->op) {
    case OPEN: return open_net(s->peer, c->name);
    case BIND:
        size = to_windows(c->data, &w);
        err = last(bind(n->h, (SOCKADDR *)&w, size));
        if (!err) n->bound = true, n->ready = s->type == SOCK_DGRAM, name_sock(n);
        break;
    case LISTEN:
        err = bind_any(n);
        if (!err) err = last(listen(n->h, (int)max(c->name, 1u)));
        if (!err) s->listening = true, s->backlog = c->name, name_sock(n);
        break;
    case CONNECT: err = start_connect(n, c->data); break;
    case SET: return set_option(n, c);
    case GET: return get_option(n, c);
    }
    receive(n);
    return err;
}

static DWORD WINAPI serve(void *arg)
{
    (void)arg;
    lock();
    kernel_thread();
    unlock();
    for (;;) {
        OVERLAPPED_ENTRY e[64];
        ULONG k;
        if (!GetQueuedCompletionStatusEx(queue, e, countof(e), &k, INFINITE, FALSE)) die("cannot wait for the network (%lu)", GetLastError());
        lock();
        for (ULONG i = 0; i < k; i++) {
            void *what = e[i].lpOverlapped;
            if (e[i].lpCompletionKey == REQUEST) {
                Call *c = what;
                c->err = answer(c);
                c->done = true;
                wake_all(c);
            } else if (e[i].lpCompletionKey == KICK) {
                Sock *p = what;
                p->kicked = false;
                if (p->net) settle(p->net);
                sock_unref(p);
            } else completed((Net *)e[i].lpCompletionKey, what);
        }
        unlock();
    }
}

static void *extension(SOCKET h, GUID id)
{
    void *f = nullptr;
    DWORD n;
    WSAIoctl(h, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id, &f, sizeof f, &n, nullptr, nullptr);
    return f;
}

void net_start(void)
{
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d)) die("cannot start the network");
    SOCKET h = socket(AF_INET, SOCK_STREAM, 0);
    connect_ex = extension(h, (GUID)WSAID_CONNECTEX);
    accept_ex = extension(h, (GUID)WSAID_ACCEPTEX);
    closesocket(h);
    if (!connect_ex || !accept_ex) die("cannot start the network");
    K->net = queue = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    CloseHandle(CreateThread(nullptr, 0, serve, nullptr, 0, nullptr));
}

static void post(ULONG_PTR key, void *what)
{
    static HANDLE h;
    if (!h) DuplicateHandle(server(), K->net, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    PostQueuedCompletionStatus(h, 0, key, what);
}

void net_kick(Sock *p)
{
    if (!p->kicked) p->kicked = true, p->refs++, post(KICK, p);
}

static i32 call(Sock *s, u32 op, u32 level, u32 name, void *data, u32 *size)
{
    u32 n = size ? min(*size, 256u) : 0;
    lock();
    Call *c = kalloc(sizeof *c);
    *c = (Call){.s = s, .op = op, .level = level, .name = name, .size = n};
    memcpy(c->data, data, n);
    post(REQUEST, c);
    while (!c->done) sleep_on(c, FOREVER);
    i32 err = c->err;
    if (op == GET) memcpy(data, c->data, n), *size = min(n, c->size);
    kfree(c, sizeof *c);
    unlock();
    return err;
}

i32 net_open(u32 family, u32 type, u32 protocol, Sock **out)
{
    lock();
    Sock *s = sock_new(type), *p = sock_new(type);
    s->family = p->family = (u8)family;
    s->limit = p->limit = NET_ROOM;
    s->ready = type == SOCK_DGRAM;
    sock_pair(s, p);
    unlock();
    *out = s;
    return call(s, OPEN, 0, protocol, nullptr, nullptr);
}

static i32 with_address(Sock *s, u32 op, const u8 *sa, u32 len)
{
    u8 a[ADDRESS] = {};
    memcpy(a, sa, min(len, (u32)ADDRESS));
    if (op == BIND && a[1] != s->family) return EAFNOSUPPORT;
    return call(s, op, 0, 0, a, &(u32){ADDRESS});
}

i32 net_bind(Sock *s, const u8 *sa, u32 len) { return with_address(s, BIND, sa, len); }
i32 net_listen(Sock *s, u32 backlog) { return call(s, LISTEN, 0, backlog, nullptr, nullptr); }

i32 net_connect(Sock *s, const u8 *sa, u32 len, bool wait)
{
    if (s->type == SOCK_STREAM) {
        if (s->listening) return EINVAL;
        if (s->ready) return EISCONN;
        if (s->connecting) return EALREADY;
        s->connecting = true;
    }
    i32 err = with_address(s, CONNECT, sa, len);
    if (err || s->type == SOCK_DGRAM) return s->connecting = false, err;
    if (!wait) return EINPROGRESS;
    lock();
    while (!s->ready && !err) err = sleep_on(s, FOREVER);
    if (!err) err = s->error, s->error = 0;
    unlock();
    return err;
}

i32 net_set(Sock *s, u32 level, u32 name, const void *data, u32 size) { return call(s, SET, level, name, (void *)data, &size); }
i32 net_get(Sock *s, u32 level, u32 name, void *data, u32 *size) { return call(s, GET, level, name, data, size); }
