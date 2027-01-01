#include "mig.h"

enum { INFO = 0xC68, STATE = 2 * PAGE, PLANE = 0x98, MOST_PLANES = 20, BULK = 0x84 };
enum { BAD_ARGUMENT = (i32)0xE00002C2, UNSUPPORTED = (i32)0xE00002C7, FULL = (i32)0xE00002DB, NOT_FOUND = (i32)0xE00002F0, EXHAUSTED = (i32)0xE00002BD };
enum : u32 { DICTIONARY = 1, ARRAY, SET, NUMBER, SYMBOL = 8, CHARS, DATA, FLAG, OBJECT, END = 0x80000000, SIGNATURE = 0xD3 };

typedef struct Value {
    struct Value *next;
    u32 size, key;
    u8 data[];
} Value;

typedef struct Surface {
    struct Surface *next;
    Memory *state, *pixels;
    Port *port;
    Value *values;
    u32 id, refs, bytes;
    bool screen;
    u8 info[INFO];
} Surface;

typedef struct Mapping {
    struct Mapping *next;
    Surface *s;
    u64 state, base;
    u32 refs;
    bool detached, used[2];
} Mapping;

typedef struct {
    Task *task;
    Mapping *map;
} Client;

typedef struct {
    const u8 *p, *end;
    const u8 *seen[1024];
    u32 nseen;
} Parser;

typedef struct {
    u8 *p;
    u32 n, cap;
} Buffer;

typedef struct {
    u64 registry;
    u32 pad, seed, pad2[2], used[2], values, pad3, bytes, pad4[2];
    u8 bulk[BULK];
} State;

static void append(Buffer *b, const void *p, u32 n)
{
    u32 room = (n + 3) & ~3u;
    if (b->n + room > b->cap) b->p = realloc(b->p, b->cap = (b->n + room) * 2);
    memset(b->p + b->n + (n & ~3u), 0, room - (n & ~3u));
    memcpy(b->p + b->n, p, n);
    b->n += room;
}

static bool copy(Parser *s, Buffer *out)
{
    if (s->end - s->p < 4) return false;
    const u8 *at = s->p;
    u32 key = rd32(at), type = key >> 24 & 0x7F, n = key & 0xFFFFFF;
    s->p += 4;
    if (type == OBJECT) {
        if (n >= s->nseen) return false;
        u32 from = out ? out->n : 0, seen = s->nseen;
        const u8 *resume = s->p;
        s->p = s->seen[n];
        s->nseen = countof(s->seen);
        bool ok = copy(s, out);
        s->p = resume;
        s->nseen = seen;
        if (ok && out) {
            u32 v = (rd32(out->p + from) & ~END) | (key & END);
            memcpy(out->p + from, &v, 4);
        }
        return ok;
    }
    if (s->nseen < countof(s->seen)) s->seen[s->nseen++] = at;
    if (out) append(out, &key, 4);
    if (type == DICTIONARY || type == ARRAY || type == SET) {
        for (u32 i = type == DICTIONARY ? n * 2 : n; i; i--)
            if (!copy(s, out)) return false;
        return true;
    }
    u32 size = type == NUMBER ? 8 : type == SYMBOL || type == CHARS || type == DATA ? n : 0;
    if (((size + 3ull) & ~3ull) > (u64)(s->end - s->p)) return false;
    if (out && size) append(out, s->p, size);
    s->p += (size + 3) & ~3u;
    return true;
}

static bool expand(const u8 *p, u64 n, Buffer *out)
{
    Parser s = {.p = p + 4, .end = p + n};
    return n >= 8 && rd32(p) == SIGNATURE && copy(&s, out);
}

static u32 type_of(const u8 *v) { return rd32(v) >> 24 & 0x7F; }
static u32 count_of(const u8 *v) { return rd32(v) & 0xFFFFFF; }

static const u8 *after(const u8 *v)
{
    Parser s = {.p = v, .end = v + (1u << 30)};
    copy(&s, nullptr);
    return s.p;
}

static bool named(const u8 *v, const char *s)
{
    size_t n = strlen(s);
    return (type_of(v) == CHARS || type_of(v) == SYMBOL) && strnlen((const char *)v + 4, count_of(v)) == n && !memcmp(v + 4, s, n);
}

