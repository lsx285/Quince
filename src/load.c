#include "kern.h"
#include "errno.h"

u64 cache_base;
char exec_path[1024];

enum { MH_MAGIC_64 = 0xFEEDFACF, FAT_MAGIC = 0xCAFEBABE, CPU_ARM64 = 0x100000C, LC_SEGMENT_64 = 0x19, LC_UNIXTHREAD = 5, LC_BUILD_VERSION = 0x32, LC_MAIN = 0x80000028 };

typedef struct {
    u64 base, entry, top, size, infos;
    u32 platform;
} Loaded;

static i32 load_macho(const char *path, u64 at, Loaded *out)
{
    i32 err;
    HANDLE f = vfs_open(path, GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, 0, &err);
    if (!f) return err;
    LARGE_INTEGER size;
    GetFileSizeEx(f, &size);
    HANDLE sec = CreateFileMappingW(f, nullptr, PAGE_WRITECOPY, 0, 0, nullptr);
    const u8 *m = sec ? MapViewOfFile(sec, FILE_MAP_READ, 0, 0, 0) : nullptr;
    CloseHandle(f);
    if (!m) return ENOEXEC;
    u64 off = 0;
    if (be32(m) == FAT_MAGIC) {
        u32 n = be32(m + 4), best = 0;
        for (u32 i = 0; i < n; i++) {
            const u8 *a = m + 8 + i * 20;
            u32 sub = be32(a + 4) & 0xFFFFFF;
            if (be32(a) == CPU_ARM64 && sub <= 2 && sub + 1 > best) best = sub + 1, off = be32(a + 8);
        }
        if (!best) return 86;
    }
    const u8 *h = m + off;
    if (rd32(h) != MH_MAGIC_64 || rd32(h + 4) != CPU_ARM64) return 86;
    u32 ncmds = rd32(h + 16);
    u64 lo = ~0ull, hi = 0;
    const u8 *c = h + 32;
    for (u32 i = 0; i < ncmds; i++, c += rd32(c + 4)) {
        if (rd32(c) != LC_SEGMENT_64 || !memcmp(c + 8, "__PAGEZERO", 11)) continue;
        lo = min(lo, rd64(c + 24));
        hi = max(hi, page_up(rd64(c + 24) + rd64(c + 32)));
    }
    u64 base = vm_map(at ? at : lo, hi - lo, 0, at || lo >= ARENA_LO ? VM_FIXED : 0, nullptr, 0, 0, 0);
    if (!base) return ENOMEM;
    u64 slide = base - lo;
    *out = (Loaded){base, 0, base + hi - lo, hi - lo};
    c = h + 32;
    for (u32 i = 0; i < ncmds; i++, c += rd32(c + 4)) {
        u32 cmd = rd32(c);
        if (cmd == LC_SEGMENT_64 && memcmp(c + 8, "__PAGEZERO", 11)) {
            u64 va = rd64(c + 24) + slide, vs = page_up(rd64(c + 32)), fo = rd64(c + 40), fs = rd64(c + 48);
            u32 prot = rd32(c + 60);
            for (u32 k = 0; k < rd32(c + 64); k++)
                if (!strncmp((const char *)c + 72 + k * 80, "__all_image_info", 16)) out->infos = rd64(c + 104 + k * 80) + slide;
            if (!vs) continue;
            u64 fp = min(page_up(fs), vs);
            if (fp && !vm_map(va, fp, prot, VM_FIXED | VM_OVERWRITE, sec, off + fo, off + fo + fs, 0)) return ENOMEM;
            if (vs > fp && !vm_map(va + fp, vs - fp, prot, VM_FIXED | VM_OVERWRITE, nullptr, 0, 0, 0)) return ENOMEM;
            if (fs & (PAGE - 1) && prot & PROT_W) {
                u64 end = min(page_up(va + fs), va + vs);
                memset((void *)(va + fs), 0, end - va - fs);
            }
        } else if (cmd == LC_BUILD_VERSION) {
            if (!out->platform) out->platform = rd32(c + 8);
        } else if (cmd == LC_UNIXTHREAD) {
            out->entry = rd64(c + 16 + 32 * 8) + slide;
        }
    }
    UnmapViewOfFile(m);
    return 0;
}

