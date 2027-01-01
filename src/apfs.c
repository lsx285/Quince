#include "base.h"

typedef struct { u64 oid, xid, paddr; } Omap;
typedef struct { u64 id, priv, size; u32 mode, flags; } Inode;
typedef struct { u64 parent, id; const char *name; u32 len, type; } Drec;
typedef struct { u64 id, at, len, block; } Extent;
typedef struct { u64 id; const u8 *name, *val; u32 nlen, flags, vlen; } Xattr;

#define VEC(T) struct { T *v; u32 n, cap; }
#define push(a) (((a).n == (a).cap ? ((a).cap = (a).cap ? (a).cap * 2 : 4096, (a).v = realloc((a).v, (a).cap * sizeof *(a).v)) : 0), &(a).v[(a).n++])

typedef struct {
    const u8 *img;
    u64 blocks, bsize, xid;
    bool hashed;
    VEC(Omap) omap;
    VEC(Inode) inode;
    VEC(Drec) drec;
    VEC(Extent) ext;
    VEC(Xattr) xattr;
    HostRoot *root;
    HANDLE idle;
    volatile LONG pending, failed;
    volatile LONG types[32];
    u64 entries;
} Fs;

typedef void Leaf(Fs *fs, const u8 *k, u32 kn, const u8 *v, u32 vn);

enum { OBJ_PHYSICAL = 0x40000000 };

static const u8 *block(Fs *fs, u64 n)
{
    if (n >= fs->blocks) die("apfs: block %llu is out of range", n);
    return fs->img + n * fs->bsize;
}

static u64 resolve(Fs *fs, u64 oid)
{
    u32 lo = 0, hi = fs->omap.n;
    while (lo < hi) {
        u32 m = (lo + hi) / 2;
        if (fs->omap.v[m].oid <= oid) lo = m + 1;
        else hi = m;
    }
    if (!lo || fs->omap.v[lo - 1].oid != oid) die("apfs: object %llu is not mapped", oid);
    return fs->omap.v[lo - 1].paddr;
}

static void walk(Fs *fs, u64 root, u64 oid, bool physical, u32 ksize, u32 vsize, Leaf *leaf)
{
    const u8 *b = block(fs, physical ? oid : resolve(fs, oid));
    u32 flags = rd16(b + 32), n = rd32(b + 36);
    const u8 *toc = b + 56 + rd16(b + 40), *keys = toc + rd16(b + 42), *vals = b + fs->bsize - (flags & 1 ? 40 : 0);
    for (u32 i = 0; i < n; i++) {
        bool fixed = flags & 4;
        const u8 *t = toc + i * (fixed ? 4 : 8);
        const u8 *k = keys + rd16(t), *v = vals - rd16(t + (fixed ? 2 : 4));
        if (k >= b + fs->bsize || v < b || v > b + fs->bsize) die("apfs: corrupt node");
        if (flags & 2) leaf(fs, k, fixed ? ksize : rd16(t + 2), v, fixed ? vsize : rd16(t + 6));
        else walk(fs, root, rd64(v) + (flags & 8 ? root : 0), physical, ksize, vsize, leaf);
    }
}

static void omap_leaf(Fs *fs, const u8 *k, u32, const u8 *v, u32)
{
    if (rd64(k + 8) <= fs->xid && !(rd32(v) & 1)) *push(fs->omap) = (Omap){rd64(k), rd64(k + 8), rd64(v + 8)};
}

static void fext_leaf(Fs *fs, const u8 *k, u32, const u8 *v, u32)
{
    *push(fs->ext) = (Extent){rd64(k), rd64(k + 8), rd64(v) & 0xFFFFFFFFFFFFFF, rd64(v + 8)};
}

