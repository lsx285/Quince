#include "file.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#pragma comment(lib, "iphlpapi")
#pragma comment(lib, "ws2_32")

enum { RT_DUMP = 1, RT_LIST = 3, RT_LIST2 = 6, RT_DUMP2, LINKS = 2, ADDRESSES = 8, SERVERS = 4, AF_LINK_BSD = 18 };
enum { NETMASK = 4, IFP = 0x10, IFA = 0x20, BROADCAST = 0x80, DST = 1, GATEWAY = 2 };

typedef struct {
    u32 index, mtu, flags, nv6, servers;
    const char *name;
    u8 mac[6], v4[4], mask[4], router[4], type;
    struct {
        u8 addr[28];
        u32 prefix;
    } v6[ADDRESSES];
    char server[SERVERS][INET6_ADDRSTRLEN];
} Interface;

typedef struct {
    u8 *at;
    u32 used, cap;
} Out;

static void read_adapter(const IP_ADAPTER_ADDRESSES *a, Interface *o)
{
    o->index = a->Ipv6IfIndex ? a->Ipv6IfIndex : a->IfIndex;
    o->mtu = o->type == 24 ? 16384 : a->Mtu;
    memcpy(o->mac, a->PhysicalAddress, min(a->PhysicalAddressLength, 6ul));
    for (const IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
        const SOCKADDR *s = u->Address.lpSockaddr;
        if (s->sa_family == AF_INET && !o->v4[0]) {
            memcpy(o->v4, &((const SOCKADDR_IN *)s)->sin_addr, 4);
            u32 m = _byteswap_ulong(u->OnLinkPrefixLength ? ~0u << (32 - u->OnLinkPrefixLength) : 0);
            memcpy(o->mask, &m, 4);
        } else if (s->sa_family == AF_INET6 && o->nv6 < ADDRESSES) {
            u8 *v = o->v6[o->nv6].addr;
            memcpy(v, s, 28);
            v[0] = 28, v[1] = PF_INET6_BSD;
            o->v6[o->nv6++].prefix = u->OnLinkPrefixLength;
        }
    }
    for (const IP_ADAPTER_GATEWAY_ADDRESS *g = a->FirstGatewayAddress; g; g = g->Next)
        if (g->Address.lpSockaddr->sa_family == AF_INET && !o->router[0]) memcpy(o->router, &((const SOCKADDR_IN *)g->Address.lpSockaddr)->sin_addr, 4);
    for (const IP_ADAPTER_DNS_SERVER_ADDRESS *d = a->FirstDnsServerAddress; d && o->servers < SERVERS; d = d->Next) {
        const SOCKADDR *s = d->Address.lpSockaddr;
        const void *from = s->sa_family == AF_INET ? (const void *)&((const SOCKADDR_IN *)s)->sin_addr : &((const SOCKADDR_IN6 *)s)->sin6_addr;
        if (inet_ntop(s->sa_family, from, o->server[o->servers], INET6_ADDRSTRLEN)) o->servers++;
    }
}

static u32 interfaces(Interface out[LINKS])
{
    SOCKADDR_IN far_away = {.sin_family = AF_INET, .sin_addr.s_addr = 0x08080808};
    DWORD best = 0;
    ULONG size = 1 << 16;
    u32 n = 1;
    IP_ADAPTER_ADDRESSES *list = malloc(size);
    while (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_INCLUDE_GATEWAYS, nullptr, list, &size) == ERROR_BUFFER_OVERFLOW) list = realloc(list, size);
    GetBestInterfaceEx((SOCKADDR *)&far_away, &best);
    out[0] = (Interface){.name = "lo0", .type = 24, .flags = 0x8049};
    out[1] = (Interface){.name = "en0", .type = 6, .flags = 0x8863};
    for (const IP_ADAPTER_ADDRESSES *a = list; a; a = a->Next) {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) read_adapter(a, &out[0]);
        else if (best && a->IfIndex == best) read_adapter(a, &out[1]), n = 2;
    }
    free(list);
    return n;
}

static void *put(Out *o, const void *from, u32 n)
{
    u8 *to = o->at + o->used;
    o->used += (n + 3) & ~3u;
    if (o->used > o->cap) die("the interface list is too long");
    return from ? memcpy(to, from, n) : to;
}

