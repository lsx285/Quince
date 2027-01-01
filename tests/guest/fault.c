#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#define BAD ((void *)0x10)
#define CK(n, c) do { int ok = !!(c); bad += !ok; printf("%s %s\n", ok ? "ok  " : "FAIL", n); } while (0)
int main(void)
{
    int bad = 0, fd = open("/etc/hosts", O_RDONLY);
    struct stat s;
    CK("statfs null", statfs(0, (struct statfs *)&s) == -1 && errno == EFAULT);
    CK("stat bad path", stat(BAD, &s) == -1 && errno == EFAULT);
    CK("fstat bad buffer", fstat(fd, BAD) == -1 && errno == EFAULT);
    CK("read bad buffer", read(fd, BAD, 16) == -1 && errno == EFAULT);
    mach_port_t p;
    CK("mach bad pointer", mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, BAD) != 0);
    CK("still working", !mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p) && !fstat(fd, &s));
    printf("%d bad\n", bad);
    return bad;
}
