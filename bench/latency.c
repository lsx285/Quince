#include <intrin.h>
#include <stdio.h>
#include <windows.h>

static __declspec(align(64)) unsigned char mem[256];

#define REPS 2000
#define CASE(tag, name, n, body) \
    static __declspec(noinline) void f##tag(void) { \
        __asm__ volatile("mov $" "2000" ", %%r11d\n mov $3, %%eax\n mov $5, %%ecx\n mov $7, %%edx\n mov $9, %%r8d\n mov %0, %%r9\n .p2align 5\n 1:\n .rept 32\n" body "\n .endr\n dec %%r11d\n jnz 1b" \
            :: "r"(mem + 64) : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "cc", "memory"); }
#define LIST(X) \
    X(0, "xor r,r chain (1 cycle)", 1, "xor %%r8, %%rax") \
    X(1, "add r,imm chain", 1, "add $3, %%rax") \
    X(2, "lea base+index*s+disp chain", 1, "lea 8(%%rax,%%r8,4), %%rax") \
    X(3, "mov r,r + xor", 1, "mov %%rax, %%r10\n xor %%r8, %%r10\n mov %%r10, %%rax") \
    X(4, "store + load same addr chain", 1, "mov %%rax, 8(%%r9)\n mov 8(%%r9), %%rax") \
    X(5, "xor [m],r rmw chain", 1, "xor %%r8, 8(%%r9)") \
    X(6, "movups store + load chain", 1, "movups %%xmm0, 16(%%r9)\n movups 16(%%r9), %%xmm0") \
    X(7, "flags save, cmc lahf seto pext", 1, "cmp %%r8, %%rax\n cmc\n lahf\n seto %%al\n mov $0xC101, %%r10d\n pext %%r10d, %%eax, %%eax") \
    X(8, "flags save, 2 setcc + shifts", 1, "cmp %%r8, %%rax\n sets %%al\n setae %%cl\n setz %%dl\n seto %%r10b\n movzbl %%al, %%eax\n movzbl %%cl, %%ecx\n movzbl %%dl, %%edx\n movzbl %%r10b, %%r10d\n lea (%%rcx,%%rax,4), %%eax\n lea (%%r10,%%rdx,4), %%edx\n lea (%%rdx,%%rax,2), %%eax") \
    X(9, "flags restore, pdep add sahf", 1, "mov $0xC101, %%r10d\n pdep %%r10d, %%eax, %%eax\n add $127, %%al\n sahf\n cmc\n setb %%al\n movzbl %%al, %%eax") \
    X(10, "cmovcc chain", 1, "cmovc %%r8, %%rax") \
    X(11, "shlx chain", 1, "shlx %%r8, %%rax, %%rax") \
    X(12, "shl imm chain", 1, "shl $1, %%rax") \
    X(13, "rorx chain", 1, "rorx $5, %%rax, %%rax") \
    X(14, "shrd imm chain", 1, "shrd $5, %%r8, %%rax") \
    X(15, "imul chain", 1, "imul %%r8, %%rax") \
    X(16, "mulx high chain", 1, "mov %%rax, %%rdx\n mulx %%r8, %%r10, %%rax") \
    X(17, "div r32", 1, "mov $1000000, %%eax\n xor %%edx, %%edx\n div %%r8d") \
    X(18, "div r64", 1, "mov $1000000, %%eax\n xor %%edx, %%edx\n div %%r8") \
    X(19, "lock cmpxchg", 1, "lock cmpxchg %%r8, 8(%%r9)") \
    X(20, "lock xadd", 1, "lock xadd %%rax, 8(%%r9)") \
    X(21, "xchg [m],r", 1, "xchg %%rax, 8(%%r9)") \
    X(22, "mov [m],r + mfence", 1, "mov %%rax, 8(%%r9)\n mfence") \
    X(23, "mov [m],r + lock or [rsp]", 1, "mov %%rax, 8(%%r9)\n lock orl $0, (%%rsp)") \
    X(24, "popcnt chain", 1, "popcnt %%rax, %%rax") \
    X(25, "lzcnt chain", 1, "lzcnt %%rax, %%rax") \
    X(26, "movq x,r + movq r,x", 1, "movq %%rax, %%xmm0\n movq %%xmm0, %%rax") \
    X(27, "gf2p8affineqb chain", 1, "gf2p8affineqb $0, %%xmm1, %%xmm0") \
    X(28, "pshufb chain", 1, "pshufb %%xmm1, %%xmm0") \
    X(29, "vmovq x,x (zero upper)", 1, "vmovq %%xmm0, %%xmm0") \
    X(30, "vinsertps zero upper", 1, "vinsertps $14, %%xmm0, %%xmm0, %%xmm0") \
    X(31, "addsd chain", 1, "addsd %%xmm1, %%xmm0") \
    X(32, "mulsd chain", 1, "mulsd %%xmm1, %%xmm0") \
    X(33, "fma chain", 1, "vfmadd213sd %%xmm1, %%xmm1, %%xmm0") \
    X(34, "xor chain + cmp [m],0; jne", 1, "xor %%r8, %%rax\n cmpl $0, 128(%%r9)\n jne 2f\n 2:") \
    X(35, "load chain via [r9]", 1, "mov (%%r9,%%rax,1), %%rax\n and $0, %%eax") \
    X(36, "xor r,[m] from state", 1, "xor 24(%%r9), %%rax") \
    X(37, "8 independent xor r,r", 1, "xor %%r8, %%rax\n xor %%r8, %%rcx\n xor %%r8, %%rdx\n xor %%r8, %%r10\n xor %%r8d, %%eax\n xor %%r8d, %%ecx\n xor %%r8d, %%edx\n xor %%r8d, %%r10d") \
    X(38, "addsd + vmovq x,x", 1, "vaddsd %%xmm1, %%xmm0, %%xmm0\n vmovq %%xmm0, %%xmm0") \
    X(39, "addsd + movsd merge zero", 1, "vaddsd %%xmm1, %%xmm0, %%xmm0\n vmovsd %%xmm0, %%xmm2, %%xmm0") \
    X(40, "addsd + blendpd zero", 1, "vaddsd %%xmm1, %%xmm0, %%xmm0\n vblendpd $1, %%xmm0, %%xmm2, %%xmm0") \
    X(41, "fma231 chain", 1, "vfmadd231sd %%xmm1, %%xmm1, %%xmm0") \
    X(42, "fma231 + vmovq", 1, "vfmadd231sd %%xmm1, %%xmm1, %%xmm0\n vmovq %%xmm0, %%xmm0") \
    X(43, "fma213 via copy, addend chain", 1, "vmovaps %%xmm1, %%xmm2\n vfmadd213sd %%xmm0, %%xmm1, %%xmm2\n vmovaps %%xmm2, %%xmm0") \
    X(44, "addsd + vxorpd + blendpd", 1, "vaddsd %%xmm1, %%xmm0, %%xmm0\n vxorps %%xmm2, %%xmm2, %%xmm2\n vblendpd $1, %%xmm0, %%xmm2, %%xmm0") \
    X(45, "addpd + vmovq", 1, "vaddpd %%xmm1, %%xmm0, %%xmm0\n vmovq %%xmm0, %%xmm0") \
    X(46, "addsd + vandpd", 1, "vaddsd %%xmm1, %%xmm0, %%xmm0\n vandpd %%xmm2, %%xmm0, %%xmm0")
