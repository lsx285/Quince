#include "file.h"
#include <stdarg.h>

bool trace;
static const char *const names[] = {
#include "sysnames.inc"
};

const char *call_name(u32 n) { return n < countof(names) && names[n] ? names[n] : "?"; }

void tracef(const char *fmt, ...)
{
    char b[2048];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    DWORD done;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, (DWORD)min(n, (int)sizeof b - 1), &done, nullptr);
}

void dump(const Cpu *c)
{
    for (u32 i = 0; i < 32; i++) tracef("%s%-2u %016llx%s", i == 31 ? "sp" : "x", i, c->x[i], i % 4 == 3 ? "\n" : "  ");
    char name[512];
    symbol(c->pc, name, sizeof name);
    tracef("pc  %016llx  nzcv %x  %s\n", c->pc, c->nzcv, name);
    symbol(c->x[30], name, sizeof name);
    tracef("lr  %016llx  %s\n", c->x[30], name);
    u64 fp = c->x[29];
    for (u32 i = 0; i < 24 && fp > ARENA_LO && !(fp & 15); i++) {
        Region r;
        if (!vm_query(fp, &r) || r.start > fp) break;
        u64 back = ((u64 *)fp)[1] & 0xFFFFFFFFFF;
        symbol(back, name, sizeof name);
        tracef("  %016llx  %s\n", back, name);
        fp = *(u64 *)fp;
    }
}

static void call(Cpu *c)
{
    i64 n = (i32)c->x[16];
    u64 a[8];
    memcpy(a, c->x, sizeof a);
    if (n == (i32)0x80000000) {
        if (c->x[3] == 2) c->tpidrro = c->x[0];
        else if (c->x[3] == 3) c->x[0] = c->tpidrro;
        return;
    }
    if (n < 0) {
        if (n == -3) {
            c->x[0] = mach_time();
            return;
        }
        c->x[0] = mach_trap(c, (u32)-n, a);
        if (trace) tracef("[%u] trap %lld(%llx, %llx, %llx, %llx) = %llx\n", task->pid, -n, a[0], a[1], a[2], a[3], c->x[0]);
        return;
    }
    if (!n) n = (i64)a[0], memmove(a, c->x + 1, 56);
    Ret r = bsd_call(c, (u32)n, a);
    if (trace) {
        bool path = n == 5 || n == 33 || n == 58 || n == 338 || n == 340 || n == 220 || n == 274;
        tracef("[%u] %s(%llx%s%s%s, %llx, %llx, %llx) = %llx err %d\n", task->pid, call_name((u32)n), a[0], path ? " \"" : "", path ? (char *)a[0] : "", path ? "\"" : "", a[1], a[2], a[3], r.v0, r.err);
    }
    if (r.err) {
        c->x[0] = (u64)r.err;
        c->nzcv |= FC;
    } else {
        c->x[0] = r.v0;
        c->x[1] = r.v1;
        c->nzcv &= ~FC;
    }
}

void run(Cpu *c)
{
    for (;;) {
        c->stop = 0;
        while (!cpu_step(c));
        if (c->stop == STOP_SVC) {
            call(c);
            continue;
        }
        tracef("%s at %llx (%08x)\n", c->stop == STOP_BRK ? "breakpoint" : "undefined instruction", c->pc, *(u32 *)c->pc);
        dump(c);
        TerminateProcess(GetCurrentProcess(), c->stop == STOP_BRK ? 133 : 132);
    }
}

static thread_local Cpu *current;

static LONG CALLBACK crash(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && r->ExceptionCode != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
    tracef("fault %lx at %llx, host %p\n", r->ExceptionCode, r->ExceptionInformation[1], r->ExceptionAddress);
    if (current) dump(current);
    TerminateProcess(GetCurrentProcess(), 139);
    return EXCEPTION_CONTINUE_SEARCH;
}

int run_program(const wchar_t *dir, int argc, char **argv)
{
    static Cpu c;
    char *env[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/Users/quince", "USER=quince", "TMPDIR=/tmp/", "TERM=xterm-256color", "LANG=en_US.UTF-8", nullptr, nullptr};
    char extra[1024];
    if (GetEnvironmentVariableA("QUINCE_ENV", extra, sizeof extra)) env[6] = extra;
    trace = GetEnvironmentVariableW(L"QUINCE_TRACE", nullptr, 0);
    (void)argc;
    AddVectoredExceptionHandler(1, crash);
    vm_init();
    vfs_init(dir);
    Image im;
    kernel_init(argv[0]);
    files_init();
    load_process(argv[0], argv, env, &im);
    c.pc = im.entry;
    c.x[31] = im.sp;
    current = &c;
    run(&c);
    return 0;
}