static void put_v4(Out *o, const u8 *a)
{
    u8 s[16] = {16, PF_INET_BSD};
    memcpy(s + 4, a, 4);
    put(o, s, 16);
}

static void put_link(Out *o, const Interface *v)
{
    u8 s[20] = {20, AF_LINK_BSD, (u8)v->index, (u8)(v->index >> 8), v->type, 3, v->type == 6 ? 6 : 0};
    memcpy(s + 8, v->name, 3);
    if (v->type == 6) memcpy(s + 11, v->mac, 6);
    put(o, s, 20);
}

static void finish(Out *o, u32 start) { *(u16 *)(o->at + start) = (u16)(o->used - start); }

static void put_interface(Out *o, const Interface *v, bool wide)
{
    u32 start = o->used, size = wide ? 160 : 112;
    u8 *m = put(o, nullptr, size), *d = m + (wide ? 32 : 16);
    m[2] = 5;
    m[3] = wide ? 0x12 : 0xE;
    *(u32 *)(m + 4) = IFP;
    *(u32 *)(m + 8) = v->flags;
    *(u16 *)(m + 12) = (u16)v->index;
    d[0] = v->type;
    d[3] = v->type == 6 ? 6 : 0;
    d[4] = v->type == 6 ? 14 : 4;
    *(u32 *)(d + 8) = v->mtu;
    if (wide) *(u32 *)(d + 16) = 1000000000;
    put_link(o, v);
    finish(o, start);
}

static u32 put_address(Out *o, const Interface *v, u32 addrs)
{
    u32 start = o->used;
    u8 *m = put(o, nullptr, 20);
    m[2] = 5;
    m[3] = 0xC;
    *(u32 *)(m + 4) = addrs;
    *(u16 *)(m + 12) = (u16)v->index;
    return start;
}

static void put_addresses(Out *o, const Interface *v)
{
    if (v->v4[0]) {
        u32 start = put_address(o, v, NETMASK | IFA | BROADCAST);
        put_v4(o, v->mask);
        put_v4(o, v->v4);
        put_v4(o, v->type == 6 ? (u8[4]){v->v4[0] | (u8)~v->mask[0], v->v4[1] | (u8)~v->mask[1], v->v4[2] | (u8)~v->mask[2], v->v4[3] | (u8)~v->mask[3]} : v->v4);
        finish(o, start);
    }
    for (u32 i = 0; i < v->nv6; i++) {
        u8 mask[28] = {28, PF_INET6_BSD};
        for (u32 b = 0; b < v->v6[i].prefix; b++) mask[8 + b / 8] |= 0x80 >> b % 8;
        u32 start = put_address(o, v, NETMASK | IFA);
        put(o, mask, 28);
        put(o, v->v6[i].addr, 28);
        finish(o, start);
    }
}

static void put_route(Out *o, const Interface *v, const u8 *to, const u8 *mask, const u8 *via, u32 flags)
{
    u32 start = o->used;
    u8 *m = put(o, nullptr, 92);
    m[2] = 5;
    m[3] = 4;
    *(u16 *)(m + 4) = (u16)v->index;
    *(u32 *)(m + 8) = flags;
    *(u32 *)(m + 12) = DST | GATEWAY | NETMASK;
    put_v4(o, to);
    if (via) put_v4(o, via);
    else put_link(o, v);
    put_v4(o, mask);
    finish(o, start);
}

static bool is_loopback(const u8 *to) { return to[1] == PF_INET_BSD ? to[4] == 127 : to[1] == PF_INET6_BSD && !rd64(to + 8) && be64(to + 16) == 1; }

