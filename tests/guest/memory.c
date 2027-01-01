#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>
extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
extern kern_return_t task_identity_token_get_task_port(mach_port_t, unsigned, mach_port_t *);
static int bad;
#define CK(n, c) do { int ok = !!(c); bad += !ok; printf("%s %s\n", ok ? "ok  " : "FAIL", n); } while (0)
int main(void)
{
    mach_vm_address_t a = 0, b = 0, c = 0;
    kern_return_t k = mach_vm_allocate(mach_task_self(), &a, 0x10000, VM_FLAGS_ANYWHERE);
    strcpy((char *)a + 0x4000, "before");
    memory_object_size_t n = 0x68;
    mach_port_t e = 0;
    k = mach_make_memory_entry_64(mach_task_self(), &n, a + 0x4000, VM_PROT_READ | VM_PROT_WRITE, &e, 0);
    CK("make entry", !k && e && n == 0x4000);
    CK("source kept", !strcmp((char *)a + 0x4000, "before"));
    k = mach_vm_map(mach_task_self(), &b, 0x68, 0, VM_FLAGS_ANYWHERE, e, 0, 0, 3, 3, VM_INHERIT_SHARE);
    CK("map self", !k && !strcmp((char *)b, "before"));
    strcpy((char *)a + 0x4000, "after");
    CK("shared forward", !strcmp((char *)b, "after"));
    strcpy((char *)b, "back");
    CK("shared backward", !strcmp((char *)a + 0x4000, "back"));
    k = mach_vm_map(mach_task_self(), &c, 0x4000, 0, VM_FLAGS_ANYWHERE, e, 0, 1, 3, 3, VM_INHERIT_COPY);
    strcpy((char *)c, "private");
    CK("copy is private", !k && !strcmp((char *)b, "back"));
    strcpy((char *)a + 0x8000, "neighbour");
    CK("neighbour pages", !strcmp((char *)a + 0x8000, "neighbour"));
    mach_port_t tok = 0, self2 = 0;
    k = task_create_identity_token(mach_task_self(), &tok);
    k = k ? k : task_identity_token_get_task_port(tok, 0, &self2);
    CK("identity token", !k && self2 == mach_task_self());
    printf("%d bad\n", bad);
    return bad;
}