static const u8 *value_of(const u8 *dict, const char *name)
{
    const u8 *v = dict + 4;
    for (u32 i = count_of(dict); i; i--) {
        const u8 *x = after(v);
        if (named(v, name)) return x;
        v = after(x);
    }
    return nullptr;
}

static u64 number(const u8 *dict, const char *name, u64 missing)
{
    const u8 *v = value_of(dict, name);
    return !v ? missing : type_of(v) == NUMBER ? rd64(v + 4) : type_of(v) == FLAG ? count_of(v) : missing;
}

static void set_value(Surface *s, const u8 *key, const u8 *v)
{
    u32 nk = strnlen((const char *)key + 4, count_of(key)), nv = v ? (u32)(after(v) - v) : 0;
    for (Value **p = &s->values, *o; (o = *p); p = &o->next)
        if (o->key == nk && !memcmp(o->data + 4, key + 4, nk)) {
            *p = o->next;
            s->bytes -= o->size;
            kfree(o, sizeof *o + o->size);
            break;
        }
    if (!v) return;
    u32 size = 4 + ((nk + 4) & ~3u) + nv, word = SYMBOL << 24 | (nk + 1);
    Value *o = kalloc(sizeof *o + size);
    *o = (Value){s->values, size, nk};
    memcpy(o->data, &word, 4);
    memcpy(o->data + 4, key + 4, nk);
    memcpy(o->data + size - nv, v, nv);
    word = rd32(v) & ~END;
    memcpy(o->data + size - nv, &word, 4);
    s->values = o;
    s->bytes += size;
}

static Surface *surface_of(u32 id)
{
    Surface *s = K->surfaces;
    while (s && s->id != id) s = s->next;
    return s;
}

static void unref(Surface *s)
{
    if (--s->refs) return;
    Surface **p = &K->surfaces;
    while (*p != s) p = &(*p)->next;
    *p = s->next;
    for (Value *v; (v = s->values);) {
        s->values = v->next;
        kfree(v, sizeof *v + v->size);
    }
    memory_free(s->state);
    memory_free(s->pixels);
    kfree(s, sizeof *s);
}

static Mapping *mapping_of(const Client *c, u32 id, bool detached)
{
    Mapping *m = c->map;
    while (m && (m->s->id != id || m->detached != detached)) m = m->next;
    return m;
}

static void use(const Mapping *m, u32 kind, bool on)
{
    volatile long *v = (volatile long *)&((State *)m->state)->used[kind];
    if (on) _InterlockedIncrement(v);
    else _InterlockedDecrement(v);
}

static void unmap(Client *c, Mapping *m)
{
    Mapping **p = &c->map;
    while (*p != m) p = &(*p)->next;
    *p = m->next;
    bool here = c->task == task;
    if (!here) m->state = 0, map_memory(&m->state, STATE, 1, PROT_R | PROT_W, m->s->state, 0, false);
    for (u32 i = 0; i < 2 && m->state; i++)
        if (m->used[i]) use(m, i, false);
    if (m->state) vm_unmap(m->state, STATE);
    if (here) vm_unmap(m->base, m->s->pixels->size);
    unref(m->s);
    kfree(m, sizeof *m);
}

void surface_close(Port *p)
{
    Client *c = (Client *)p->object;
    while (c->map) unmap(c, c->map);
    kfree(c, sizeof *c);
}

void surface_unport(Port *p)
{
    Surface *s = (Surface *)p->object;
    s->port = nullptr;
    unref(s);
}

Port *surface_connect(void)
{
    Client *c = kalloc(sizeof *c);
    c->task = task;
    return port_new(PORT_SURFACES, (u64)c);
}

static u32 attach(Client *c, Surface *s, u8 *out)
{
    Mapping *m = mapping_of(c, s->id, false);
    if (m) {
        m->refs++;
    } else {
        m = kalloc(sizeof *m);
        *m = (Mapping){.next = c->map, .s = s, .refs = 1};
        if (map_memory(&m->state, STATE, 1, PROT_R | PROT_W, s->state, 0, false) || map_memory(&m->base, s->pixels->size, 1, PROT_R | PROT_W, s->pixels, 0, false)) {
            if (m->state) vm_unmap(m->state, STATE);
            kfree(m, sizeof *m);
            return EXHAUSTED;
        }
        s->refs++;
        c->map = m;
    }
    u64 at[3] = {m->base, m->state, m->state + PAGE};
    memcpy(out, s->info, INFO);
    memcpy(out, at, sizeof at);
    return 0;
}