u32 net_route(const u8 *request, u64 n, u8 *reply, u32 room)
{
    Interface v[LINKS];
    Out o = {.at = reply, .cap = room};
    if (n < 92) return 0;
    const u8 *to = request + 92;
    u8 *m = put(&o, request, 92);
    *(u32 *)(m + 16) = task->pid;
    u32 count = interfaces(v), flags = 0x41 | (*(u32 *)(m + 12) & DST ? 0x800 : 0);
    if ((request[3] != 4 && request[3] != 0x11) || n < 108) {
        *(u32 *)(m + 8) |= 0x40;
        *(u32 *)(m + 12) = 0;
        finish(&o, 0);
        return o.used;
    }
    bool v4 = to[1] == PF_INET_BSD, loop = is_loopback(to);
    m[3] = 4;
    const Interface *i = &v[loop ? 0 : count - 1];
    if (!loop && count < 2) *(u32 *)(m + 24) = ESRCH;
    bool far_end = !loop && v4 && i->router[0] && (rd32(to + 4) ^ rd32(i->v4)) & rd32(i->mask);
    *(u16 *)(m + 4) = (u16)i->index;
    *(u32 *)(m + 8) = flags | (far_end ? 2 : 0);
    *(u32 *)(m + 12) = DST | GATEWAY | IFP | (v4 ? IFA : 0);
    put(&o, to, v4 ? 16 : 28);
    if (far_end) put_v4(&o, i->router);
    else put_link(&o, i);
    put_link(&o, i);
    if (v4) put_v4(&o, i->v4);
    finish(&o, 0);
    return o.used;
}

Ret net_list(const u32 *mib, u64 old, u64 len)
{
    Interface v[LINKS];
    u32 n = interfaces(v), family = mib[3], op = mib[4];
    Out o = {.at = calloc(1, 1 << 16), .cap = 1 << 16};
    if (op == RT_LIST || op == RT_LIST2)
        for (u32 i = 0; i < n; i++) {
            if (mib[5] && mib[5] != v[i].index) continue;
            put_interface(&o, &v[i], op == RT_LIST2);
            put_addresses(&o, &v[i]);
        }
    else if ((op == RT_DUMP || op == RT_DUMP2) && family != PF_INET6_BSD) {
        static const u8 none[4], loop[4] = {127}, loop_mask[4] = {255};
        if (n > 1 && v[1].router[0]) put_route(&o, &v[1], none, none, v[1].router, 0x803);
        if (n > 1) put_route(&o, &v[1], (u8[4]){v[1].v4[0] & v[1].mask[0], v[1].v4[1] & v[1].mask[1], v[1].v4[2] & v[1].mask[2], v[1].v4[3] & v[1].mask[3]}, v[1].mask, nullptr, 0x101);
        put_route(&o, &v[0], loop, loop_mask, v[0].v4, 0x803);
    }
    u64 room = old ? *(u64 *)len : 0;
    i32 err = old && room < o.used ? ENOMEM : 0;
    if (old && !err) memcpy((void *)old, o.at, o.used);
    *(u64 *)len = err ? room : old ? o.used : o.used + 512;
    free(o.at);
    return (Ret){.err = err};
}

Ret net_control(u32 cmd, u64 arg)
{
    Interface v[LINKS], *i = nullptr;
    u32 n = interfaces(v);
    char *r = (char *)arg;
    u32 *out = (u32 *)(r + 16);
    for (u32 k = 0; k < n; k++)
        if (!strncmp(v[k].name, r, 16)) i = &v[k];
    if (!i) return (Ret){.err = ENXIO};
    u8 sa[16] = {16, PF_INET_BSD};
    switch (cmd) {
    case 0xC0206911: *out = (u16)i->flags; return (Ret){};
    case 0xC0206933: *out = i->mtu; return (Ret){};
    case 0xC0206921: memcpy(sa + 4, i->v4, 4); memcpy(out, sa, 16); return (Ret){};
    case 0xC02069AD: *out = i->type == 6 ? 2 : 1; return (Ret){};
    case 0xC020698E: case 0xC02069A0: case 0xC02069CC: case 0xC02069DA: case 0xC02069D9: case 0xC020698A: *out = 0; return (Ret){};
    case 0xC020699F: *out = i->type; return (Ret){};
    case 0xC0206925: memcpy(sa + 4, i->mask, 4); memcpy(out, sa, 16); return (Ret){};
    }
    tracef("interface control %x\n", cmd);
    return (Ret){.err = ENOTSUP};
}

