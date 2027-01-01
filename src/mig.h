#pragma once
#include "kern.h"

typedef struct {
    Msg *m;
    const u8 *in, *end;
    u8 *out;
    Port *port[32];
    u8 carried[32];
    u32 nports;
    u32 data_size;
    void *data;
    bool ool;
} Call;

static inline u32 arg32(const Call *c, u32 off) { return c->end - c->in >= (i64)off + 4 ? rd32(c->in + off) : 0; }
static inline u64 arg64(const Call *c, u32 off) { return c->end - c->in >= (i64)off + 8 ? rd64(c->in + off) : 0; }
static inline void put32(Call *c, u32 v) { memcpy(c->out, &v, 4), c->out += 4; }
static inline void put64(Call *c, u64 v) { memcpy(c->out, &v, 8), c->out += 8; }
static inline void put(Call *c, const void *p, u32 n) { memcpy(c->out, p, n), c->out += (n + 3) & ~3u; }
static inline void put_port(Call *c, Port *p)
{
    if (p) port_ref(p), p->srights++;
    c->port[c->nports] = p;
    c->carried[c->nports++] = MOVE_SEND;
}

u32 iokit_call(Call *c, Port *p, u32 id);