static u32 create(Client *c, u32 parent, const u8 *in, u64 n, u8 *out)
{
    Buffer b = {};
    Surface *from = parent ? surface_of(parent) : nullptr;
    if (!expand(in, n, &b) || type_of(b.p) != DICTIONARY || (parent && !from)) {
        free(b.p);
        return BAD_ARGUMENT;
    }
    const u8 *d = b.p, *planes = value_of(d, "IOSurfacePlaneInfo");
    u32 count = planes && type_of(planes) == ARRAY ? count_of(planes) : 0;
    u64 width = number(d, "IOSurfaceWidth", 0), height = number(d, "IOSurfaceHeight", 0), address = number(d, "IOSurfaceAddress", 0);
    u32 bpe = (u32)number(d, "IOSurfaceBytesPerElement", count ? 1 : 4), ew = (u32)number(d, "IOSurfaceElementWidth", 1), eh = (u32)number(d, "IOSurfaceElementHeight", 1);
    u64 row = number(d, "IOSurfaceBytesPerRow", 0), offset = number(d, "IOSurfaceOffset", 0), end = offset;
    if (count > MOST_PLANES || !ew || !eh) {
        free(b.p);
        return BAD_ARGUMENT;
    }
    if (!row && !count) row = ((width + ew - 1) / ew * bpe + 63) & ~63ull;
    u8 info[INFO] = {};
    const u8 *v = planes ? planes + 4 : nullptr;
    for (u32 i = 0; i < count; i++, v = after(v)) {
        u64 w = number(v, "IOSurfacePlaneWidth", 0), h = number(v, "IOSurfacePlaneHeight", 0);
        u16 bytes = (u16)number(v, "IOSurfacePlaneBytesPerElement", 1);
        u8 pw = (u8)number(v, "IOSurfacePlaneElementWidth", 1), ph = (u8)number(v, "IOSurfacePlaneElementHeight", 1);
        u64 stride = number(v, "IOSurfacePlaneBytesPerRow", ((w + max(pw, 1) - 1) / max(pw, 1) * bytes + 63) & ~63ull);
        u64 at = number(v, "IOSurfacePlaneOffset", number(v, "IOSurfacePlaneBase", (end + 63) & ~63ull));
        u64 size = number(v, "IOSurfacePlaneSize", stride * ((h + max(ph, 1) - 1) / max(ph, 1)));
        u64 f[6] = {w, h, 0, at, stride, size};
        u8 *p = info + 0x88 + i * PLANE;
        memcpy(p, f, sizeof f);
        memcpy(p + 0x30, &bytes, 2);
        p[0x32] = pw, p[0x33] = ph;
        end = max(end, at + size);
    }
    u64 size = max(number(d, "IOSurfaceAllocSize", 0), count ? end : offset + row * ((height + eh - 1) / eh));
    Memory *pixels = nullptr;
    if (from) {
        pixels = kalloc(sizeof *pixels);
        *pixels = *from->pixels;
        if (size > pixels->size || !DuplicateHandle(server(), from->pixels->section, server(), &pixels->section, 0, FALSE, DUPLICATE_SAME_ACCESS)) kfree(pixels, sizeof *pixels), pixels = nullptr;
    } else if (size) {
        pixels = memory_new(address, size);
    }
    Memory *state = pixels ? memory_new(0, STATE) : nullptr;
    if (!state) {
        if (pixels) memory_free(pixels);
        free(b.p);
        return size ? EXHAUSTED : BAD_ARGUMENT;
    }
    Surface *s = kalloc(sizeof *s);
    *s = (Surface){.next = K->surfaces, .state = state, .pixels = pixels, .id = ++K->surface_id, .refs = 1};
    u64 f[6] = {address ? size : pixels->size, width, height, row, offset, number(d, "IOSurfacePixelFormat", 0)};
    u16 bytes = (u16)bpe;
    u32 cache = (u32)number(d, "IOSurfaceCacheMode", 0);
    u64 trace_id = s->id, protection = number(d, "IOSurfaceProtectionOptions", 0);
    memcpy(s->info, info, INFO);
    memcpy(s->info + 0x18, &s->id, 4);
    memcpy(s->info + 0x20, f, sizeof f);
    memcpy(s->info + 0x58, &count, 4);
    memcpy(s->info + 0x60, &bytes, 2);
    s->info[0x62] = (u8)ew, s->info[0x63] = (u8)eh;
    memcpy(s->info + 0x64, &cache, 4);
    s->info[0x6C] = (u8)number(d, "IOSurfaceSubsampling", 0);
    memcpy(s->info + 0x70, &parent, 4);
    memcpy(s->info + 0x78, &trace_id, 8);
    memcpy(s->info + 0x80, &protection, 8);
    const u8 *name = value_of(d, "IOSurfaceName");
    s->screen = name && named(name, "QuartzCore") && f[5] == 'BGRA' && strstr(task->path, "/WindowServer");
    K->surfaces = s;
    u8 key[24] = {18, 0, 0, SYMBOL};
    memcpy(key + 4, "CreationProperties", 18);
    set_value(s, key, d);
    free(b.p);
    u32 err = attach(c, s, out);
    if (!err) {
        State *t = (State *)c->map->state;
        t->registry = 0x100001000 + s->id;
        t->values = 1;
        t->bytes = s->bytes + 16;
    }
    unref(s);
    return err;
}