void net_describe(HANDLE to)
{
    Interface v[LINKS];
    char text[2048], a[3][INET_ADDRSTRLEN];
    DWORD done;
    if (interfaces(v) < 2) return;
    inet_ntop(AF_INET, v[1].v4, a[0], sizeof a[0]);
    inet_ntop(AF_INET, v[1].mask, a[1], sizeof a[1]);
    inet_ntop(AF_INET, v[1].router, a[2], sizeof a[2]);
    int n = snprintf(text, sizeof text,
                     "d.init\nd.add Addresses * %s\nd.add SubnetMasks * %s\nd.add Router %s\nd.add InterfaceName en0\nset State:/Network/Service/quince/IPv4\n"
                     "d.init\nd.add ServerAddresses *",
                     a[0], a[1], a[2]);
    for (u32 i = 0; i < v[1].servers; i++) n += snprintf(text + n, sizeof text - (size_t)n, " %s", v[1].server[i]);
    n += snprintf(text + n, sizeof text - (size_t)n, "\nset State:/Network/Service/quince/DNS\n");
    for (u32 i = 0; i < v[1].nv6; i++) {
        char six[INET6_ADDRSTRLEN];
        const u8 *at = v[1].v6[i].addr + 8;
        if ((*at & 0xE0) != 0x20) continue;
        inet_ntop(AF_INET6, at, six, sizeof six);
        n += snprintf(text + n, sizeof text - (size_t)n, "d.init\nd.add Addresses * %s\nd.add PrefixLength * %u\nd.add Router fe80::1\nd.add InterfaceName en0\nset State:/Network/Service/quince/IPv6\n", six, v[1].v6[i].prefix);
        break;
    }
    WriteFile(to, text, (DWORD)n, &done, nullptr);
}

enum { PATH_ADD = 1, PATH_REMOVE, PATH_PARAMETERS, PATH_RESULT, PATH_INTERFACE = 9, PATH_COUNTS = 11, PATH_UPDATED = 16, PATH_ADD_FLOW, PATH_REMOVE_FLOW, PATH_SIGN = 20, PATH_ADDRESS, PATH_VALIDATE = 23, PATH_FINAL = 26 };
enum { HAS_BOUND = 9, HAS_REMOTE = 13, NOT_TYPE = 101, NEED_TYPE = 111, HAS_ENDPOINT = 201, FLOW_SIZE = 48, WIRED = 2 };
enum { LOCAL = 1, DIRECT = 2, V4 = 4, V6 = 8, SATISFIED = 0x20, FLOW_ON = 0x40, FLOW_ALIVE = 0x80, GLOBAL = 0x100000 };

typedef struct Flow {
    struct Flow *next;
    u8 id[16];
} Flow;

typedef struct Client {
    struct Client *next;
    const Sock *owner;
    Flow *flows;
    u8 id[16];
    bool seen;
    u32 size;
    u8 params[];
} Client;

static Client *clients;
static SRWLOCK guard = SRWLOCK_INIT;

static Client **client_at(const Sock *s, const u8 *id)
{
    Client **p = &clients;
    while (*p && ((*p)->owner != s || memcmp((*p)->id, id, 16))) p = &(*p)->next;
    return p;
}

static void client_free(Client **p)
{
    Client *c = *p;
    *p = c->next;
    for (Flow *f = c->flows, *next; f; f = next) next = f->next, free(f);
    free(c);
}

static u8 *tag(u8 *at, u8 type, const void *v, u32 n)
{
    *at = type;
    memcpy(at + 1, &n, 4);
    memcpy(at + 5, v, n);
    return at + 5 + n;
}

