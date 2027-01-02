#include "kern.h"
#include <psapi.h>
#include "errno.h"

static HANDLE root;
static wchar_t root_path[MAX_PATH];
static SRWLOCK cache_lock = SRWLOCK_INIT;

typedef struct Node {
    struct Node *next;
    char *target;
    u32 hash, len;
    char path[];
} Node;
static Node *cache[4096];

NTSYSAPI NTSTATUS NTAPI NtQueryInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);
NTSYSAPI NTSTATUS NTAPI NtSetEaFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG);

enum { TAG_LX_SYMLINK = 0xA000001D };

i32 nt_errno(NTSTATUS st)
{
    switch ((u32)st) {
    case 0xC0000034: case 0xC000003A: case 0xC000000F: case 0xC0000033: case 0xC000003B: return ENOENT;
    case 0xC0000022: case 0xC0000043: case 0xC0000121: return EACCES;
    case 0xC0000035: return EEXIST;
    case 0xC00000BA: return EISDIR;
    case 0xC0000103: return ENOTDIR;
    case 0xC0000101: return ENOTEMPTY;
    case 0xC000007F: return ENOSPC;
    case 0xC00000D4: return EXDEV;
    case 0xC0000008: return EBADF;
    }
    return EIO;
}

constexpr u64 ROOT_INODE = 2;
static u64 root_id;

void vfs_init(const wchar_t *dir)
{
    GetFullPathNameW(dir, MAX_PATH, root_path, nullptr);
    root = CreateFileW(root_path, FILE_TRAVERSE | FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (root == INVALID_HANDLE_VALUE) die("cannot open root %ls (%lu)", root_path, GetLastError());
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileInformationByHandle(root, &info)) root_id = (u64)info.nFileIndexHigh << 32 | info.nFileIndexLow;
}

i32 to_wide(const char *s, u32 n, wchar_t *out, u32 cap)
{
    i32 w = n ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (i32)n, out, (i32)cap - 1) : 0;
    for (i32 i = 0; i < w; i++) {
        wchar_t c = out[i];
        if (c == '/') out[i] = '\\';
        else if (c < 32 || wcschr(L"\\:*?\"<>|", c)) out[i] = c | 0xF000;
    }
    out[w] = 0;
    return w || !n ? w : -1;
}

static NTSTATUS open_wide(const wchar_t *path, ACCESS_MASK access, u32 disp, u32 opts, void *ea, u32 ea_len, HANDLE *h)
{
    UNICODE_STRING name = {(u16)(wcslen(path) * 2), (u16)(wcslen(path) * 2), (wchar_t *)path};
    OBJECT_ATTRIBUTES oa = {sizeof oa, root, &name, OBJ_CASE_INSENSITIVE};
    IO_STATUS_BLOCK io;
    return NtCreateFile(h, access | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disp,
                        opts | FILE_SYNCHRONOUS_IO_NONALERT, ea, ea_len);
}

static char *read_link(const char *path, u32 n)
{
    wchar_t w[2048];
    HANDLE h;
    if (to_wide(path, n, w, countof(w)) < 0) return nullptr;
    if (open_wide(w, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, nullptr, 0, &h) < 0) return nullptr;
    u8 buf[4096 + 16];
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtFsControlFile(h, nullptr, nullptr, nullptr, &io, 0x900A8, nullptr, 0, buf, sizeof buf);
    NtClose(h);
    if (st < 0 || rd32(buf) != TAG_LX_SYMLINK) return nullptr;
    u32 len = rd16(buf + 4) - 4;
    char *t = malloc(len + 1);
    memcpy(t, buf + 12, len);
    t[len] = 0;
    return t;
}

static const char *link_target(const char *path, u32 n)
{
    u32 h = 2166136261;
    for (u32 i = 0; i < n; i++) h = (h ^ (u8)path[i]) * 16777619;
    Node **slot = &cache[h % countof(cache)];
    AcquireSRWLockShared(&cache_lock);
    Node *e = *slot;
    while (e && (e->hash != h || e->len != n || memcmp(e->path, path, n))) e = e->next;
    ReleaseSRWLockShared(&cache_lock);
    if (e) return e->target;
    char *t = read_link(path, n);
    e = malloc(sizeof *e + n);
    *e = (Node){.target = t, .hash = h, .len = n};
    memcpy(e->path, path, n);
    AcquireSRWLockExclusive(&cache_lock);
    e->next = *slot;
    *slot = e;
    ReleaseSRWLockExclusive(&cache_lock);
    return t;
}