static u32 touch(const Mapping *m)
{
    State *t = (State *)m->state;
    t->values = (t->values | 1) + 2;
    t->bytes = m->s->bytes + 16;
    return t->values;
}

static u32 change(const Mapping *m, const u8 *in, u64 n, u32 *seed)
{
    Buffer b = {};
    bool ok = expand(in, n, &b) && type_of(b.p) == ARRAY && count_of(b.p);
    if (ok) {
        const u8 *v = b.p + 4;
        if (count_of(b.p) > 1) set_value(m->s, after(v), v);
        else if ((ok = type_of(v) == DICTIONARY)) {
            const u8 *k = v + 4;
            for (u32 i = count_of(v); i; i--) {
                const u8 *x = after(k);
                set_value(m->s, k, x);
                k = after(x);
            }
        }
        *seed = touch(m);
    }
    free(b.p);
    return ok ? 0 : BAD_ARGUMENT;
}

static u32 values(const Mapping *m, u32 skip, u8 *out, u64 *room)
{
    u32 n = 0, size = 20;
    for (Value *v = m->s->values; v; v = v->next)
        if (!skip || v->key != 18 || memcmp(v->data + 4, "CreationProperties", 18)) n++, size += v->size;
    if (size > *room) return FULL;
    u32 head[5] = {m->s->id, ((State *)m->state)->values, 0, SIGNATURE, END | DICTIONARY << 24 | n};
    memcpy(out, head, sizeof head);
    u8 *p = out + sizeof head;
    for (Value *v = m->s->values; v; v = v->next)
        if (!skip || v->key != 18 || memcmp(v->data + 4, "CreationProperties", 18)) {
            memcpy(p, v->data, v->size);
            if (!--n) p[((v->key + 4) & ~3u) + 7] |= 0x80;
            p += v->size;
        }
    *room = size;
    return 0;
}

static void bulk(State *t, const u8 *from, u32 mask)
{
    static const u8 field[][2] = {{0, 32}, {0x20, 16}, {0x30, 8}, {0x38, 1}, {0x39, 1}, {0x3A, 1}, {0x3B, 1}, {0x3C, 1}, {0x3D, 1}, {0x3E, 1}, {0x3F, 1},
        {0x40, 24}, {0x58, 4}, {0x5C, 8}, {0x64, 1}, {0x68, 8}, {0x70, 4}, {0x65, 1}, {0x66, 1}, {0x74, 12}, {0x80, 2}, {0x82, 2}};
    for (u32 i = 0; i < countof(field); i++)
        if (mask >> i & 1) {
            if (from) memcpy(t->bulk + field[i][0], from + field[i][0], field[i][1]);
            else memset(t->bulk + field[i][0], 0, field[i][1]);
        }
    t->values = (t->values | 1) + 2;
}