static u32 result_of(const Client *c, u8 *out)
{
    Interface v[LINKS];
    u32 n = interfaces(v), pick = n - 1, reason = 0;
    const u8 *to = nullptr;
    char bound[16] = {};
    bool denied = n < 2;
    for (u32 at = 0; at + 5 <= c->size;) {
        const u8 *p = c->params + at;
        u32 len = rd32(p + 1);
        if (len > c->size - at - 5) break;
        if (*p == HAS_BOUND && len) memcpy(bound, p + 5, min(len, 15u));
        if (*p == HAS_REMOTE && len > 8) to = p + 6;
        if (*p == HAS_ENDPOINT && len >= 8) to = p + 5;
        if (*p == NEED_TYPE && len) denied |= p[5] != WIRED;
        if (*p == NOT_TYPE && len) denied |= p[5] == WIRED;
        at += 5 + len;
    }
    bool v4 = to && to[1] == PF_INET_BSD, v6 = to && to[1] == PF_INET6_BSD;
    static const u8 one[16] = {[15] = 1};
    if ((v4 && to[4] == 127) || (v6 && !memcmp(to + 8, one, 16)) || !strcmp(bound, "lo0")) pick = 0, denied = false;
    else if (bound[0] && strcmp(bound, "en0")) denied = true;
    const Interface *i = &v[pick];
    bool wide = false;
    for (u32 k = 0; k < i->nv6; k++) wide |= !pick || (i->v6[k].addr[8] & 0xE0) == 0x20;
    u32 flags = (denied ? 0 : SATISFIED) | (i->v4[0] && !v6 ? V4 : 0) | (wide && !v4 ? V6 : 0) | (pick ? GLOBAL : LOCAL | DIRECT), routed = 1;
    if (pick && v4 && !((rd32(to + 4) ^ rd32(i->v4)) & rd32(i->mask))) flags |= DIRECT;
    u8 *p = tag(out, 7, &flags, 4);
    if (denied) p = tag(p, 18, &reason, 4);
    p = tag(p, 1, c->id, 16);
    p = tag(p, 2, &routed, 4);
    if (!denied) {
        u32 link[2] = {1, i->index};
        p = tag(p, 5, &i->index, 4);
        p = tag(p, 10, &i->mtu, 4);
        if (pick && i->router[0]) {
            u8 gate[28] = {16, PF_INET_BSD};
            memcpy(gate + 4, i->router, 4);
            p = tag(p, 212, gate, 28);
        }
        p = tag(p, 8, link, 8);
    }
    for (const Flow *f = c->flows; f; f = f->next) {
        u8 one_flow[FLOW_SIZE], *q = tag(one_flow, 16, f->id, 16);
        q = tag(q, 7, &(u32){FLOW_ON | FLOW_ALIVE}, 4);
        q = tag(q, 8, (u32[2]){0, i->index}, 8);
        p = tag(p, 11, one_flow, (u32)(q - one_flow));
    }
    return (u32)(p - out);
}

static i32 describe_interface(u32 index, u8 *out)
{
    Interface v[LINKS];
    u32 n = interfaces(v);
    for (u32 k = 0; k < n; k++) {
        const Interface *i = &v[k];
        if (i->index != index) continue;
        u32 head[6] = {index, 1, k ? WIRED : 1, 0, 0x280 | (k ? 0x1500 : 0x1000) | (i->nv6 ? 0x2000 : 0), i->mtu};
        memset(out, 0, 116);
        strcpy((char *)out, i->name);
        memcpy(out + 24, head, sizeof head);
        memcpy(out + 92, i->mask, 4);
        u32 wide = rd32(i->v4) | ~rd32(i->mask);
        memcpy(out + 96, &wide, 4);
        return 0;
    }
    return ENOENT;
}

static i32 local_address(u32 index, u8 *sa)
{
    Interface v[LINKS];
    u32 n = interfaces(v);
    for (u32 k = 0; k < n; k++) {
        if (v[k].index != index) continue;
        if (sa[1] == PF_INET_BSD) return memcpy(sa + 4, v[k].v4, 4), 0;
        if (sa[1] == PF_INET6_BSD && v[k].nv6) return memcpy(sa, v[k].v6[0].addr, 28), 0;
    }
    return ENOENT;
}

Ret path_open(void)
{
    lock();
    Sock *s = sock_new(SOCK_DGRAM);
    unlock();
    i32 fd = fd_add(file_new(nullptr, F_SOCKET, 0, "necp", s), true, 0);
    return fd < 0 ? (Ret){.err = EMFILE} : (Ret){.v0 = (u64)fd};
}

