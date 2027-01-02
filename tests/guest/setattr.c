#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#define CK(n, c) do { int ok = !!(c); bad += !ok; printf("%s %s\n", ok ? "ok  " : "FAIL", n); } while (0)
int main(void)
{
    char path[] = "/tmp/setattr.XXXXXX";
    int bad = 0, fd = mkstemp(path);
    struct __attribute__((packed, aligned(4))) { struct timespec birth, mod; u_int32_t mode, flags; } v = {{1000000000, 0}, {1100000000, 500}, 0751, UF_HIDDEN};
    struct attrlist l = {ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS};
    struct stat s;
    CK("by path", !setattrlist(path, &l, &v, sizeof v, 0) && !stat(path, &s));
    CK("times", s.st_birthtimespec.tv_sec == 1000000000 && s.st_mtimespec.tv_sec == 1100000000 && s.st_mtimespec.tv_nsec == 500);
    CK("mode and flags", s.st_mode == (S_IFREG | 0751) && s.st_flags == UF_HIDDEN);
    v.mode = 0600;
    close(fd);
    fd = open(path, O_RDONLY);
    CK("by descriptor", !fsetattrlist(fd, &l, &v, sizeof v, 0) && !fstat(fd, &s) && s.st_mode == (S_IFREG | 0600));
    CK("short buffer", setattrlist(path, &l, &v, 8, 0) == -1);
    CK("write", write(open(path, O_WRONLY), "12345", 5) == 5);
    CK("data and hole", lseek(fd, 2, SEEK_DATA) == 2 && lseek(fd, 2, SEEK_HOLE) == 5 && lseek(fd, 5, SEEK_DATA) == -1 && lseek(fd, 5, SEEK_HOLE) == -1);
    unlink(path);
    CK("remove folder", !mkdir(path, 0700) && !unlinkat(AT_FDCWD, path, 0x100));
    printf("%d bad\n", bad);
    return bad;
}
