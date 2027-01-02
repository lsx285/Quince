#include "base.h"
#include <stdarg.h>

#pragma comment(lib, "ntdll.lib")

typedef struct {
    u32 tag;
    u16 len, reserved;
    u32 version;
    char target[];
} LxSymlink;

struct HostRoot {
    HANDLE dir;
};

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    char b[1024];
    int n = snprintf(b, sizeof b, "quince: ");
    n = min(n + vsnprintf(b + n, sizeof b - n - 1, fmt, a), (int)sizeof b - 2);
    b[n++] = '\n';
    DWORD done;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, (DWORD)n, &done, nullptr);
    va_end(a);
    fflush(stdout);
    ExitProcess(1);
}

View map_handle(HANDLE f)
{
    LARGE_INTEGER size;
    HANDLE m = GetFileSizeEx(f, &size) ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
    void *p = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (!p) die("cannot map a file (%lu)", GetLastError());
    CloseHandle(m);
    return (View){p, (u64)size.QuadPart};
}

View map_file(const wchar_t *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) die("cannot open %ls (%lu)", path, GetLastError());
    View v = map_handle(f);
    CloseHandle(f);
    return v;
}

HostRoot *host_root(const wchar_t *dir)
{
    CreateDirectoryW(dir, nullptr);
    HostRoot *r = malloc(sizeof *r);
    r->dir = CreateFileW(dir, FILE_TRAVERSE | FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (r->dir == INVALID_HANDLE_VALUE) die("cannot open %ls (%lu)", dir, GetLastError());
    return r;
}

static bool encode_path(const char *s, size_t n, wchar_t *out, size_t cap, UNICODE_STRING *us)
{
    while (n && (*s == '/' || (*s == '.' && (n == 1 || s[1] == '/')))) s++, n--;
    while (n && s[n - 1] == '/') n--;
    int w = n ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, out, (int)cap) : 0;
    for (int i = 0; i < w; i++) {
        wchar_t c = out[i];
        if (c == '/') out[i] = '\\';
        else if (c < 32 || wcschr(L"\\:*?\"<>|", c)) out[i] = c | 0xF000;
    }
    us->Buffer = out;
    us->Length = us->MaximumLength = (u16)(w * 2);
    return w || !n;
}

static HANDLE nt_create(HostRoot *r, const char *path, size_t len, ACCESS_MASK access, u32 mode, u64 size, u32 disp, u32 opts)
{
    wchar_t buf[4096];
    UNICODE_STRING name;
    if (!encode_path(path, len, buf, countof(buf), &name)) return nullptr;
    OBJECT_ATTRIBUTES oa = {sizeof oa, r->dir, &name, OBJ_CASE_INSENSITIVE};
    struct {
        u32 next;
        u8 flags, nlen;
        u16 vlen;
        char name[7];
        u8 val[4];
    } ea = {0, 0, 6, 4, "$LXMOD"};
    memcpy(ea.val, &mode, 4);
    bool plain = mode == (S_REG | 0644) || mode == (S_DIR | 0755) || (mode & S_FMT) == S_LNK;
    LARGE_INTEGER alloc = {.QuadPart = (i64)size};
    IO_STATUS_BLOCK io;
    HANDLE h;
    NTSTATUS st = NtCreateFile(&h, access | SYNCHRONIZE, &oa, &io, &alloc, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               disp, opts | FILE_SYNCHRONOUS_IO_NONALERT, plain ? nullptr : &ea, plain ? 0 : 19);
    if (st < 0) {
        fprintf(stderr, "create %.*s: %08lx\n", (int)len, path, st);
        return nullptr;
    }
    return h;
}

bool host_mkdir(HostRoot *r, const char *path, size_t len, u32 mode)
{
    HANDLE h = nt_create(r, path, len, FILE_LIST_DIRECTORY, S_DIR | (mode & 07777), 0, FILE_OPEN_IF, FILE_DIRECTORY_FILE);
    if (h) NtClose(h);
    return h;
}

HANDLE host_create(HostRoot *r, const char *path, size_t len, u32 mode, u64 size)
{
    return nt_create(r, path, len, FILE_GENERIC_WRITE, S_REG | (mode & 07777), size, FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE);
}

bool host_write(HANDLE h, const void *data, u64 size, u64 offset)
{
    for (u64 done = 0; done < size;) {
        IO_STATUS_BLOCK io;
        LARGE_INTEGER at = {.QuadPart = (i64)(offset + done)};
        u32 n = (u32)min(size - done, 1u << 30);
        if (NtWriteFile(h, nullptr, nullptr, nullptr, &io, (void *)((const u8 *)data + done), n, &at, nullptr) < 0) return false;
        done += n;
    }
    return true;
}

bool host_symlink(HostRoot *r, const char *path, size_t len, const char *target, size_t tlen)
{
    HANDLE h = nt_create(r, path, len, FILE_GENERIC_WRITE, S_LNK | 0777, 0, FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT);
    if (!h) return false;
    u8 buf[sizeof(LxSymlink) + 4096];
    LxSymlink *l = (LxSymlink *)buf;
    if (tlen > 4096) return NtClose(h), false;
    *l = (LxSymlink){0xA000001D, (u16)(tlen + 4), 0, 2};
    memcpy(l->target, target, tlen);
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtFsControlFile(h, nullptr, nullptr, nullptr, &io, 0x900A4, l, (u32)(sizeof *l + tlen), nullptr, 0);
    NtClose(h);
    if (st < 0) fprintf(stderr, "symlink %.*s: %08lx\n", (int)len, path, st);
    return st >= 0;
}

NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);

bool host_link(HostRoot *r, const char *path, const char *target)
{
    HANDLE h = nt_create(r, target, strlen(target), FILE_WRITE_ATTRIBUTES, S_REG | 0644, 0, FILE_OPEN, FILE_NON_DIRECTORY_FILE);
    if (!h) return false;
    struct {
        ULONG replace;
        HANDLE root;
        ULONG len;
        wchar_t name[2048];
    } i = {1, r->dir};
    UNICODE_STRING name;
    IO_STATUS_BLOCK io;
    NTSTATUS st = STATUS_OBJECT_NAME_INVALID;
    if (encode_path(path, strlen(path), i.name, countof(i.name), &name)) {
        i.len = name.Length;
        st = NtSetInformationFile(h, &io, &i, sizeof i, 11);
    }
    NtClose(h);
    if (st < 0) fprintf(stderr, "link %s: %08lx\n", path, st);
    return st >= 0;
}
