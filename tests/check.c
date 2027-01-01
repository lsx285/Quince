#include "gen.h"
#include "../src/jit.h"

u64 mach_ticks(void) { return 0; }
void jit_flush(u64 from, u64 to) { (void)from, (void)to; }

static i32 guard(EXCEPTION_POINTERS *e)
{
    (void)e;
    return EXCEPTION_EXECUTE_HANDLER;
}

static bool step(Cpu *c)
{
    __try {
        return cpu_step(c) == STOP_NONE;
    } __except (guard(GetExceptionInformation())) {
        return false;
    }
}

int main(int argc, char **argv)
{
    FILE *f = fopen(argc > 1 ? argv[1] : "vectors.bin", "rb");
    if (!f) return 1;
    static __declspec(align(64)) u8 mem[MEM_SIZE], want_mem[MEM_SIZE];
    static u32 code[2];
    u32 bad_total = 0, run = 0;
    for (u32 p = 0; p < PATTERNS; p++) {
        u32 bad = 0, miss = 0, wrong_reg = 0, faults = 0;
        for (u32 t = p * PER_PATTERN; t < (p + 1) * PER_PATTERN; t++) {
            Regs in, want;
            rng = 0x9E3779B97F4A7C15ull * (t + 1);
            u32 insn = make_insn(&patterns[p]);
            make_state(&patterns[p], &in, mem);
            insn = memory_offset_fix(insn, &in);
            u8 head[6];
            if (fread(head, 1, 6, f) != 6 || rd32(head + 1) != insn) die("vector file does not match at test %u", t);
            if (head[0]) {
                faults++;
                continue;
            }
            if (patterns[p].kind == MEM) in.x[1] = MEM_BASE;
            want = in;
            memcpy(want_mem, mem, MEM_SIZE);
            for (u32 k = 0; k < head[5]; k++) {
                u16 slot;
                u64 v;
                fread(&slot, 2, 1, f);
                fread(&v, 8, 1, f);
                if (slot < sizeof in / 8) ((u64 *)&want)[slot] = v;
                else ((u64 *)want_mem)[slot - sizeof in / 8] = v;
            }
            Cpu c = {.pc = (u64)code, .nzcv = (u32)in.nzcv, .ex_addr = ~0ull};
            memcpy(c.x, in.x, sizeof c.x);
            memcpy(c.v, in.v, sizeof c.v);
            if (patterns[p].kind == MEM) c.x[1] += (u64)mem;
            code[0] = insn;
            bool ok = step(&c);
            if (patterns[p].kind == MEM) c.x[1] -= (u64)mem;
            run++;
            bool same = ok && c.nzcv == want.nzcv && !memcmp(c.x, want.x, 18 * 8) && !memcmp(c.x + 19, want.x + 19, 9 * 8) && !memcmp(c.v, want.v, sizeof c.v)
                     && !memcmp(mem, want_mem, MEM_SIZE) && (c.fpsr >> 27 & 1) == (want.fpsr >> 27 & 1);
            if (same) continue;
            if (!ok) miss++;
            else wrong_reg++;
            if (bad++ < 3) {
                printf("  %08x %s", insn, ok ? "" : "not executed");
                if (ok) {
                    for (u32 k = 0; k < 32; k++) {
                        if (k != 18 && k < 28 && c.x[k] != want.x[k]) printf(" x%u=%llx want %llx", k, c.x[k], want.x[k]);
                        if (memcmp(&c.v[k], want.v[k], 16)) printf(" v%u=%016llx%016llx want %016llx%016llx (n %016llx%016llx m %016llx%016llx)", k, c.v[k].d[1], c.v[k].d[0], want.v[k][1], want.v[k][0],
                            in.v[insn >> 5 & 31][1], in.v[insn >> 5 & 31][0], in.v[insn >> 16 & 31][1], in.v[insn >> 16 & 31][0]);
                    }
                    if (c.nzcv != want.nzcv) printf(" nzcv=%x want %llx", c.nzcv, want.nzcv);
                    if (memcmp(mem, want_mem, MEM_SIZE)) printf(" memory");
                    if ((c.fpsr ^ want.fpsr) >> 27 & 1) printf(" qc=%u", c.fpsr >> 27 & 1);
                }
                putchar('\n');
            }
        }
        if (bad) printf("%-20s %u bad: %u not executed, %u wrong\n", patterns[p].name, bad, miss, wrong_reg);
        if (faults == PER_PATTERN) printf("%-20s never ran on hardware\n", patterns[p].name);
        bad_total += bad;
    }
    printf("%u executed, %u bad\n", run, bad_total);
    return bad_total != 0;
}