#define DEF(t, n, c, b) CASE(t, n, c, b)
LIST(DEF)
#define ROW(t, n, c, b) {f##t, n},
static const struct { void (*f)(void); const char *name; } rows[] = {LIST(ROW)};

static double ticks(void (*f)(void))
{
    unsigned a;
    unsigned long long t = __rdtscp(&a);
    f();
    return (double)(__rdtscp(&a) - t);
}

int main(void)
{
    enum { N = sizeof rows / sizeof *rows };
    static double v[2][N];
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (int core = 0; core < 2; core++) {
        SetThreadAffinityMask(GetCurrentThread(), core ? 4 : 1);
        Sleep(1);
        for (ULONGLONG end = GetTickCount64() + 500; GetTickCount64() < end;) rows[0].f();
        for (int i = 0; i < N; i++) {
            double best = 1e9;
            for (int k = 0; k < 60; k++) {
                double before = ticks(rows[0].f), t = ticks(rows[i].f), after = ticks(rows[0].f);
                if (before < after * 1.01 && after < before * 1.01 && t * 2 / (before + after) < best) best = t * 2 / (before + after);
            }
            v[core][i] = best;
        }
    }
    printf("%-34s %8s %8s   cycles per step\n", "", "Lion C.", "Skymont");
    for (int i = 0; i < N; i++) printf("%-34s %8.2f %8.2f\n", rows[i].name, v[0][i], v[1][i]);
}