void vfs_forget(const char *path)
{
    u32 n = (u32)strlen(path), h = 2166136261;
    for (u32 i = 0; i < n; i++) h = (h ^ (u8)path[i]) * 16777619;
    AcquireSRWLockExclusive(&cache_lock);
    for (Node **s = &cache[h % countof(cache)]; *s;) {
        if ((*s)->hash == h && (*s)->len == n && !memcmp((*s)->path, path, n)) *s = (*s)->next;
        else s = &(*s)->next;
    }
    ReleaseSRWLockExclusive(&cache_lock);
}

typedef struct {
    u32 size;
    wchar_t text[2048];
} Name;

static bool handle_name(HANDLE h, Name *n)
{
    IO_STATUS_BLOCK io;
    return NtQueryInformationFile(h, &io, n, sizeof *n, 9) >= 0;
}

u64 vfs_inode(u64 id) { return id == root_id ? ROOT_INODE : id; }

static i32 inner_path(Name *at, char *out, u32 cap)
{
    Name top;
    if (!handle_name(root, &top) || at->size < top.size || memcmp(at->text, top.text, top.size)) return ENOENT;
    u32 n = (at->size - top.size) / 2;
    wchar_t *w = at->text + top.size / 2;
    if (n && *w++ != L'\\') return ENOENT;
    if (n) n--;
    for (u32 i = 0; i < n; i++) w[i] = w[i] == L'\\' ? L'/' : w[i] >= 0xF000 && w[i] < 0xF080 ? w[i] & 0x7F : w[i];
    i32 len = n ? WideCharToMultiByte(CP_UTF8, 0, w, (i32)n, out, (i32)cap - 1, nullptr, nullptr) : 0;
    if (n && !len) return ENAMETOOLONG;
    out[len] = 0;
    return 0;
}

i32 vfs_mapped(HANDLE process, u64 at, char *out, u32 cap)
{
    wchar_t device[2048], *w = device;
    Name n;
    if (!K32GetMappedFileNameW(process, (void *)at, device, countof(device))) return ENOENT;
    for (u32 i = 0; i < 2 && w; i++) w = wcschr(w + 1, L'\\');
    if (!w) return ENOENT;
    n.size = (u32)wcslen(w) * 2;
    memcpy(n.text, w, n.size);
    return inner_path(&n, out, cap);
}

i32 vfs_by_id(u64 id, char *out, u32 cap)
{
    if (id == ROOT_INODE) id = root_id;
    UNICODE_STRING name = {8, 8, (wchar_t *)&id};
    OBJECT_ATTRIBUTES oa = {sizeof oa, root, &name};
    IO_STATUS_BLOCK io;
    HANDLE h;
    NTSTATUS st = NtCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &io, nullptr, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                               FILE_OPEN_BY_FILE_ID | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    if (st < 0) return ENOENT;
    Name at;
    bool known = handle_name(h, &at);
    NtClose(h);
    return known ? inner_path(&at, out, cap) : ENOENT;
}

i32 vfs_real(const char *path, bool follow, char *out, size_t cap)
{
    char rest[4096];
    u32 n = 0, links = 0;
    size_t rn = strlen(path);
    if (!rn) return ENOENT;
    if (rn >= sizeof rest) return ENAMETOOLONG;
    memcpy(rest, path, rn + 1);
    u64 id;
    i32 used = 0;
    if (!strncmp(path, "/.vol/", 6) && sscanf(path, "/.vol/%*u/%llu%n", &id, &used) == 1) {
        char real[1024];
        i32 err = vfs_by_id(id, real, sizeof real);
        if (err) return err;
        if ((size_t)snprintf(rest, sizeof rest, "/%s%s", real, path + used) >= sizeof rest) return ENAMETOOLONG;
    }
    char *p = rest;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) break;
        char *e = p;
        while (*e && *e != '/') e++;
        u32 len = (u32)(e - p);
        if (len == 1 && *p == '.') {
            p = e;
            continue;
        }
        if (len == 2 && p[0] == '.' && p[1] == '.') {
            while (n && out[--n] != '/');
            p = e;
            continue;
        }
        if (n + len + 2 > cap) return ENAMETOOLONG;
        u32 was = n;
        if (n) out[n++] = '/';
        memcpy(out + n, p, len);
        n += len;
        char *after = e;
        while (*after == '/') after++;
        const char *t = *after || follow ? link_target(out, n) : nullptr;
        p = e;
        if (!t) continue;
        if (++links > 32) return ELOOP;
        char next[4096];
        size_t tn = strlen(t), en = strlen(e);
        if (tn + en >= sizeof next) return ENAMETOOLONG;
        memcpy(next, t, tn);
        memcpy(next + tn, e, en + 1);
        memcpy(rest, next, tn + en + 1);
        n = *t == '/' ? 0 : was;
        p = rest;
    }
    out[n] = 0;
    return 0;
}

