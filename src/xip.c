#include "base.h"

enum { LIVE_CHUNKS = 96 };

typedef struct {
    const u8 *src;
    u64 packed, size, off;
    volatile LONG refs;
    HANDLE ready;
} Chunk;

typedef struct {
    HostRoot *root;
    u8 *base;
    Chunk *chunk;
    u32 count;
    u64 total;
    HANDLE slots, idle;
    volatile LONG pending, failed;
} Xip;

typedef struct {
    Xip *x;
    const char *name;
    u32 nlen, mode;
    const u8 *data;
    u64 size;
    u32 first, last;
} FileJob;

static void chunk_release(Xip *x, u32 i)
{
    Chunk *c = &x->chunk[i];
    if (InterlockedDecrement(&c->refs)) return;
    VirtualFree(x->base + c->off, c->size, MEM_DECOMMIT);
    ReleaseSemaphore(x->slots, 1, nullptr);
}

typedef struct {
    Xip *x;
    u32 i;
} DecodeJob;

static void CALLBACK decode_job(PTP_CALLBACK_INSTANCE, void *arg)
{
    DecodeJob j = *(DecodeJob *)arg;
    free(arg);
    Chunk *c = &j.x->chunk[j.i];
    u8 *dst = j.x->base + c->off;
    if (c->packed == c->size) memcpy(dst, c->src, c->size);
    else if (xz_decode(c->src, c->packed, dst, c->size) != c->size) die("archive chunk %u is corrupt", j.i);
    SetEvent(c->ready);
}

static void CALLBACK file_job(PTP_CALLBACK_INSTANCE, void *arg)
{
    FileJob *j = arg;
    Xip *x = j->x;
    HANDLE h = host_create(x->root, j->name, j->nlen, j->mode, j->size);
    if (!h || !host_write(h, j->data, j->size, 0)) InterlockedIncrement(&x->failed);
    if (h) NtClose(h);
    for (u32 i = j->first; i <= j->last; i++) chunk_release(x, i);
    free(j);
    if (!InterlockedDecrement(&x->pending)) SetEvent(x->idle);
}

static DWORD WINAPI feeder(void *arg)
{
    Xip *x = arg;
    for (u32 i = 0; i < x->count; i++) {
        WaitForSingleObject(x->slots, INFINITE);
        Chunk *c = &x->chunk[i];
        if (!VirtualAlloc(x->base + c->off, c->size, MEM_COMMIT, PAGE_READWRITE)) die("out of memory");
        DecodeJob *j = malloc(sizeof *j);
        *j = (DecodeJob){x, i};
        TrySubmitThreadpoolCallback(decode_job, j, nullptr);
    }
    return 0;
}

static u64 octal(const u8 *p, u32 n)
{
    u64 v = 0;
    for (u32 i = 0; i < n; i++) v = v << 3 | (p[i] - '0');
    return v;
}

static View xar_member(View v, const char *name)
{
    if (v.size < 28 || memcmp(v.data, "xar!", 4)) die("not a xar archive");
    u64 hdr = be16(v.data + 4), packed = be64(v.data + 8), size = be64(v.data + 16);
    char *toc = malloc(size + 1);
    if (inflate_zlib(v.data + hdr, packed, (u8 *)toc, size) != size) die("bad xar index");
    toc[size] = 0;
    char key[128];
    snprintf(key, sizeof key, "<name>%s</name>", name);
    char *n = strstr(toc, key);
    if (!n) die("archive has no %s", name);
    char *start = n;
    while (start > toc && strncmp(start, "<file", 5)) start--;
    char *end = strstr(n, "</file>"), *data = strstr(start, "<data>");
    if (!data || data > end) die("archive member %s has no data", name);
    u64 off = strtoull(strstr(data, "<offset>") + 8, nullptr, 10);
    u64 len = strtoull(strstr(data, "<length>") + 8, nullptr, 10);
    free(toc);
    if (hdr + packed + off + len > v.size) die("archive is truncated");
    return (View){v.data + hdr + packed + off, len};
}

typedef struct {
    Xip *x;
    u32 ready, done;
} Cursor;

static void need(Cursor *c, u64 end)
{
    Xip *x = c->x;
    if (end > x->total) die("payload is truncated");
    while (!c->ready || x->chunk[c->ready - 1].off + x->chunk[c->ready - 1].size < end)
        WaitForSingleObject(x->chunk[c->ready++].ready, INFINITE);
}

static void passed(Cursor *c, u64 off)
{
    Xip *x = c->x;
    while (c->done < c->ready && x->chunk[c->done].off + x->chunk[c->done].size <= off) chunk_release(x, c->done++);
}

