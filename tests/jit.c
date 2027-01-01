#include "gen.h"
#include "../src/jit.h"

u64 tick_scale;
u64 mach_ticks(void) { return 0; }
void jit_flush(u64 from, u64 to) { (void)from, (void)to; }
bool jit_tagged(u64 pc) { return pc & 8; }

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

static Block unit;
static Cpu *guest;
static u32 traps;

static u8 *on_retry(Cpu *c)
{
    while (c->pc - unit.pc < unit.hi - unit.pc && !cpu_step(c)) {}
    __builtin_longjmp(home, 1);
}

static LONG CALLBACK on_crash(EXCEPTION_POINTERS *e)
{
    u64 ip = e->ContextRecord->Rip;
    if (ip - (u64)room < (u64)(unit.end - room) && e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) {
        u32 k = unit.n - 1;
        while (k && unit.marks[k] >> 3 > ip - (u64)room) k--;
        jit_context(guest, e->ContextRecord, unit.marks[k] & 7);
        e->ContextRecord->Rax = unit.pc + k * 4;
        e->ContextRecord->Rip = (u64)thunks[T_RETRY];
        traps++;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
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
    guest = c;
    unit.pc = unit.lo = (u64)code;
    unit.hi = unit.pc + n * 4;
    jit_translate(&unit, room);
    jit_constants(c);
    c->host_sp = stack + sizeof stack - 1024;
    c->host_limit = stack + 4096;
    c->pc = unit.pc;
    if (!__builtin_setjmp(home)) ((void (*)(Cpu *, u8 *))thunks[T_ENTER])(c, room);
    __asm__ volatile("" ::: "rbx", "rsi", "rdi", "r12", "r13", "r14", "r15", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

static bool fused(u32 i) { return (i & 0x5F000000) == 0x1F000000 || (i & 0x9F20FC00) == 0x0E20CC00 || (i & 0x8F00B400) == 0x0F001000; }

static bool same(const V *a, const V *b, bool loose)
{
    if (!memcmp(a, b, 16)) return true;
    if (!loose) return false;
    bool d = true, s = true;
    for (u32 k = 0; k < 2; k++) d &= a->d[k] == b->d[k] || (a->g[k] != a->g[k] && b->g[k] != b->g[k]);
    for (u32 k = 0; k < 4; k++) s &= a->s[k] == b->s[k] || (a->f[k] != a->f[k] && b->f[k] != b->f[k]);
    return d || s;
}

static u32 compare(const Cpu *a, const Cpu *b, const u8 *ma, const u8 *mb, bool say)
{
    u32 bad = 0;
    bool loose = false;
    for (u32 k = 0; k < (unit.hi - unit.pc) / 4; k++) loose |= fused(rd32((u8 *)unit.pc + k * 4));
    for (u32 k = 0; k < 32; k++) {
        if (a->x[k] != b->x[k] && ++bad && say) printf(" x%u=%llx want %llx", k, a->x[k], b->x[k]);
        if (!same(&a->v[k], &b->v[k], loose) && ++bad && say) printf(" v%u=%016llx%016llx want %016llx%016llx", k, a->v[k].d[1], a->v[k].d[0], b->v[k].d[1], b->v[k].d[0]);
    }
    if (a->nzcv != b->nzcv && ++bad && say) printf(" nzcv=%x want %x", a->nzcv, b->nzcv);
    if (a->ex_addr != b->ex_addr && ++bad && say) printf(" exclusive %llx want %llx", a->ex_addr, b->ex_addr);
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

enum { HEAP = 1 << 18 };

static u32 pointer(void) { return (u32)(rnd() % 9) * 3; }
static u32 value(void)
{
    u32 r = (u32)rnd() % 31;
    return r % 3 == 0 || r == 25 || r == 26 ? 31 : r;
}

static u32 memory_insn(void)
{
    static const u32 forms[] = {0x38000000, 0x38000400, 0x38000C00, 0x38200800, 0x39000000, 0x28800000, 0x29000000, 0x29800000, 0x3C000000, 0x3C000400, 0x3C200800, 0x3D000000, 0x2C800000, 0x2D000000, 0x2D800000, 0x18000000, 0x1C000000, 0x38200000, 0x38208000, 0x08A07C00, 0x08DFFC00, 0x089FFC00, 0x085F7C00, 0x08007C00, 0x48207C00, 0xD5033F5F};
    for (;;) {
        u32 f = forms[rnd() % countof(forms)], r = (u32)rnd(), i = f | (r & 0xC0400000) | pointer() << 5 | value();
        bool pair = (f & 0x3A000000) == 0x28000000, v = f >> 26 & 1;
        if (f == 0xD5033F5F) return f;
        if (f == 0x48207C00) return f | pointer() << 5 | (4 + 6 * (r & 3)) << 16 | (r >> 8 & 15) << 1 | (r & 0x408000);
        if (f == 0x085F7C00 || f == 0x08007C00) return f | (r & 0xC0008000) | pointer() << 5 | value() | (f == 0x08007C00 ? value() : 31) << 16;
        if (pair) i |= value() << 10 | (r & 0x3F8000);
        else if (f == 0x38200800 || f == 0x3C200800) i |= 26 << 16 | (r & 0x800000) | 3 << 13 | (r & 0x1000);
        else if (f == 0x39000000 || f == 0x3D000000) i |= (r & 0x3FC00) | (r & 0x800000);
        else if (f == 0x18000000 || f == 0x1C000000) i = f | (r & 0xC0000000) | (u32)(rnd() % 8 + 40) << 5 | value();
        else if (f == 0x38200000 || f == 0x38208000) i = (i & ~0x400000u) | value() << 16 | (r & 0xC00000) | (f == 0x38200000 ? (r & 0x7000) : 0);
        else if (f == 0x08A07C00) i |= value() << 16;
        else if (f == 0x08DFFC00 || f == 0x089FFC00) i = f | (r & 0xC0000000) | pointer() << 5 | value();
        else i |= (r & 0x1FF000) | (r & 0x800000);
        if (v && !pair && i >> 23 & 1 && i >> 30) continue;
        if (pair && i >> 30 == 3) continue;
        if (pair && !v && i >> 30 == 1) continue;
        if (!v && !pair && (i & 0x3A000000) == 0x38000000 && i >> 23 & 1 && i >> 22 & 1 && i >> 30 > 1) continue;
        if (i >> 22 & 1 && !(r >> 8 & 7) && !v && (f == 0x29000000 || f == 0x39000000)) i = (i & ~31u) | (i >> 5 & 31);
        if (i >> 22 & 1 && pair && (i & 31) == (i >> 10 & 31)) continue;
        return i;
    }
}

static u32 value_insn(void)
{
    for (;;) {
        u32 r = (u32)rnd(), i = r >> 28 < 6 ? cond_user((u32)rnd()) : make_insn(&patterns[rnd() % PATTERNS]), c = i >> 25 & 15;
        if (c == 4 || c == 6 || c == 12 || c == 14 || (c >> 1) == 5) continue;
        bool fp = c == 7 || c == 15, sp = c == 8 || c == 9;
        if (fp && (i & 0x7E000000) != 0x1E000000 && (i & 0x9FE08400) != 0x0E000400) return i;
        u32 rd = i & 31;
        if (rd == 31 && sp) continue;
        if (rd % 3 == 0 || rd == 25 || rd == 26 || rd == 31) i = (i & ~31u) | 1;
        return i;
    }
}

static u32 make_program(u32 *code, u32 n)
{
    u32 k = 0;
    for (; k < n; k++) {
        u32 r = (u32)rnd(), skip = r >> 8 & 3;
        switch (r & 7) {
        case 0: code[k] = k + skip + 1 > n ? 0xD503201F : 0x54000000 | (skip + 1) << 5 | (r >> 12 & 15); break;
        case 1: code[k] = k + skip + 1 > n ? 0xD503201F : (r & 0x81000000) | (r >> 11 & 1 ? 0x34000000 | (skip + 1) << 5 : 0x36000000 | (r & 0xF80000) | (skip + 1) << 5) | value(); break;
        case 2: case 3: case 4: code[k] = memory_insn(); break;
        default: code[k] = value_insn();
        }
    }
    code[k] = (rnd() & 1 ? 0xD1000400 : 0xF1000400) | 25 << 5 | 25, k++;
    code[k] = (code[k - 1] >> 29 & 1 ? 0x54000001 : 0xB5000019) | (u32)(-(i32)k & 0x7FFFF) << 5, k++;
    for (u32 j = k; j < 200; j++) code[j] = (u32)rnd();
    return k;
}

static int programs(u32 *code, u32 length, u32 rounds, u32 show)
{
    u8 *mem = VirtualAlloc(nullptr, HEAP * 3, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), *first = mem + HEAP, *want = first + HEAP;
    u32 bad = 0, ran = 0;
    for (u32 t = 0; t < rounds; t++) {
        rng = 0x9E3779B97F4A7C15ull * (t + 1);
        u32 n = make_program(code, 1 + (u32)rnd() % length);
        Regs in;
        make_state(&patterns[PATTERNS - 1], &in, mem + HEAP / 2);
        Cpu a = {.pc = (u64)code, .nzcv = (u32)in.nzcv, .ex_addr = ~0ull}, b;
        memcpy(a.x, in.x, sizeof a.x);
        memcpy(a.v, in.v, sizeof a.v);
        for (u32 k = 0; k < 27; k += 3) a.x[k] = (u64)mem + HEAP / 2 + 512 + (rnd() & 1023);
        a.x[25] = 1 + rnd() % 3;
        a.x[26] = rnd() & 63;
        a.x[31] = (u64)mem + HEAP / 2;
        b = a;
        memcpy(first, mem, HEAP);
        bool ok = true;
        while (ok && a.pc != (u64)(code + n)) ok = sane(&a, 0);
        if (ok) {
            memcpy(want, mem, HEAP);
            memcpy(mem, first, HEAP);
            run(&b, code, n);
            ran++;
            u32 d = compare(&b, &a, mem, want, false) + !!memcmp(mem, want, HEAP);
            if (d && bad++ < show) {
                printf("program %u:", t);
                for (u32 k = 0; k < n; k++) printf(" %08x", code[k]);
                compare(&b, &a, mem, want, true);
                putchar('\n');
            }
        }
        memset(mem, 0, HEAP);
    }
    printf("%u programs, %u differ\n", ran, bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    u32 length = argc > 1 ? (u32)atoi(argv[1]) : 1, rounds = argc > 2 ? (u32)atoi(argv[2]) : 200, show = argc > 3 ? (u32)atoi(argv[3]) : 2;
    static __declspec(align(64)) u8 mem[MEM_SIZE], first[MEM_SIZE], want[MEM_SIZE];
    room = VirtualAlloc((void *)0x5D0000000000, 1 << 21, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    AddVectoredExceptionHandler(1, on_crash);
    u8 *(*const fn[THUNKS])(Cpu *) = {[T_STEP] = on_step, [T_LINK] = on_link, [T_RETRY] = on_retry};
    u32 *code = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    room = (u8 *)(((u64)jit_thunks(room, fn) + 63) & ~63ull);
    if (argc > 4) return programs(code, length, rounds, show);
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