typedef struct {
    u32 next;
    u8 flags, nlen;
    u16 vlen;
    char name[7];
    u8 val[4], pad;
} LxEa;

static u32 lx_add(LxEa *e, u32 n, const char *name, u32 v)
{
    if (n) e[n - 1].next = sizeof *e;
    e[n] = (LxEa){.nlen = 6, .vlen = 4};
    memcpy(e[n].name, name, 7);
    memcpy(e[n].val, &v, 4);
    return n + 1;
}

HANDLE reopen(HANDLE h, ACCESS_MASK access)
{
    HANDLE own;
    UNICODE_STRING none = {};
    OBJECT_ATTRIBUTES oa = {sizeof oa, h, &none, 0, nullptr, nullptr};
    IO_STATUS_BLOCK io;
    NTSTATUS st = NtCreateFile(&own, access | SYNCHRONIZE, &oa, &io, nullptr, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    return st < 0 ? nullptr : own;
}

NTSTATUS set_lx(HANDLE h, const char *name, u32 v)
{
    struct {
        LxEa e;
        u32 more;
    } e = {};
    IO_STATUS_BLOCK io;
    ULONG size = lx_add(&e.e, 0, name, v) * sizeof(LxEa);
    if (!strcmp(name, LX_FLAGS)) e.e.vlen = 8, size = sizeof e;
    NTSTATUS st = NtSetEaFile(h, &io, &e, size);
    if (st != STATUS_ACCESS_DENIED) return st;
    HANDLE own = reopen(h, FILE_READ_EA | FILE_WRITE_EA);
    if (!own) return st;
    st = NtSetEaFile(own, &io, &e, size);
    NtClose(own);
    return st;
}

HANDLE vfs_open_real(const char *real, ACCESS_MASK access, u32 disp, u32 opts, u32 mode, i32 *err)
{
    wchar_t w[2048];
    LxEa ea[3];
    u32 n = 0;
    if (disp != FILE_OPEN && mode) {
        const Cred *c = &task->cred;
        if (c->euid) n = lx_add(ea, n, LX_UID, c->euid);
        if (c->egid) n = lx_add(ea, n, LX_GID, c->egid);
        if (mode != (S_REG | 0644) && mode != (S_DIR | 0755)) n = lx_add(ea, n, LX_MODE, mode);
    }
    HANDLE h;
    *err = 0;
    if (to_wide(real, (u32)strlen(real), w, countof(w)) < 0) {
        *err = EILSEQ;
        return nullptr;
    }
    NTSTATUS st = open_wide(w, access, disp, opts, n ? ea : nullptr, n * sizeof *ea, &h);
    if (st >= 0) return h;
    *err = nt_errno(st);
    return nullptr;
}

HANDLE vfs_open(const char *path, ACCESS_MASK access, u32 disp, u32 opts, u32 mode, i32 *err)
{
    char real[1024];
    *err = vfs_real(path, !(opts & FILE_OPEN_REPARSE_POINT), real, sizeof real);
    return *err ? nullptr : vfs_open_real(real, access, disp, opts, mode, err);
}

i32 vfs_readlink(const char *path, char *out, u32 cap)
{
    char real[4096];
    i32 err = vfs_real(path, false, real, sizeof real);
    if (err) return -err;
    const char *t = link_target(real, (u32)strlen(real));
    if (!t) {
        HANDLE h = vfs_open_real(real, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &err);
        if (h) CloseHandle(h);
        return h ? -EINVAL : -err;
    }
    u32 n = min((u32)strlen(t), cap);
    memcpy(out, t, n);
    return (i32)n;
}

u32 from_wide(const wchar_t *s, u32 n, char *out, u32 cap)
{
    wchar_t w[260];
    n = min(n, (u32)countof(w));
    for (u32 i = 0; i < n; i++) w[i] = s[i] >= 0xF000 && s[i] < 0xF080 ? s[i] & 0x7F : s[i];
    return (u32)WideCharToMultiByte(CP_UTF8, 0, w, (i32)n, out, (i32)cap, nullptr, nullptr);
}

void vfs_forget_all(void)
{
    AcquireSRWLockExclusive(&cache_lock);
    memset(cache, 0, sizeof cache);
    ReleaseSRWLockExclusive(&cache_lock);
}

void vfs_root(wchar_t out[MAX_PATH]) { wcscpy(out, root_path); }
HANDLE vfs_handle(void) { return root; }