static void rebase_page(u8 *page, u32 start, u64 value_add)
{
    for (u8 *p = page + start;;) {
        u64 v = rd64(p), next = v >> 52 & 0x7FF, out = value_add + (v & 0x3FFFFFFFF);
        if (!(v >> 63)) out |= (v >> 34 & 0xFF) << 56;
        memcpy(p, &out, 8);
        if (!next) return;
        p += next * 8;
    }
}

static HANDLE open_cache(const char *dir, const char *suffix, ACCESS_MASK access, i32 *err)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/dyld_shared_cache_arm64e%s", dir, suffix);
    return vfs_open(path, access, FILE_OPEN, FILE_NON_DIRECTORY_FILE, 0, err);
}

static const char cache_dir[] = "/System/Cryptexes/OS/System/Library/dyld";

static void each_cache(void (*fn)(const char *suffix, void *ctx), void *ctx)
{
    i32 err;
    HANDLE f = open_cache(cache_dir, "", GENERIC_READ, &err);
    if (!f) die("no shared cache (%d)", err);
    HANDLE s = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const u8 *h = MapViewOfFile(s, FILE_MAP_READ, 0, 0, 0);
    fn("", ctx);
    u32 off = rd32(h + 0x188), n = rd32(h + 0x18C);
    for (u32 i = 0; i < n; i++) fn((const char *)h + off + i * 56 + 24, ctx);
    UnmapViewOfFile(h);
    CloseHandle(s);
    CloseHandle(f);
}

static const struct {
    u64 at;
    u32 from, to;
} patches[] = {
    {0x1828E573C, 0xD503237F, 0xD65F03C0}, {0x1829424F4, 0xD503237F, 0xD65F03C0}, {0x18DF5D210, 0x371001A8, 0xD503201F},
    {0x18DF6B8B0, 0x35001900, 0xD503201F}, {0x18DF6BAC8, 0x3707F6E0, 0xD503201F}, {0x18DF719C4, 0x37600848, 0xD503201F},
    {0x18DF719F8, 0x35000740, 0xD503201F}, {0x1910750C4, 0xD503237F, 0x52800020}, {0x1910750C8, 0xD10203FF, 0xD65F03C0},
};

typedef struct {
    u32 pages, patched;
} Prepared;

static u32 patch(u8 *h, const u8 *m)
{
    u32 n = 0;
    for (u32 i = 0; i < countof(patches); i++) {
        if (patches[i].at - rd64(m) >= rd64(m + 8)) continue;
        u32 *at = (u32 *)(h + rd64(m + 16) + patches[i].at - rd64(m));
        if (*at == patches[i].from) *at = patches[i].to;
        n += *at == patches[i].to;
    }
    return n;
}