static u32 method(Client *c, u32 id, const u64 *scalar, u32 ns, const u8 *in, u64 n, u8 *out, u64 *room, u64 *result, u32 *nresult)
{
    u64 want = *room;
    *room = 0;
    u32 which = ns ? (u32)scalar[0] : n >= 4 ? rd32(in) : 0;
    Mapping *m = mapping_of(c, which, false);
    switch (id) {
    case 0: case 4: case 34: {
        if (want < INFO) return BAD_ARGUMENT;
        u32 err = NOT_FOUND;
        if (!id) {
            err = create(c, which, in, n, out);
        } else if (id == 4) {
            Surface *s = surface_of(which);
            if (s) err = attach(c, s, out);
        } else {
            Entry *e = entry_of(task, which);
            if (!e || e->port->kind != PORT_SURFACE || !e->port->object) return BAD_ARGUMENT;
            Surface *s = (Surface *)e->port->object;
            if (mapping_of(c, s->id, false)) memcpy(out, s->info, INFO), memset(out, 0xFF, 8), err = 0;
            else err = attach(c, s, out);
        }
        *room = err ? 0 : INFO;
        return err;
    }
    case 9:
        if (!m || n < 12) return BAD_ARGUMENT;
        *room = 4;
        return change(m, in + 12, n - 12, (u32 *)out);
    case 10: {
        if (!m || n < 12) return BAD_ARGUMENT;
        u64 size = want;
        u32 err = values(m, rd32(in + 8), out, &size);
        if (!err) *room = size;
        return err;
    }
    case 11: {
        if (!m || n < 13) return BAD_ARGUMENT;
        u32 nk = (u32)strnlen((const char *)in + 12, n - 12), word = SYMBOL << 24 | nk;
        u8 *key = calloc(1, nk + 8);
        memcpy(key, &word, 4);
        memcpy(key + 4, in + 12, nk);
        if (nk) {
            set_value(m->s, key, nullptr);
        } else {
            Value **p = &m->s->values, *v;
            while ((v = *p))
                if (v->key == 18 && !memcmp(v->data + 4, "CreationProperties", 18)) p = &v->next;
                else *p = v->next, m->s->bytes -= v->size, kfree(v, sizeof *v + v->size);
        }
        free(key);
        u32 seed = touch(m);
        memcpy(out, &seed, 4);
        *room = 4;
        return 0;
    }
    case 13: {
        struct { u32 offset, row; u64 max[3]; u16 flags, version; u32 pad; } limits = {63, 63, {1u << 30, 16384, 16384}, 0, 1};
        if (want < sizeof limits) return BAD_ARGUMENT;
        memcpy(out, &limits, sizeof limits);
        *room = sizeof limits;
        return 0;
    }
    case 27:
        if (n != 0xA0 || !(m = mapping_of(c, rd32(in + 0x98), false))) return BAD_ARGUMENT;
        bulk((State *)m->state, in, rd32(in + 0x90));
        return 0;
    case 35: {
        if (!m) return BAD_ARGUMENT;
        Surface *s = m->s;
        if (!s->port) s->port = port_new(PORT_SURFACE, (u64)s), s->refs++;
        result[0] = give_right(task, s->port, RIGHT_SEND);
        *nresult = 1;
        return 0;
    }
    case 20: case 44: *nresult = 1; return 0;
    case 21: case 24: case 43: case 45: case 47: return 0;
    }
    tracef("[%u] IOSurface method %u scalars %u %llx %llx %llx input %llu output %llu\n", task->pid, id, ns, scalar[0], scalar[1], scalar[2], n, want);
    return UNSUPPORTED;
}