static u32 chunk_at(Xip *x, u32 hint, u64 off)
{
    while (x->chunk[hint].off + x->chunk[hint].size <= off) hint++;
    return hint;
}

typedef struct {
    u64 id;
    char *name;
} Linked;

static Linked *linked(Linked *table, u64 id)
{
    u64 i = id * 0x9E3779B97F4A7C15 >> 44;
    while (table[i].name && table[i].id != id) i = (i + 1) & 0xFFFFF;
    return &table[i];
}

void unxip(const wchar_t *archive, const wchar_t *out)
{
    View p = xar_member(map_file(archive), "Content");
    if (p.size < 12 || memcmp(p.data, "pbzx", 4)) die("payload is not pbzx");
    Xip x = {host_root(out)};
    u32 cap = 0;
    for (u64 at = 12; at + 16 <= p.size;) {
        if (x.count == cap) x.chunk = realloc(x.chunk, (cap = cap ? cap * 2 : 1024) * sizeof *x.chunk);
        u64 size = be64(p.data + at), packed = be64(p.data + at + 8);
        if (at + 16 + packed > p.size) die("payload is truncated");
        x.chunk[x.count++] = (Chunk){p.data + at + 16, packed, size, x.total, 1, CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        x.total += size;
        at += 16 + packed;
    }
    x.base = VirtualAlloc(nullptr, x.total, MEM_RESERVE, PAGE_READWRITE);
    x.slots = CreateSemaphoreW(nullptr, LIVE_CHUNKS, LIVE_CHUNKS * 2, nullptr);
    x.idle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    x.pending = 1;
    if (!x.base) die("cannot reserve %llu bytes", x.total);
    CloseHandle(CreateThread(nullptr, 0, feeder, &x, 0, nullptr));

    Cursor c = {&x};
    Linked *seen = calloc(1 << 20, sizeof *seen);
    struct {
        char *name, *target;
    } *links = nullptr;
    u32 nlinks = 0, link_cap = 0;
    u64 at = 0, files = 0, bytes = 0, tick = GetTickCount64();
    for (;;) {
        need(&c, at + 76);
        const u8 *h = x.base + at;
        if (memcmp(h, "070707", 6)) die("bad cpio header at %llu", at);
        u32 mode = (u32)octal(h + 18, 6), nlen = (u32)octal(h + 59, 6);
        u64 size = octal(h + 65, 11), body = at + 76 + nlen;
        need(&c, body + size);
        const char *name = (const char *)h + 76;
        if (!strcmp(name, "TRAILER!!!")) break;
        switch (mode & S_FMT) {
        case S_DIR:
            if (!host_mkdir(x.root, name, nlen - 1, mode)) x.failed++;
            break;
        case S_LNK:
            if (!host_symlink(x.root, name, nlen - 1, (const char *)x.base + body, size)) InterlockedIncrement(&x.failed);
            break;
        case S_REG: {
            if (octal(h + 36, 6) > 1) {
                u64 id = octal(h + 6, 12);
                Linked *l = linked(seen, id);
                if (l->name) {
                    if (nlinks == link_cap) links = realloc(links, (link_cap = link_cap ? link_cap * 2 : 1024) * sizeof *links);
                    links[nlinks].name = _strdup(name);
                    links[nlinks++].target = l->name;
                    break;
                }
                *l = (Linked){id, _strdup(name)};
            }
            FileJob *j = malloc(sizeof *j);
            u32 first = chunk_at(&x, c.done, at), last = chunk_at(&x, first, body + size - 1);
            *j = (FileJob){&x, name, nlen - 1, mode, x.base + body, size, first, last};
            for (u32 i = first; i <= last; i++) InterlockedIncrement(&x.chunk[i].refs);
            InterlockedIncrement(&x.pending);
            TrySubmitThreadpoolCallback(file_job, j, nullptr);
            break;
        }
        }
        files++;
        bytes += size;
        at = body + size;
        passed(&c, at);
        if (GetTickCount64() - tick > 5000) {
            tick = GetTickCount64();
            printf("%llu%% %llu files\n", at * 100 / x.total, files);
            fflush(stdout);
        }
    }
    if (InterlockedDecrement(&x.pending)) WaitForSingleObject(x.idle, INFINITE);
    for (u32 i = 0; i < nlinks; i++)
        if (!host_link(x.root, links[i].name, links[i].target)) x.failed++;
    printf("%llu entries, %u links, %llu MB, %ld failed\n", files, nlinks, bytes >> 20, x.failed);
    if (x.failed) exit(1);
}
