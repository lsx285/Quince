#pragma once
#include "cpu.h"

enum {
    PAGE = 0x4000,
    PROT_R = 1, PROT_W = 2, PROT_X = 4,
    VM_FIXED = 1, VM_SHARED = 2, VM_OVERWRITE = 4, VM_ALIGN = 8,
};
#define ARENA_LO 0x100000000ull
#define ARENA_ANY 0x380000000ull
#define ARENA_HI 0x1000000000ull
#define GUEST_HI 0x700000000000ull
#define COMMPAGE 0xFFFFFC000ull

static inline u64 page_up(u64 v) { return (v + PAGE - 1) & ~(u64)(PAGE - 1); }
static inline u64 page_down(u64 v) { return v & ~(u64)(PAGE - 1); }

typedef struct {
    u64 start, end, off;
    HANDLE section;
    u8 prot, max_prot, kind, tag;
    bool absent;
} Region;

enum { R_ANON, R_LAZY, R_FILE, R_SHARED };

void vm_init(void);
u64 vm_map(u64 at, u64 size, u32 prot, u32 flags, HANDLE section, u64 off, u64 limit, u8 tag);
i32 vm_unmap(u64 at, u64 size);
i32 vm_protect(u64 at, u64 size, u32 prot);
bool vm_query(u64 at, Region *out);
bool vm_write(u64 at, const void *from, u64 size);
void vm_touch(const void *p, u64 size);
bool vm_zero(u64 at, u64 size);
HANDLE vm_share(u64 at, u64 size, u64 *off);
bool vm_fault(u64 at, bool write);

HANDLE vfs_open(const char *path, ACCESS_MASK access, u32 disp, u32 opts, u32 mode, i32 *err);
void vfs_init(const wchar_t *root);

typedef struct {
    u64 entry, sp, text, dyld;
} Image;

i32 load_process(const char *path, char **argv, char **envp, Image *out);
void load_shared(void);
void vm_export(HANDLE to, Region **out, u32 *n, u32 *size);
void vm_adopt(const Region *v, u32 n, HANDLE from);
void cache_prepare(const wchar_t *dir);
u64 cache_stamp(void);

typedef struct {
    u64 v0, v1;
    i32 err;
} Ret;

Ret bsd_call(Cpu *c, u32 n, const u64 *a);
u64 mach_trap(Cpu *c, u32 n, const u64 *a);
extern bool trace;
extern u64 cache_base;
extern char exec_path[1024];
void tracef(const char *fmt, ...);
i32 vfs_real(const char *path, bool follow, char *out, size_t cap);
u64 vfs_inode(u64 id);
i32 vfs_mapped(HANDLE process, u64 at, char *out, u32 cap);
i32 vfs_by_id(u64 id, char *out, u32 cap);
HANDLE vfs_open_real(const char *real, ACCESS_MASK access, u32 disp, u32 opts, u32 mode, i32 *err);
i32 vfs_readlink(const char *path, char *out, u32 cap);
void vfs_forget(const char *real);
void vfs_forget_all(void);
void vfs_root(wchar_t out[MAX_PATH]);
HANDLE vfs_handle(void);
i32 to_wide(const char *s, u32 n, wchar_t *out, u32 cap);
u32 from_wide(const wchar_t *s, u32 n, char *out, u32 cap);
#define LX_UID "$LXUID"
#define LX_GID "$LXGID"
#define LX_MODE "$LXMOD"
#define LX_FLAGS "$LXDEV"
HANDLE reopen(HANDLE h, ACCESS_MASK access);
NTSTATUS set_lx(HANDLE h, const char *name, u32 v);
void vm_release(HANDLE section);