static void fs_leaf(Fs *fs, const u8 *k, u32, const u8 *v, u32 vn)
{
    u64 id = rd64(k) & 0x0FFFFFFFFFFFFFFF;
    switch (rd64(k) >> 60) {
    case 3: {
        Inode ino = {id, rd64(v + 8), 0, rd16(v + 80), rd32(v + 68)};
        if (vn > 96) {
            u32 n = rd16(v + 92);
            const u8 *f = v + 96, *d = f + n * 4;
            for (u32 i = 0; i < n; i++, f += 4) {
                if (f[0] == 8) ino.size = rd64(d);
                d += (rd16(f + 2) + 7) & ~7;
            }
        }
        *push(fs->inode) = ino;
        break;
    }
    case 4:
        *push(fs->xattr) = (Xattr){id, k + 10, v + 4, rd16(k + 8), rd16(v), rd16(v + 2)};
        break;
    case 8:
        *push(fs->ext) = (Extent){id, rd64(k + 8), rd64(v) & 0xFFFFFFFFFFFFFF, rd64(v + 8)};
        break;
    case 9:
        *push(fs->drec) = (Drec){id, rd64(v), (const char *)k + (fs->hashed ? 12 : 10), (fs->hashed ? rd32(k + 8) & 1023 : rd16(k + 8)) - 1, rd16(v + 16) & 15};
        break;
    }
}

#define FIND(name, T, vec, field)                                   \
    static u32 name(Fs *fs, u64 key)                                \
    {                                                               \
        u32 lo = 0, hi = fs->vec.n;                                 \
        while (lo < hi) {                                           \
            u32 m = (lo + hi) / 2;                                  \
            if (fs->vec.v[m].field < key) lo = m + 1;               \
            else hi = m;                                            \
        }                                                           \
        return lo;                                                  \
    }
FIND(find_inode, Inode, inode, id)
FIND(find_drec, Drec, drec, parent)
FIND(find_ext, Extent, ext, id)
FIND(find_xattr, Xattr, xattr, id)

static const Xattr *xattr(Fs *fs, u64 id, const char *name)
{
    size_t n = strlen(name) + 1;
    for (u32 i = find_xattr(fs, id); i < fs->xattr.n && fs->xattr.v[i].id == id; i++)
        if (fs->xattr.v[i].nlen == n && !memcmp(fs->xattr.v[i].name, name, n)) return &fs->xattr.v[i];
    return nullptr;
}

static u8 *read_stream(Fs *fs, u64 id, u64 size)
{
    u8 *buf = calloc(1, size + 64);
    for (u32 i = find_ext(fs, id); i < fs->ext.n && fs->ext.v[i].id == id; i++) {
        Extent e = fs->ext.v[i];
        if (e.block && e.at < size) memcpy(buf + e.at, block(fs, e.block), min(e.len, size - e.at));
    }
    return buf;
}

static size_t decomp(u32 type, const u8 *s, size_t n, u8 *d, size_t cap)
{
    if (!n) return 0;
    switch (type) {
    case 3: case 4:
        if ((*s & 15) == 15) break;
        return inflate_zlib(s, n, d, cap);
    case 7: case 8:
        if (*s == 6) break;
        return lzvn_decode(s, n, d, cap);
    case 11: case 12:
        if (*s != 'b') break;
        return lzfse_decode(s, n, d, cap);
    case 13: case 14:
        if (*s != 'Z') break;
        return lzbitmap_decode(s, n, d, cap);
    case 9: case 10:
        break;
    default:
        return 0;
    }
    n = min(n - 1, cap);
    memcpy(d, s + 1, n);
    return n;
}

