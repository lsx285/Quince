#include <stdio.h>
int main(void)
{
    unsigned long n = 5, loops = 0;
    __asm__ volatile("1: add %1, %1, #1\n cmp %1, #1000\n b.hs 3f\n subs %0, %0, #1\n adr x16, 2f\n ret x16\n2: b.ne 1b\n3:" : "+r"(n), "+r"(loops) : : "x16", "cc");
    printf("ret: %d bad\n", n != 0 || loops != 5);
    return n != 0 || loops != 5;
}