static void prepare_file(const char *suffix, void *ctx)
{
    Prepared *p = ctx;
    i32 err;
    HANDLE f = open_cache(cache_dir, suffix, GENERIC_READ | GENERIC_WRITE, &err);
    if (!f) die("cannot open shared cache%s (%d)", suffix, err);
    HANDLE s = CreateFileMappingW(f, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    u8 *h = MapViewOfFile(s, FILE_MAP_WRITE, 0, 0, 0);
    if (!h) die("cannot map shared cache%s (%lu)", suffix, GetLastError());
    u32 off = rd32(h + 0x138), n = rd32(h + 0x13C);
    for (u32 i = 0; i < n; i++) {
        const u8 *m = h + off + i * 56;
        p->patched += patch(h, m);
        if (!rd64(m + 32)) continue;
        u8 *si = h + rd64(m + 24), *data = h + rd64(m + 16);
        if (rd32(si) != 5) die("shared cache%s uses slide format %u", suffix, rd32(si));
        u32 page = rd32(si + 4), pages = rd32(si + 8);
        u16 *starts = (u16 *)(si + 24);
        for (u32 k = 0; k < pages; k++) {
            if (starts[k] == 0xFFFF) continue;
            rebase_page(data + (u64)k * page, starts[k], rd64(si + 16));
            starts[k] = 0xFFFF;
            p->pages++;
        }
    }
    UnmapViewOfFile(h);
    CloseHandle(s);
    CloseHandle(f);
}

static void add_time(const char *suffix, void *sum)
{
    i32 err;
    FILETIME t = {};
    HANDLE f = open_cache(cache_dir, suffix, GENERIC_READ, &err);
    GetFileTime(f, nullptr, nullptr, &t);
    NtClose(f);
    *(u64 *)sum = *(u64 *)sum * 31 + ((u64)t.dwHighDateTime << 32 | t.dwLowDateTime);
}

u64 cache_stamp(void)
{
    u64 sum = 0;
    each_cache(add_time, &sum);
    return sum;
}

void cache_prepare(const wchar_t *dir)
{
    vfs_init(dir);
    Prepared p = {};
    each_cache(prepare_file, &p);
    if (p.patched != countof(patches)) die("this macOS version is not supported, 27.3.1 is needed");
    printf("%u pages rebased\n", p.pages);
}

static void map_cache_file(const char *suffix, void *ctx)
{
    (void)ctx;
    i32 err;
    HANDLE f = open_cache(cache_dir, suffix, GENERIC_READ, &err);
    if (!f) die("cannot open shared cache%s (%d)", suffix, err);
    LARGE_INTEGER size;
    GetFileSizeEx(f, &size);
    HANDLE s = CreateFileMappingW(f, nullptr, PAGE_WRITECOPY, 0, 0, nullptr);
    const u8 *h = MapViewOfFile(s, FILE_MAP_READ, 0, 0, 4096);
    u32 off = rd32(h + 0x138), n = rd32(h + 0x13C);
    for (u32 i = 0; i < n; i++) {
        const u8 *m = h + off + i * 56;
        if (!vm_map(rd64(m), rd64(m + 8), rd32(m + 52), VM_FIXED, s, rd64(m + 16), (u64)size.QuadPart, 0))
            die("cannot map shared cache%s at %llx (%lu)", suffix, rd64(m), GetLastError());
    }
    if (!*suffix) {
        cache_base = rd64(h + 0xE0);
        u64 at = cache_base + rd64(h + 0x1F0);
        if (!vm_map(at, PAGE, PROT_R | PROT_W, VM_FIXED | VM_OVERWRITE, nullptr, 0, 0, 0)) die("cannot map cache data page");
        char dir[] = "/System/Volumes/Preboot/Cryptexes/OS/", path[] = "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e";
        u64 head[10] = {0, 0, 26ull << 32 | 0x1000005, 2, 80 | (u64)(80 + sizeof dir) << 32};
        memcpy((void *)at, head, sizeof head);
        strcpy((char *)at, "dyld_data    v3");
        memcpy((void *)(at + 80), dir, sizeof dir);
        memcpy((void *)(at + 80 + sizeof dir), path, sizeof path);
    }
    UnmapViewOfFile(h);
    CloseHandle(f);
}

static void fill_commpage(u64 at)
{
    u8 *p = (u8 *)vm_map(at, PAGE, PROT_R | PROT_W, VM_FIXED, nullptr, 0, 0, 0);
    if (!p) die("cannot map commpage");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms = {sizeof ms};
    GlobalMemoryStatusEx(&ms);
    u8 cpus = (u8)si.dwNumberOfProcessors;
    u64 caps = (0x007F7F0387007FC8 & ~0x1830ull) | (u64)cpus << 16;
    memcpy(p, "commpage 64-bit", 16);
    memcpy(p + 0x10, &caps, 8);
    *(u16 *)(p + 0x1E) = 3;
    memcpy(p + 0x20, &caps, 4);
    p[0x24] = p[0x25] = p[0x37] = 14;
    *(u16 *)(p + 0x26) = 128;
    p[0x2F] = 1;
    p[0x34] = p[0x35] = p[0x36] = cpus;
    *(u64 *)(p + 0x38) = ms.ullTotalPhys;
    *(u32 *)(p + 0x80) = 0x1B588BB3;
    p[0x90] = p[0x91] = 1;
    *(u64 *)(p + 0xA0) = boot_time();
    vm_protect(at, PAGE, PROT_R);
}

static u64 push_str(u64 *sp, const char *s)
{
    size_t n = strlen(s) + 1;
    *sp -= n;
    memcpy((void *)*sp, s, n);
    return *sp;
}

static u64 file_id(const char *path)
{
    i32 err;
    BY_HANDLE_FILE_INFORMATION bi = {};
    HANDLE f = vfs_open(path, FILE_READ_ATTRIBUTES, FILE_OPEN, 0, 0, &err);
    if (!f) return 0;
    GetFileInformationByHandle(f, &bi);
    NtClose(f);
    return (u64)bi.nFileIndexHigh << 32 | bi.nFileIndexLow;
}

enum : u64 { DYLD_AT = 0x170000000 };
static Loaded dyld;

void load_shared(void)
{
    each_cache(map_cache_file, nullptr);
    if (load_macho("/usr/lib/dyld", DYLD_AT, &dyld)) die("cannot load dyld");
    fill_commpage(COMMPAGE);
    fill_commpage(COMMPAGE - 0x8000);
}

i32 load_process(const char *path, char **argv, char **envp, Image *out)
{
    Loaded app;
    i32 err = load_macho(path, 0, &app);
    if (err) return err;
    task->platform = app.platform;
    task->dyld_info = dyld.infos;
    u64 size = 8 << 20, stack = vm_map(ARENA_HI - (64 << 20), size, PROT_R | PROT_W, 0, nullptr, 0, 0, 30), sp = stack + size;
    char buf[1100];
    u64 apple[32], r[6];
    u32 ac = 0, ec = 0, pc = 0;
    while (argv[ac]) ac++;
    while (envp[ec]) ec++;
    u64 *argp = malloc((ac + 1) * 8ull), *envs = malloc((ec + 1) * 8ull);
    for (u32 i = 0; i < 6; i++) _rdrand64_step(&r[i]);
#define APPLE(...) (snprintf(buf, sizeof buf, __VA_ARGS__), apple[pc++] = push_str(&sp, buf))
    APPLE("executable_path=%s", path);
    APPLE("pfz=");
    APPLE("stack_guard=0x%llx", r[0] & ~0xFF00ull);
    APPLE("malloc_entropy=0x%llx,0x%llx", r[1], r[2]);
    APPLE("ptr_munge=0x%llx", r[3]);
    APPLE("main_stack=0x%llx,0x%llx,0x%llx,0x%llx", stack + size, size, stack, size);
    APPLE("executable_file=0x%llx,0x%llx", 0x1000005ull, file_id(path));
    APPLE("dyld_file=0x%llx,0x%llx", 0x1000005ull, file_id("/usr/lib/dyld"));
    APPLE("executable_cdhash=%016llx%016llx%08x", r[4], r[5], (u32)r[0]);
    APPLE("executable_boothash=%016llx%016llx%08x", r[5], r[4], (u32)r[1]);
    APPLE("security_config=0x0");
    APPLE("th_port=0x%x", self->port);
    u64 top = sp;
    for (u32 i = ec; i--;) envs[i] = push_str(&sp, envp[i]);
    if (trace && task->pid > 1) envs[ec++] = push_str(&sp, "OS_ACTIVITY_DT_MODE=YES");
    for (u32 i = ac; i--;) argp[i] = push_str(&sp, argv[i]);
    u64 head = (strlen(path) + 8) & ~7ull, n = top - sp;
    lock();
    task->args_size = (u32)(4 + head + n);
    task->args = kalloc(task->args_size);
    memcpy(task->args, &ac, 4);
    strcpy((char *)task->args + 4, path);
    memcpy(task->args + 4 + head, (void *)sp, n);
    unlock();
    sp = (sp & ~15ull) - 16;
    sp -= ((u64)ac + ec + pc + 5) * 8;
    sp &= ~15ull;
    u64 *w = (u64 *)sp;
    *w++ = app.base;
    *w++ = ac;
    memcpy(w, argp, ac * 8), w += ac, *w++ = 0;
    memcpy(w, envs, ec * 8), w += ec, *w++ = 0;
    memcpy(w, apple, pc * 8), w += pc, *w++ = 0;
    free(argp);
    free(envs);
    *out = (Image){dyld.entry, sp, app.base, dyld.base};
    return 0;
}