static bool write_compressed(Fs *fs, HANDLE h, const Xattr *x, u64 id)
{
    u8 *own = nullptr, *fork = nullptr;
    const u8 *v = x->val;
    u64 vn = x->vlen;
    if (x->flags & 1) {
        vn = rd64(x->val + 8);
        v = own = read_stream(fs, rd64(x->val), vn);
    }
    u32 type = rd32(v + 4);
    u64 size = rd64(v + 8);
    InterlockedIncrement(&fs->types[type & 31]);
    u8 *out = malloc(size + 64);
    bool ok = true;
    if (!size) {
    } else if (type == 1) {
        ok = vn - 16 >= size && host_write(h, v + 16, size, 0);
    } else if (type & 1) {
        ok = decomp(type, v + 16, vn - 16, out, size) == size && host_write(h, out, size, 0);
    } else {
        const Xattr *r = xattr(fs, id, "com.apple.ResourceFork");
        u64 rn = r && r->flags & 1 ? rd64(r->val + 8) : r ? r->vlen : 0;
        const u8 *f = r && r->flags & 1 ? (fork = read_stream(fs, rd64(r->val), rn)) : r ? r->val : nullptr;
        u32 count = (u32)((size + 65535) >> 16);
        ok = f && rn > 8;
        const u8 *base = ok && type == 4 ? f + be32(f) + 4 : f;
        for (u32 i = 0; ok && i < count; i++) {
            u32 a = type == 4 ? rd32(base + 4 + i * 8) : rd32(base + i * 4);
            u32 n = type == 4 ? rd32(base + 8 + i * 8) : rd32(base + i * 4 + 4) - a;
            u64 at = (u64)i << 16, want = min(size - at, 65536);
            ok = base + a + n <= f + rn && decomp(type, base + a, n, out + at, want) == want;
        }
        ok = ok && host_write(h, out, size, 0);
    }
    free(out);
    free(own);
    free(fork);
    return ok;
}

typedef struct {
    Fs *fs;
    const Inode *ino;
    u32 len;
    char path[];
} Job;

