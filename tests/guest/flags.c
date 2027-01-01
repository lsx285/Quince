#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/attr.h>
int main(void)
{
    struct stat s;
    int bad = 0;
    unlink("/tmp/flag"), rmdir("/tmp/flagd");
    int fd = open("/tmp/flag", O_CREAT | O_RDWR, 0640);
    bad += stat("/tmp/flag", &s) || s.st_flags;
    bad += fchflags(fd, UF_HIDDEN) || fstat(fd, &s) || s.st_flags != UF_HIDDEN || (s.st_mode & 0777) != 0640;
    bad += chflags("/tmp/flag", 0) || stat("/tmp/flag", &s) || s.st_flags || !S_ISREG(s.st_mode);
    bad += mkdir("/tmp/flagd", 0755) || chflags("/tmp/flagd", UF_HIDDEN | UF_NODUMP) || lstat("/tmp/flagd", &s) || s.st_flags != (UF_HIDDEN | UF_NODUMP) || !S_ISDIR(s.st_mode);
    printf("flags: %d bad\n", bad);
    return bad;
}
