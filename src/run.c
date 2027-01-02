#include "file.h"
#include "jit.h"
#include <stdarg.h>

bool trace;
static const char *const names[] = {
#include "sysnames.inc"
};

const char *call_name(u32 n) { return n < countof(names) && names[n] ? names[n] : "?"; }

void tracef(const char *fmt, ...)
{
    char b[2048];
    int k = trace && *fmt == '[' && self ? snprintf(b, sizeof b, "%llu.%llu ", mach_time() / 1000, self->tid) : 0;
    va_list a;
    va_start(a, fmt);
    int n = k + vsnprintf(b + k, sizeof b - (size_t)k, fmt, a);
    va_end(a);
    DWORD done;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, (DWORD)min(n, (int)sizeof b - 1), &done, nullptr);
}

static void dump_frame(const char *label, u64 at)
{
    static thread_local u64 last;
    char name[512];
    u64 notes = symbol(at, name, sizeof name);
    tracef("%s%016llx  %s\n", label, at, name);
    for (u32 i = 0; notes && notes != last && i < 2; i++) {
        const char *s = crash_note(notes, i);
        if (s) tracef("    %.1000s\n", s);
    }
    last = notes;
}

void dump(const Cpu *c)
{
    for (u32 i = 0; i < 32; i++) tracef("%s%-2u %016llx%s", i == 31 ? "sp" : "x", i, c->x[i], i % 4 == 3 ? "\n" : "  ");
    tracef("nzcv %x\n", c->nzcv);
    dump_frame("pc  ", c->pc);
    dump_frame("lr  ", c->x[30]);
    u64 fp = c->x[29];
    for (u32 i = 0; i < 24 && fp > ARENA_LO && !(fp & 15); i++) {
        Region r;
        if (!vm_query(fp, &r) || r.start > fp) break;
        u64 back = ((u64 *)fp)[1] & 0xFFFFFFFFFF;
        dump_frame("  ", back);
        fp = *(u64 *)fp;
    }
}

static thread_local volatile bool in_call;

static Ret guarded(Cpu *c, i64 n, const u64 *a)
{
    Ret r;
    in_call = self->calling = true;
    __try {
        r = n < 0 ? (Ret){mach_trap(c, (u32)-n, a)} : bsd_call(c, (u32)n, a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        unlock_if_held();
        r = (Ret){KERN_INVALID_ADDRESS, .err = EFAULT};
    }
    in_call = self->calling = false;
    return r;
}

static bool replaced(void)
{
    bool done = self->restated;
    self->restated = false;
    return done;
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
    if (!n) n = (i64)a[0], memmove(a, c->x + 1, 56);
    self->number = (i32)n, memcpy(self->call, a, sizeof self->call);
    if (n < 0) {
        if (n == -3) {
            c->x[0] = mach_ticks();
            return;
        }
        u64 v = guarded(c, n, a).v0;
        if (!replaced()) c->x[0] = v;
        if (trace) tracef("[%u] trap %lld(%llx, %llx, %llx, %llx) = %llx\n", task->pid, -n, a[0], a[1], a[2], a[3], c->x[0]);
        return;
    }
    c->arg0 = c->x[0];
    c->arg1 = c->x[1];
    c->flags0 = c->nzcv;
    Ret r = guarded(c, n, a);
    if (trace) {
        bool path = n == 5 || n == 33 || n == 58 || n == 338 || n == 340 || n == 220 || n == 274;
        tracef("[%u] %s(%llx%s%s%s, %llx, %llx, %llx) = %llx err %d\n", task->pid, call_name((u32)n), a[0], path ? " \"" : "", path ? (char *)a[0] : "", path ? "\"" : "", a[1], a[2], a[3], r.v0, r.err);
    }
    if (replaced() || r.err == -1) return;
    c->interrupted = r.err == EINTR;
    if (r.err) {
        c->x[0] = (u64)r.err;
        c->nzcv |= FC;
    } else {
        c->x[0] = r.v0;
        c->x[1] = r.v1;
        c->nzcv &= ~FC;
    }
}

static thread_local Cpu *current;

static thread_local volatile bool probing;

static void guest_trap(Cpu *c, u64 at)
{
    Region r;
    bool mapped = vm_query(at, &r) && r.start <= at;
    c->fault = at;
    c->irq = 1;
    trap_set(1, mapped ? 2 : 1, at, mapped ? 10 : 11);
}

void cpu_try(Cpu *c)
{
    static u32 (*volatile step)(Cpu *) = cpu_step;
    probing = true;
    u64 at;
    __try {
        step(c);
    } __except (at = GetExceptionInformation()->ExceptionRecord->ExceptionInformation[1], EXCEPTION_EXECUTE_HANDLER) {
        guest_trap(c, at);
    }
    probing = false;
}

static void stop_event(Cpu *c)
{
    if (c->stop == STOP_SVC) {
        call(c);
        files_release();
    } else if (c->stop) {
        bool brk = c->stop == STOP_BRK;
        if (!task->tracer) tracef("[%u] %s: %s at %llx (%08x)\n", task->pid, task->path, brk ? "breakpoint" : "undefined instruction", c->pc, *(u32 *)c->pc);
        if (task->pid == 1) dump(c), task_exit(5);
        trap_set(brk ? 6 : 2, 1, brk ? c->pc : *(u32 *)c->pc, brk ? 5 : 4);
    }
    c->stop = c->irq = 0;
}

void cpu_event(Cpu *c)
{
    stop_event(c);
    for (;;) {
        if (self->trap) trap_raise();
        if (signal_due(self) || on_hold(self)) signal_deliver(c);
        if (!self->step) break;
        cpu_try(c);
        bool trapped = self->trap || (c->stop && c->stop != STOP_SVC);
        stop_event(c);
        if (!trapped) trap_set(6, 1, 0, 5);
    }
    c->interrupted = false;
}

void run(Cpu *c)
{
    current = c;
    self->cpu = (u64)c;
    if (on_hold(self)) c->irq = 1;
    jit_run(c);
}

static LONG CALLBACK on_crash(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (jit_fault(e, current)) return EXCEPTION_CONTINUE_EXECUTION;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && r->ExceptionCode != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
    if (probing && r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if (in_call && r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->ExceptionInformation[1] < GUEST_HI) {
        tracef("[%u] bad pointer %llx in call %d, host %llx\n", task->pid, r->ExceptionInformation[1], self->number, (u64)r->ExceptionAddress - (u64)GetModuleHandleW(nullptr));
        return EXCEPTION_CONTINUE_SEARCH;
    }
    tracef("[%u] %s: fault %lx at %llx, host %llx\n", task ? task->pid : 0, task ? task->path : "", r->ExceptionCode, r->ExceptionInformation[1], (u64)r->ExceptionAddress - (u64)GetModuleHandleW(nullptr));
    if (current) dump(current);
    if (self) unlock_if_held(), task_exit(11);
    TerminateProcess(GetCurrentProcess(), 139);
    return EXCEPTION_CONTINUE_SEARCH;
}

void watch_crashes(void) { AddVectoredExceptionHandler(0, on_crash); }