static Ret act(const Sock *s, u32 op, u8 *id, u8 *buf, u64 size)
{
    Client **p = id && op != PATH_INTERFACE && op != PATH_ADDRESS ? client_at(s, id) : nullptr, *c = p ? *p : nullptr;
    i32 err = 0;
    switch (op) {
    case PATH_ADD:
        c = calloc(1, sizeof *c + size);
        c->owner = s;
        c->size = (u32)size;
        memcpy(c->params, buf, size);
        file_random((u64)c->id, 16);
        memcpy(id, c->id, 16);
        c->next = clients;
        clients = c;
        return (Ret){};
    case PATH_INTERFACE: return size < 116 ? (Ret){.err = EINVAL} : (Ret){.err = describe_interface(rd32(id), buf)};
    case PATH_ADDRESS: return (Ret){.err = local_address(rd32(id), buf)};
    case PATH_COUNTS: memset(buf, 0, size); return (Ret){};
    case PATH_SIGN: memset(buf, 1, min(size, 32ull)); return (Ret){};
    case PATH_VALIDATE: return (Ret){};
    case PATH_REMOVE: case PATH_PARAMETERS: case PATH_RESULT: case PATH_UPDATED: case PATH_FINAL: case PATH_ADD_FLOW: break;
    case PATH_REMOVE_FLOW:
        for (Client *k = clients; k; k = k->next)
            for (Flow **f = &k->flows; *f;) {
                Flow *at = *f;
                if (memcmp(at->id, id, 16)) f = &at->next;
                else *f = at->next, free(at);
            }
        return (Ret){};
    default: tracef("path action %u\n", op); return (Ret){.err = ENOTSUP};
    }
    if (!c) return (Ret){.err = ENOENT};
    if (op == PATH_REMOVE) client_free(p);
    else if (op == PATH_PARAMETERS) {
        if (size < c->size) return (Ret){.err = EINVAL};
        memcpy(buf, c->params, c->size);
        return (Ret){.v0 = c->size};
    } else if (op == PATH_ADD_FLOW) {
        Flow *f = calloc(1, sizeof *f);
        file_random((u64)f->id, 16);
        memcpy(buf + 16, f->id, 16);
        f->next = c->flows;
        c->flows = f;
        c->seen = false;
    } else if (op == PATH_RESULT || !c->seen) {
        u32 flows = 0;
        for (const Flow *f = c->flows; f; f = f->next) flows++;
        u8 *out = malloc(256 + flows * (FLOW_SIZE + 5));
        u32 n = result_of(c, out);
        c->seen = true;
        if (size < n) err = EINVAL;
        else memcpy(buf, out, n);
        free(out);
        return (Ret){.v0 = err ? 0 : n, .err = err};
    }
    return (Ret){};
}

Ret path_act(const u64 *a)
{
    File *f = file_get((i32)a[0]);
    if (!f || strcmp(f->path, "necp")) return (Ret){.err = f ? EINVAL : EBADF};
    AcquireSRWLockExclusive(&guard);
    Ret r = act(f->obj, (u32)a[1], (u8 *)a[2], (u8 *)a[4], a[5]);
    ReleaseSRWLockExclusive(&guard);
    return r;
}

u32 net_source(const u8 *request, u8 *reply)
{
    Interface v[LINKS];
    u32 n = interfaces(v), old = rd32(request) == 1;
    const u8 *to = request + 8;
    bool v4 = to[1] == PF_INET_BSD, near_by = is_loopback(to);
    const Interface *i = &v[near_by ? 0 : n - 1];
    u16 rank = v4 ? 35 : 40, label = v4 ? 4 : 1, tail[6] = {label, rank, label, rank, (u16)i->index};
    u32 flags = 0;
    memset(reply, 0, 56);
    if (v4 && i->v4[0]) {
        reply[0] = 16, reply[1] = PF_INET_BSD;
        memcpy(reply + 4, i->v4, 4);
        flags = 0x20;
    }
    for (u32 k = 0; !v4 && !flags && k < i->nv6; k++)
        if (near_by || (i->v6[k].addr[8] & 0xE0) == 0x20 || to[8] == 0xFE) memcpy(reply, i->v6[k].addr, 28), flags = 0x20;
    if (old) {
        memcpy(reply + 30, tail, 8);
        return 40;
    }
    memcpy(reply + 40, &flags, 4);
    memcpy(reply + 44, tail, 12);
    return 56;
}
