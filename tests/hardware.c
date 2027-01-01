#include "gen.h"
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

static sigjmp_buf out;
static void on_signal(int s) { siglongjmp(out, s); }

void run_one(Regs *r, const void *code);
__asm__(
    ".globl _run_one\n.p2align 2\n_run_one:\n"
    "sub sp, sp, #176\n stp x19, x20, [sp]\n stp x21, x22, [sp, #16]\n stp x23, x24, [sp, #32]\n stp x25, x26, [sp, #48]\n stp x27, x28, [sp, #64]\n stp x29, x30, [sp, #80]\n"
    "stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n"
    "mov x28, x0\n mov x30, x1\n ldr x0, [x28, #256]\n lsl x0, x0, #28\n msr nzcv, x0\n msr fpsr, xzr\n"
    "add x0, x28, #272\n"
    "ld1 {v0.2d-v3.2d}, [x0], #64\n ld1 {v4.2d-v7.2d}, [x0], #64\n ld1 {v8.2d-v11.2d}, [x0], #64\n ld1 {v12.2d-v15.2d}, [x0], #64\n"
    "ld1 {v16.2d-v19.2d}, [x0], #64\n ld1 {v20.2d-v23.2d}, [x0], #64\n ld1 {v24.2d-v27.2d}, [x0], #64\n ld1 {v28.2d-v31.2d}, [x0], #64\n"
    "ldp x0, x1, [x28]\n ldp x2, x3, [x28, #16]\n ldp x4, x5, [x28, #32]\n ldp x6, x7, [x28, #48]\n ldp x8, x9, [x28, #64]\n ldp x10, x11, [x28, #80]\n"
    "ldp x12, x13, [x28, #96]\n ldp x14, x15, [x28, #112]\n ldp x16, x17, [x28, #128]\n ldr x19, [x28, #152]\n ldp x20, x21, [x28, #160]\n ldp x22, x23, [x28, #176]\n"
    "ldp x24, x25, [x28, #192]\n ldp x26, x27, [x28, #208]\n"
    "blr x30\n"
    "stp x0, x1, [x28]\n stp x2, x3, [x28, #16]\n stp x4, x5, [x28, #32]\n stp x6, x7, [x28, #48]\n stp x8, x9, [x28, #64]\n stp x10, x11, [x28, #80]\n"
    "stp x12, x13, [x28, #96]\n stp x14, x15, [x28, #112]\n stp x16, x17, [x28, #128]\n str x19, [x28, #152]\n stp x20, x21, [x28, #160]\n stp x22, x23, [x28, #176]\n"
    "stp x24, x25, [x28, #192]\n stp x26, x27, [x28, #208]\n"
    "mrs x0, nzcv\n lsr x0, x0, #28\n str x0, [x28, #256]\n mrs x0, fpsr\n str x0, [x28, #264]\n"
    "add x0, x28, #272\n"
    "st1 {v0.2d-v3.2d}, [x0], #64\n st1 {v4.2d-v7.2d}, [x0], #64\n st1 {v8.2d-v11.2d}, [x0], #64\n st1 {v12.2d-v15.2d}, [x0], #64\n"
    "st1 {v16.2d-v19.2d}, [x0], #64\n st1 {v20.2d-v23.2d}, [x0], #64\n st1 {v24.2d-v27.2d}, [x0], #64\n st1 {v28.2d-v31.2d}, [x0], #64\n"
    "ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n ldp d14, d15, [sp, #144]\n"
    "ldp x19, x20, [sp]\n ldp x21, x22, [sp, #16]\n ldp x23, x24, [sp, #32]\n ldp x25, x26, [sp, #48]\n ldp x27, x28, [sp, #64]\n ldp x29, x30, [sp, #80]\n"
    "add sp, sp, #176\n ret\n");

int main(int argc, char **argv)
{
    FILE *f = fopen(argc > 1 ? argv[1] : "vectors.bin", "wb");
    uint32_t total = PATTERNS * PER_PATTERN, *code = mmap(0, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    _Alignas(64) static uint8_t mem[MEM_SIZE], was[MEM_SIZE];
    if (code == MAP_FAILED || !f) return perror("setup"), 1;
    signal(SIGILL, on_signal);
    signal(SIGBUS, on_signal);
    signal(SIGSEGV, on_signal);
    uint32_t undef = 0;
    for (uint32_t t = 0; t < total; t++) {
        const Pattern *p = &patterns[t / PER_PATTERN];
        _Alignas(16) Regs in, r;
        rng = 0x9E3779B97F4A7C15ull * (t + 1);
        uint32_t insn = make_insn(p);
        make_state(p, &in, mem);
        insn = memory_offset_fix(insn, &in);
        memcpy(was, mem, MEM_SIZE);
        r = in;
        if (p->kind == MEM) r.x[1] = (uint64_t)mem + MEM_BASE;
        uint32_t *at = code + (t & 65535) * 2;
        pthread_jit_write_protect_np(0);
        at[0] = insn;
        at[1] = 0xD65F03C0;
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(at, 8);
        int sig = sigsetjmp(out, 1);
        if (!sig) run_one(&r, at);
        uint8_t head[6] = {(uint8_t)sig};
        memcpy(head + 1, &insn, 4);
        if (sig) {
            undef++;
            fwrite(head, 1, 6, f);
            continue;
        }
        if (p->kind == MEM) {
            r.x[1] -= (uint64_t)mem;
            in.x[1] = MEM_BASE;
        }
        uint64_t *a = (uint64_t *)&in, *b = (uint64_t *)&r, *ma = (uint64_t *)was, *mb = (uint64_t *)mem;
        uint8_t n = 0;
        for (uint32_t k = 0; k < sizeof r / 8; k++) n += a[k] != b[k];
        for (uint32_t k = 0; k < MEM_SIZE / 8; k++) n += ma[k] != mb[k];
        head[5] = n;
        fwrite(head, 1, 6, f);
        for (uint32_t k = 0; k < (sizeof r + MEM_SIZE) / 8; k++) {
            uint32_t m = k - sizeof r / 8;
            uint64_t o = k < sizeof r / 8 ? a[k] : ma[m], v = k < sizeof r / 8 ? b[k] : mb[m];
            uint16_t slot = (uint16_t)k;
            if (o != v) fwrite(&slot, 2, 1, f), fwrite(&v, 8, 1, f);
        }
    }
    fclose(f);
    printf("%u tests, %u faulting\n", total, undef);
}
