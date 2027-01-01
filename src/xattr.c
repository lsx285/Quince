#include "file.h"

NTSYSAPI NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG, LARGE_INTEGER *, ULONG *);
NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);
NTSYSAPI NTSTATUS NTAPI NtQueryInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);

enum { INFO_BASIC = 4, INFO_STANDARD = 5, INFO_EOF = 20, INFO_STREAMS = 22, INFO_DISPOSITION_EX = 64, NOFOLLOW = 1, CREATE = 2, REPLACE = 4, NAME_MAX = 127 };
#define PREFIX L":x."
#define PREFIX_LEN 3u
#define FORK "com.apple.ResourceFork"

typedef struct {
    ULONG next, name_size;
    LARGE_INTEGER size, alloc;
    wchar_t name[];
} Stream;

static Ret ok(u64 v) { return (Ret){.v0 = v}; }
static Ret fail(i32 e) { return (Ret){.err = e}; }

static i32 open_stream(HANDLE file, const char *name, ACCESS_MASK access, u32 disp, HANDLE *out)
{
    wchar_t w[NAME_MAX + PREFIX_LEN + 1] = PREFIX;
    size_t len = strlen(name);
    if (!len) return EINVAL;
    if (len > NAME_MAX) return ENAMETOOLONG;
    i32 n = to_wide(name, (u32)len, w + PREFIX_LEN, NAME_MAX + 1);
    if (n < 0) return EILSEQ;
    u16 bytes = (u16)((n + PREFIX_LEN) * 2);
    UNICODE_STRING s = {bytes, bytes, w};
    OBJECT_ATTRIBUTES oa = {sizeof oa, file, &s, 0, nullptr, nullptr};
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtCreateFile(out, access | SYNCHRONIZE, &oa, &io, nullptr, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disp, FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    return st >= 0 ? 0 : nt_errno(st) == ENOENT ? ENOATTR : nt_errno(st);
}

static Ret get(HANDLE file, const char *name, u8 *out, u64 cap, u32 at)
{
    HANDLE h;
    i32 err = open_stream(file, name, FILE_READ_DATA | FILE_READ_ATTRIBUTES, FILE_OPEN, &h);
    if (err) return fail(err);
    FILE_STANDARD_INFO i;
    IO_STATUS_BLOCK io = {};
    NTSTATUS st = NtQueryInformationFile(h, &io, &i, sizeof i, INFO_STANDARD);
    u64 size = st < 0 || (u64)i.EndOfFile.QuadPart < at ? 0 : (u64)i.EndOfFile.QuadPart - at;
    bool fork = !strcmp(name, FORK);
    if (out && st >= 0) {
        if (size > cap && !fork) st = 0, err = ERANGE;
        else if ((size = min(size, cap))) st = NtReadFile(h, nullptr, nullptr, nullptr, &io, out, (ULONG)size, &(LARGE_INTEGER){.QuadPart = at}, nullptr);
    }
    NtClose(h);
    return err ? fail(err) : st < 0 ? fail(nt_errno(st)) : ok(size);
}

static Ret set(HANDLE file, const char *name, void *data, u64 size, u32 at, u32 opts)
{
    HANDLE h;
    i32 err = open_stream(file, name, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES, opts & CREATE ? FILE_CREATE : opts & REPLACE ? FILE_OPEN : FILE_OPEN_IF, &h);
    if (err) return fail(err);
    FILE_BASIC_INFO keep = {.LastWriteTime.QuadPart = -1};
    IO_STATUS_BLOCK io;
    NtSetInformationFile(h, &io, &keep, sizeof keep, INFO_BASIC);
    i64 end = (i64)(at + size);
    NTSTATUS st = at ? 0 : NtSetInformationFile(h, &io, &end, 8, INFO_EOF);
    if (st >= 0 && size) st = NtWriteFile(h, nullptr, nullptr, nullptr, &io, data, (ULONG)size, &(LARGE_INTEGER){.QuadPart = at}, nullptr);
    NtClose(h);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret remove_one(HANDLE file, const char *name)
{
    HANDLE h;
    i32 err = open_stream(file, name, DELETE, FILE_OPEN, &h);
    if (err) return fail(err);
    u32 flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtSetInformationFile(h, &io, &flags, sizeof flags, INFO_DISPOSITION_EX);
    NtClose(h);
    return st < 0 ? fail(nt_errno(st)) : ok(0);
}

static Ret list(HANDLE file, char *out, u64 cap)
{
    alignas(8) u8 buf[65536];
    IO_STATUS_BLOCK io = {};
    NTSTATUS st = NtQueryInformationFile(file, &io, buf, sizeof buf, INFO_STREAMS);
    if (st < 0) return fail(nt_errno(st));
    u64 used = 0;
    for (const Stream *s = (Stream *)buf; io.Information; s = (const Stream *)((const u8 *)s + s->next)) {
        u32 n = s->name_size / 2;
        if (n > PREFIX_LEN + 6 && !wcsncmp(s->name, PREFIX, PREFIX_LEN)) {
            char name[NAME_MAX * 3 + 1];
            u32 len = from_wide(s->name + PREFIX_LEN, n - PREFIX_LEN - 6, name, sizeof name);
            if (out) {
                if (used + len + 1 > cap) return fail(ERANGE);
                memcpy(out + used, name, len);
                out[used + len] = 0;
            }
            used += len + 1;
        }
        if (!s->next) break;
    }
    return ok(used);
}

Ret xattr_call(u32 n, const u64 *a)
{
    bool by_fd = n & 1;
    u32 op = n & ~1u, opts = (u32)a[op == 238 ? 2 : op == 240 ? 3 : 5], at = (u32)a[4];
    const char *name = (const char *)a[1];
    i32 err = 0;
    HANDLE h;
    if (by_fd) {
        File *f = file_get((i32)a[0]);
        if (!f) return fail(EBADF);
        if (f->kind != F_FILE && f->kind != F_DIR) return fail(EPERM);
        h = f->h;
    } else {
        char real[1024];
        if ((err = path_at(AT_FDCWD, (const char *)a[0], !(opts & NOFOLLOW), real))) return fail(err);
        if (!(h = vfs_open_real(real, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err))) return fail(err);
    }
    Ret r;
    if ((op == 234 || op == 236) && at && strcmp(name, FORK)) r = fail(EINVAL);
    else if (op == 234) r = get(h, name, (u8 *)a[2], a[3], at);
    else if (op == 236) r = set(h, name, (void *)a[2], a[3], at, opts);
    else if (op == 238) r = remove_one(h, name);
    else r = list(h, (char *)a[1], a[2]);
    if (!by_fd) NtClose(h);
    return r;
}