static void CALLBACK job(PTP_CALLBACK_INSTANCE, void *arg)
{
    Job *j = arg;
    Fs *fs = j->fs;
    const Inode *ino = j->ino;
    const Xattr *x = ino->flags & 0x20 ? xattr(fs, ino->id, "com.apple.decmpfs") : nullptr;
    HANDLE h = host_create(fs->root, j->path, j->len, ino->mode, x ? 0 : ino->size);
    bool ok = h;
    if (ok && x) {
        ok = write_compressed(fs, h, x, ino->id);
    } else if (ok) {
        for (u32 i = find_ext(fs, ino->priv); ok && i < fs->ext.n && fs->ext.v[i].id == ino->priv; i++) {
            Extent e = fs->ext.v[i];
            if (e.at < ino->size && e.block) ok = host_write(h, block(fs, e.block), min(e.len, ino->size - e.at), e.at);
        }
        LARGE_INTEGER end = {.QuadPart = (i64)ino->size};
        ok = ok && SetFilePointerEx(h, end, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    }
    if (h) NtClose(h);
    if (!ok && InterlockedIncrement(&fs->failed) <= 20) fprintf(stderr, "failed: %.*s (compression %u, flags %x, size %llu, xattr %u/%x)\n", (int)j->len, j->path, x && x->flags & 2 ? rd32(x->val + 4) : 0, ino->flags, ino->size, x ? x->vlen : 0, x ? x->flags : 0);
    free(j);
    if (!InterlockedDecrement(&fs->pending)) SetEvent(fs->idle);
}

static void extract_dir(Fs *fs, u64 id, char *path, u32 len)
{
    for (u32 i = find_drec(fs, id); i < fs->drec.n && fs->drec.v[i].parent == id; i++) {
        const Drec *d = &fs->drec.v[i];
        u32 k = find_inode(fs, d->id);
        if (k == fs->inode.n || fs->inode.v[k].id != d->id) die("apfs: missing inode %llu", d->id);
        const Inode *ino = &fs->inode.v[k];
        if (len + d->len + 1 > 4000) die("apfs: path is too long");
        u32 n = len;
        if (n) path[n++] = '/';
        memcpy(path + n, d->name, d->len);
        n += d->len;
        fs->entries++;
        if (d->type == 4) {
            if (!host_mkdir(fs->root, path, n, ino->mode)) InterlockedIncrement(&fs->failed);
            extract_dir(fs, d->id, path, n);
        } else if (d->type == 10) {
            const Xattr *x = xattr(fs, d->id, "com.apple.fs.symlink");
            if (!x || !host_symlink(fs->root, path, n, (const char *)x->val, strnlen((const char *)x->val, x->vlen))) InterlockedIncrement(&fs->failed);
        } else if (d->type == 8) {
            Job *j = malloc(sizeof *j + n);
            *j = (Job){fs, ino, n};
            memcpy(j->path, path, n);
            InterlockedIncrement(&fs->pending);
            TrySubmitThreadpoolCallback(job, j, nullptr);
        }
    }
}

static View container(View v)
{
    static const u8 apfs[16] = {0xEF, 0x57, 0x34, 0x7C, 0, 0, 0xAA, 0x11, 0xAA, 0x11, 0, 0x30, 0x65, 0x43, 0xEC, 0xAC};
    if (v.size > 4096 && !memcmp(v.data + 32, "NXSB", 4)) return v;
    for (u32 sec = 512; v.size > 65536 && sec <= 4096; sec *= 8) {
        const u8 *g = v.data + sec;
        if (memcmp(g, "EFI PART", 8)) continue;
        const u8 *e = v.data + rd64(g + 72) * sec;
        for (u32 i = 0; i < rd32(g + 80) && e + 128 <= v.data + v.size; i++, e += rd32(g + 84)) {
            u64 at = rd64(e + 32) * sec, size = (rd64(e + 40) + 1) * sec - at;
            if (!memcmp(e, apfs, 16) && at + size <= v.size) return (View){v.data + at, size};
        }
    }
    die("no APFS container found");
}

void apfs_extract(const wchar_t *image, const wchar_t *out)
{
    View v = container(map_file(image));
    Fs *fs = calloc(1, sizeof *fs);
    const u8 *nx = v.data;
    fs->img = v.data;
    fs->bsize = rd32(nx + 36);
    fs->blocks = v.size / fs->bsize;
    u64 base = rd64(nx + 112), best = rd64(nx + 16);
    u32 n = rd32(nx + 104);
    if (base >> 63) die("apfs: fragmented checkpoints");
    for (u32 i = 0; i < n; i++) {
        const u8 *b = block(fs, base + i);
        if (!memcmp(b + 32, "NXSB", 4) && rd64(b + 16) > best) {
            best = rd64(b + 16);
            nx = b;
        }
    }
    fs->xid = best;
    walk(fs, 0, rd64(block(fs, rd64(nx + 160)) + 48), true, 16, 16, omap_leaf);
    u64 vols[100];
    u32 nv = 0;
    for (u32 i = 0; i < min(rd32(nx + 180), 100u); i++) if (rd64(nx + 184 + i * 8)) vols[nv++] = resolve(fs, rd64(nx + 184 + i * 8));
    for (u32 i = 0; i < nv; i++) printf("volume %u: %s\n", i, (const char *)block(fs, vols[i]) + 704);
    if (!nv) die("apfs: no volumes");
    const u8 *ap = block(fs, vols[0]);
    fs->hashed = rd64(ap + 56) & 9;
    fs->omap.n = 0;
    walk(fs, 0, rd64(block(fs, rd64(ap + 128)) + 48), true, 16, 16, omap_leaf);
    walk(fs, rd64(ap + 136), rd64(ap + 136), rd32(ap + 116) & OBJ_PHYSICAL, 0, 0, fs_leaf);
    if (rd64(ap + 56) & 0x20) walk(fs, rd64(ap + 1032), rd64(ap + 1032), rd32(ap + 1040) & OBJ_PHYSICAL, 16, 16, fext_leaf);
    printf("%u inodes, %u names, %u extents, %u attributes\n", fs->inode.n, fs->drec.n, fs->ext.n, fs->xattr.n);
    fflush(stdout);
    fs->root = host_root(out);
    fs->idle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    fs->pending = 1;
    char path[4096];
    extract_dir(fs, 2, path, 0);
    if (InterlockedDecrement(&fs->pending)) WaitForSingleObject(fs->idle, INFINITE);
    for (u32 i = 0; i < 32; i++) if (fs->types[i]) printf("compression type %u: %ld files\n", i, fs->types[i]);
    printf("%llu entries, %ld failed\n", fs->entries, fs->failed);
    if (fs->failed) exit(1);
}