u32 surface_call(Call *c, Port *p)
{
    u64 scalar[16] = {}, result[16] = {};
    u32 id = arg32(c, 0), ns = arg32(c, 4), at = 8 + ns * 8, n = arg32(c, at), nresult = 0;
    if (ns > 16 || n > 4096 || c->end - c->in < (i64)(at + 4 + ((n + 3) & ~3u) + 40)) return BAD_ARGUMENT;
    memcpy(scalar, c->in + 8, ns * 8);
    const u8 *in = c->in + at + 4;
    at += 4 + ((n + 3) & ~3u);
    u64 far_in = arg64(c, at), size = arg64(c, at + 8), far_out = arg64(c, at + 24), room = arg64(c, at + 32);
    u32 room_in = arg32(c, at + 16);
    if (room_in > 4096) return BAD_ARGUMENT;
    u8 *out = far_out ? (u8 *)far_out : c->out + 4;
    u64 got = far_out ? room : room_in;
    u32 err = method((Client *)p->object, id, scalar, ns, far_in ? (const u8 *)far_in : in, far_in ? size : n, out, &got, result, &nresult);
    if (err) return err;
    put32(c, far_out ? 0 : (u32)got);
    if (!far_out) c->out += (got + 3) & ~3u;
    put32(c, nresult);
    put(c, result, nresult * 8);
    put64(c, far_out ? got : 0);
    return 0;
}

static void present(Display display, const Surface *s, u32 left, u32 top, u32 right, u32 bottom)
{
    u32 *d = K->display[display].dirty;
    bool fresh = d[2] <= d[0];
    d[0] = fresh ? left : min(d[0], left);
    d[1] = fresh ? top : min(d[1], top);
    d[2] = fresh ? right : max(d[2], right);
    d[3] = fresh ? bottom : max(d[3], bottom);
    K->display[display].shown = s->id;
    SetEvent(frame_event(display));
}

u32 iokit_trap(const u64 *a)
{
    Entry *e = entry_of(task, (u32)a[0]);
    if (!e || e->port->kind != PORT_SURFACES || !e->port->object) return BAD_ARGUMENT;
    Client *c = (Client *)e->port->object;
    u32 id = (u32)a[2];
    Mapping *m = a[1] == 5 ? mapping_of(c, id, true) : nullptr;
    if (!m) m = mapping_of(c, id, false);
    if (!m) return NOT_FOUND;
    State *t = (State *)m->state;
    switch (a[1]) {
    case 0: case 1:
        if (a[3] > 1) return BAD_ARGUMENT;
        if (m->used[a[3]] == a[1]) m->used[a[3]] = !a[1], use(m, (u32)a[3], !a[1]);
        return 0;
    case 2: case 3:
        if (a[1] == 3 && !(a[3] & 1)) _InterlockedIncrement((volatile long *)&t->seed);
        if (a[4]) *(u32 *)a[4] = t->seed;
        if (a[1] == 3 && m->s->screen) present(DESKTOP, m->s, 0, 0, (u32)rd64(m->s->info + 0x28), (u32)rd64(m->s->info + 0x30));
        return 0;
    case 4: m->detached = true; return 0;
    case 5:
        if (!--m->refs) unmap(c, m);
        return 0;
    case 9: bulk(t, nullptr, (u32)a[3]); return 0;
    }
    tracef("[%u] IOSurface trap %llu %llx %llx %llx\n", task->pid, a[1], a[2], a[3], a[4]);
    return UNSUPPORTED;
}

void surface_present(const Msg *m)
{
    u32 w[26];
    if (m->size < 24 + sizeof w) return;
    memcpy(w, m->body, sizeof w);
    const Surface *s = (const Surface *)m->desc[0].port->object;
    if (w[5] == 0xE0FACE01 && s) present(PHONE, s, w[22], w[23], w[22] + w[24], w[23] + w[25]);
}

bool surface_shown(Display d, Shown *out)
{
    static struct {
        u32 id;
        const u8 *at;
    } views[16], *v;
    lock();
    const Surface *s = K->display[d].shown ? surface_of(K->display[d].shown) : nullptr;
    HANDLE h;
    if (s && (v = &views[s->id % countof(views)])->id != s->id) {
        if (v->at) UnmapViewOfFile(v->at);
        *v = (typeof(*v)){};
        if (DuplicateHandle(server(), s->pixels->section, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            v->at = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(h);
        }
        if (v->at) v->id = s->id;
    }
    bool ok = s && v->at;
    if (ok) {
        u32 *dirty = K->display[d].dirty;
        u64 f[5];
        memcpy(f, s->info + 0x20, sizeof f);
        *out = (Shown){(u32)f[1], (u32)f[2], (u32)f[3], dirty[0], dirty[1], dirty[2], dirty[3], v->at + s->pixels->off + f[4]};
        memset(dirty, 0, sizeof K->display[d].dirty);
    }
    unlock();
    return ok;
}
