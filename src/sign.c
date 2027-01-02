#include "file.h"
#include <bcrypt.h>

enum { ARM64 = 0x100000C, CODE_SIGNATURE = 0x1D, FAT = 0xCAFEBABE, SUPER = 0xFADE0CC0, DIRECTORY = 0, ENTITLEMENTS = 5, DER = 7, MORE_DIRECTORIES = 0x1000, TEAM_VERSION = 0x20200 };
enum { STATUS = 0, CDHASH = 5, SLICE = 6, GET_XML = 7, GET_ALL = 10, GET_ID = 11, GET_TEAM = 14, GET_DER = 16, CATEGORY = 17 };

typedef struct {
    const u8 *at;
    u32 size;
} Blob;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static Blob slice(const u8 *p, u64 size)
{
    if (size < 4096) return (Blob){};
    if (be32(p) != FAT) return (Blob){p, (u32)size};
    u32 n = min(be32(p + 4), 16u), i = 0;
    while (i < n && be32(p + 8 + i * 20) != ARM64) i++;
    if (i == n) return (Blob){};
    u32 off = be32(p + 16 + i * 20), len = be32(p + 20 + i * 20);
    return (u64)off + len > size || len < 4096 ? (Blob){} : (Blob){p + off, len};
}

static Blob super_blob(Blob file)
{
    const u8 *p = file.at;
    u32 size = file.size;
    if (!p) return (Blob){};
    const u8 *c = p + 32, *end = c + min(rd32(p + 20), size - 32);
    for (u32 n = rd32(p + 16); n && c + 16 <= end && rd32(c + 4) >= 8; n--, c += rd32(c + 4)) {
        if (rd32(c) != CODE_SIGNATURE) continue;
        u32 off = rd32(c + 8), len = rd32(c + 12);
        if ((u64)off + len > size || len < 12 || be32(p + off) != SUPER || be32(p + off + 4) > len) return (Blob){};
        return (Blob){p + off, be32(p + off + 4)};
    }
    return (Blob){};
}

static Blob sub_blob(Blob s, u32 type)
{
    for (u32 i = 0; s.at && i < be32(s.at + 8) && 20 + i * 8 <= s.size; i++) {
        u32 off = be32(s.at + 16 + i * 8);
        if (be32(s.at + 12 + i * 8) != type || off + 8 > s.size || off + be32(s.at + off + 4) > s.size) continue;
        return (Blob){s.at + off, be32(s.at + off + 4)};
    }
    return (Blob){};
}

static const struct {
    BCRYPT_ALG_HANDLE alg;
    u32 size, rank;
} HASHES[] = {{}, {BCRYPT_SHA1_ALG_HANDLE, 20, 1}, {BCRYPT_SHA256_ALG_HANDLE, 32, 3}, {BCRYPT_SHA256_ALG_HANDLE, 32, 2}, {BCRYPT_SHA384_ALG_HANDLE, 48, 4}};

static Blob directory(Blob s)
{
    Blob best = {};
    for (u32 i = 0; i < 6; i++) {
        Blob d = sub_blob(s, i ? MORE_DIRECTORIES + i - 1 : DIRECTORY);
        if (d.size > 52 && d.at[37] < countof(HASHES) && (!best.at || HASHES[d.at[37]].rank > HASHES[best.at[37]].rank)) best = d;
    }
    return best;
}

static Ret put_blob(u8 *out, u64 cap, Blob b)
{
    u8 head[8] = {};
    if (cap < 8) return fail(ERANGE);
    if (b.at && b.size <= cap) return memcpy(out, b.at, b.size), ok(0);
    if (b.at) *(u32 *)(head + 4) = _byteswap_ulong(b.size);
    memcpy(out, head, 8);
    return b.at ? fail(ERANGE) : ok(0);
}

static Ret put_text(u8 *out, u64 cap, Blob d, u32 off)
{
    if (!off || off >= d.size) return fail(ENOENT);
    u32 n = (u32)strnlen((const char *)d.at + off, d.size - off) + 1;
    u32 head[2] = {0, _byteswap_ulong(n + 8)};
    if (cap < 8) return fail(ERANGE);
    memcpy(out, head, 8);
    if (cap < n + 8) return fail(ERANGE);
    memcpy(out + 8, d.at + off, n);
    return ok(0);
}

static Ret answer(u32 op, Blob s, u8 *out, u64 cap)
{
    Blob d = directory(s);
    switch (op) {
    case GET_ALL: return put_blob(out, cap, s);
    case GET_XML: return put_blob(out, cap, sub_blob(s, ENTITLEMENTS));
    case GET_DER: return put_blob(out, cap, sub_blob(s, DER));
    case GET_ID: return put_text(out, cap, d, d.at ? be32(d.at + 20) : 0);
    case GET_TEAM: return put_text(out, cap, d, d.at && be32(d.at + 8) >= TEAM_VERSION ? be32(d.at + 48) : 0);
    }
    u8 hash[48];
    if (!d.at) return fail(ENOENT);
    if (cap < 20) return fail(ERANGE);
    BCryptHash(HASHES[d.at[37]].alg, nullptr, 0, (u8 *)d.at, d.size, hash, HASHES[d.at[37]].size);
    memcpy(out, hash, 20);
    return ok(0);
}

Ret sign_call(u32 pid, u32 op, u64 buf, u64 size)
{
    char path[1024], real[1024];
    lock();
    Task *t = pid ? task_find(pid) : task;
    bool live = t && t->state == TASK_LIVE;
    if (live) strcpy(path, t->path);
    unlock();
    if (!live) return fail(ESRCH);
    switch (op) {
    case STATUS: *(u32 *)buf = 0x26000001 | 0x200; return ok(0);
    case CATEGORY: if (buf) *(u32 *)buf = 1; return ok(0);
    case 1: case 2: case 3: case 8: case 9: case 12: return ok(0);
    case CDHASH: case SLICE: case GET_XML: case GET_ALL: case GET_ID: case GET_TEAM: case GET_DER: break;
    default: return fail(EINVAL);
    }
    i32 err = path_at(AT_FDCWD, path, true, real);
    HANDLE h = err ? nullptr : vfs_open_real(real, GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, 0, &err), map;
    if (!h) return fail(ENOENT);
    LARGE_INTEGER n = {};
    GetFileSizeEx(h, &n);
    Ret r = fail(ENOENT);
    if ((map = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr))) {
        const u8 *p = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        if (p) {
            Blob file = slice(p, (u64)n.QuadPart), s = super_blob(file);
            vm_touch((void *)buf, size);
            if (op == SLICE && file.at) r = size < 8 ? fail(ERANGE) : (*(u64 *)buf = (u64)(file.at - p), ok(0));
            else if (s.at) r = answer(op, s, (u8 *)buf, size);
            UnmapViewOfFile(p);
        }
        CloseHandle(map);
    }
    NtClose(h);
    return r;
}
