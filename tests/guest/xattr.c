#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#define CK(n, c) do { int ok = !!(c); bad += !ok; printf("%s %s\n", ok ? "ok  " : "FAIL", n); } while (0)
static int check(const char *path)
{
    int bad = 0;
    char b[64] = {};
    struct stat before, after;
    stat(path, &before);
    usleep(20000);
    CK("missing", getxattr(path, "dev.quince.a", b, 64, 0, 0) == -1 && errno == ENOATTR);
    CK("set", !setxattr(path, "dev.quince.a", "hello", 5, 0, 0) && !setxattr(path, "dev.Quince.B:1", "xy", 2, 0, 0));
    stat(path, &after);
    CK("times kept", !memcmp(&before.st_mtimespec, &after.st_mtimespec, sizeof before.st_mtimespec) && before.st_size == after.st_size);
    CK("size", getxattr(path, "dev.quince.a", 0, 0, 0, 0) == 5);
    CK("get", getxattr(path, "dev.quince.a", b, 64, 0, 0) == 5 && !memcmp(b, "hello", 5));
    CK("too small", getxattr(path, "dev.quince.a", b, 2, 0, 0) == -1 && errno == ERANGE);
    CK("create exists", setxattr(path, "dev.quince.a", "q", 1, 0, XATTR_CREATE) == -1 && errno == EEXIST);
    CK("shorten", !setxattr(path, "dev.quince.a", "q", 1, 0, XATTR_REPLACE) && getxattr(path, "dev.quince.a", b, 64, 0, 0) == 1);
    CK("list", listxattr(path, b, 64, 0) == 28 && (!strcmp(b, "dev.quince.a") || !strcmp(b, "dev.Quince.B:1")));
    int fd = open(path, O_RDONLY);
    CK("by descriptor", !fsetxattr(fd, "dev.quince.c", "", 0, 0, 0) && fgetxattr(fd, "dev.quince.c", 0, 0, 0, 0) == 0);
    close(fd);
    CK("remove", !removexattr(path, "dev.quince.a", 0) && !removexattr(path, "dev.quince.c", 0) && listxattr(path, 0, 0, 0) == 15);
    CK("remove missing", removexattr(path, "dev.quince.a", 0) == -1 && errno == ENOATTR);
    return bad;
}
int main(void)
{
    char file[] = "/tmp/xattr.XXXXXX", dir[] = "/tmp/xattrd.XXXXXX", link[] = "/tmp/xattrl.XXXXXX";
    close(mkstemp(file));
    mkdtemp(dir);
    mktemp(link);
    symlink("nowhere", link);
    int bad = check(file) + check(dir);
    CK("link itself", !setxattr(link, "dev.quince.l", "1", 1, 0, XATTR_NOFOLLOW) && listxattr(link, 0, 0, XATTR_NOFOLLOW) == 13);
    unlink(file);
    unlink(link);
    rmdir(dir);
    printf("%d bad\n", bad);
    return bad;
}
