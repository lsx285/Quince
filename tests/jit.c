#include "gen.h"
#include "../src/jit.h"

u64 mach_time(void) { return 0; }

static void *home[5];
static u32 steps;
static u8 *room;

static u8 *on_link(Cpu *c)
{
    (void)c;
    __builtin_longjmp(home, 1);
}

static u8 *on_step(Cpu *c)
{
    steps++;
    if (cpu_step(c)) __builtin_longjmp(home, 1);
    return nullptr;
}

static LONG CALLBACK on_crash(EXCEPTION_POINTERS *e)
{
    u64 ip = e->ContextRecord->Rip;
    if (ip - (u64)room > 1 << 20) {
        if (0) fprintf(stderr, "%lx rva %llx address %llx\n", e->ExceptionRecord->ExceptionCode, ip - (u64)GetModuleHandleW(nullptr), e->ExceptionRecord->ExceptionInformation[1]);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    printf("crash %lx at %llx, unit %llx, address %llx\n", e->ExceptionRecord->ExceptionCode, ip, (u64)room, e->ExceptionRecord->ExceptionInformation[1]);
    for (u8 *at = room; at < (u8 *)ip + 16; at++) printf("%02x ", *at);
    putchar('\n');
    exit(1);
}

static __declspec(noinline) void run(Cpu *c, u32 *code, u32 n)
{
    static __declspec(align(16)) u8 stack[1 << 16];
    static Block b;
    b.pc = b.lo = (u64)code;
    b.hi = b.pc + n * 4;
    jit_translate(&b, room);
    jit_constants(c);
    c->host_sp = stack + sizeof stack - 1024;
    c->host_limit = stack + 4096;
    c->pc = b.pc;
    if (!__builtin_setjmp(home)) ((void (*)(Cpu *, u8 *))thunks[T_ENTER])(c, room);
    __asm__ volatile("" ::: "rbx", "rsi", "rdi", "r12", "r13", "r14", "r15", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

static u32 compare(const Cpu *a, const Cpu *b, const u8 *ma, const u8 *mb, bool say)
{
    u32 bad = 0;
    for (u32 k = 0; k < 32; k++) {
        if (a->x[k] != b->x[k] && ++bad && say) printf(" x%u=%llx want %llx", k, a->x[k], b->x[k]);
        if (memcmp(&a->v[k], &b->v[k], 16) && ++bad && say) printf(" v%u=%016llx%016llx want %016llx%016llx", k, a->v[k].d[1], a->v[k].d[0], b->v[k].d[1], b->v[k].d[0]);
    }
    if (a->nzcv != b->nzcv && ++bad && say) printf(" nzcv=%x want %x", a->nzcv, b->nzcv);
    if (memcmp(ma, mb, MEM_SIZE) && ++bad && say) printf(" memory");
    return bad;
}

static bool sane(Cpu *c, u32 i)
{
    __try {
        return cpu_step(c) == STOP_NONE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static u32 cond_user(u32 r)
{
    u32 cond = r >> 8 & 15, rd = r & 31, rn = r >> 16 & 31, rm = r >> 21 & 31;
    if (rd == 31) rd = 3;
    switch (r >> 12 & 7) {
    case 0: return 0x9A800000 | rm << 16 | cond << 12 | rn << 5 | rd;
    case 1: return 0x1A800400 | rm << 16 | cond << 12 | rn << 5 | rd;
    case 2: return 0xDA800000 | rm << 16 | cond << 12 | rn << 5 | rd;
    case 3: return 0x9A9F07E0 | cond << 12 | rd;
    case 4: return 0xFA400000 | rm << 16 | cond << 12 | rn << 5 | (r >> 24 & 15);
    case 5: return 0x9A000000 | rm << 16 | rn << 5 | rd;
    case 6: return 0xBA400800 | rm << 16 | cond << 12 | rn << 5 | (r >> 24 & 15);
    default: return 0x1E600C00 | rm << 16 | cond << 12 | rn << 5 | rd;
    }
}

int main(int argc, char **argv)
{
    u32 length = argc > 1 ? (u32)atoi(argv[1]) : 1, rounds = argc > 2 ? (u32)atoi(argv[2]) : 200, show = argc > 3 ? (u32)atoi(argv[3]) : 2;
    static __declspec(align(64)) u8 mem[MEM_SIZE], first[MEM_SIZE], want[MEM_SIZE];
    room = VirtualAlloc((void *)0x5D0000000000, 1 << 21, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    AddVectoredExceptionHandler(1, on_crash);
    u8 *(*const fn[THUNKS])(Cpu *) = {[T_STEP] = on_step, [T_LINK] = on_link};
    u32 *code = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    room = (u8 *)(((u64)jit_thunks(room, fn) + 63) & ~63ull);
    u32 bad_total = 0, run_total = 0, native = 0;
    for (u32 p = 0; p < PATTERNS; p++) {
        u32 bad = 0, ran = 0, slow = 0;
        for (u32 t = 0; t < rounds; t++) {
            Regs in;
            rng = 0x9E3779B97F4A7C15ull * (t + 1 + (u64)p * 7919);
            u32 n = 0, insn = make_insn(&patterns[p]);
            make_state(&patterns[p], &in, mem);
            code[n++] = memory_offset_fix(insn, &in);
            bool memory = patterns[p].kind == MEM;
            while (n < length) {
                const Pattern *q = &patterns[rnd() % PATTERNS];
                u32 more = rnd() & 1 ? cond_user((u32)rnd()) : make_insn(q);
                if (q->kind == MEM && !((more >> 25 & 15) == 13)) continue;
                code[n++] = more;
            }
            if (memory) in.x[1] = (u64)mem + MEM_BASE;
            Cpu a = {.pc = (u64)code, .nzcv = (u32)in.nzcv, .ex_addr = ~0ull}, b;
            memcpy(a.x, in.x, sizeof a.x);
            memcpy(a.v, in.v, sizeof a.v);
            b = a;
            memcpy(first, mem, MEM_SIZE);
            bool ok = true;
            for (u32 k = 0; k < n && ok; k++) ok = sane(&a, code[k]);
            if (!ok) continue;
            memcpy(want, mem, MEM_SIZE);
            memcpy(mem, first, MEM_SIZE);
            steps = 0;
            run(&b, code, n);
            ran++;
            slow += steps;
            if (!compare(&b, &a, mem, want, false)) continue;
            if (bad++ < show) {
                printf("  %s:", patterns[p].name);
                for (u32 k = 0; k < n; k++) printf(" %08x", code[k]);
                printf(" nzcv %x", b.nzcv);
                compare(&b, &a, mem, want, true);
                putchar('\n');
            }
        }
        run_total += ran;
        bad_total += bad;
        native += ran > slow;
        if (show > 9 && slow * 2 > ran * length) printf("  interpreted: %s\n", patterns[p].name);
        if (bad) printf("%-24s %u of %u differ\n", patterns[p].name, bad, ran);
    }
    printf("%u sequences of %u, %u differ, %u of %u patterns native\n", run_total, length, bad_total, native, (u32)PATTERNS);
    return bad_total != 0;
}
