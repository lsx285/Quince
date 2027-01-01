#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void put(const char *path, const char *text)
{
    int f = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    write(f, text, strlen(text));
    close(f);
}

static int is(const char *path, const char *text)
{
    char b[16] = {};
    int f = open(path, O_RDONLY);
    if (f < 0) return 0;
    read(f, b, sizeof b - 1);
    close(f);
    return !strcmp(b, text);
}

int main(void)
{
    int bad = 0;
    struct stat a, b, x, y;
    chdir("/private/tmp");
    unlink("none"), put("one", "1"), put("two", "2");
    stat("one", &a), stat("two", &b);
    bad += renamex_np("one", "two", RENAME_SWAP) || !is("one", "2") || !is("two", "1");
    stat("one", &x), stat("two", &y);
    bad += x.st_ino != b.st_ino || y.st_ino != a.st_ino;
    bad += !renamex_np("one", "none", RENAME_SWAP) || errno != ENOENT || !is("one", "2");
    bad += !renamex_np("one", "two", RENAME_EXCL) || errno != EEXIST;
    bad += rename("one", "two") || !is("two", "2") || !access("one", F_OK);
    unlink("two");
    printf("swap: %d bad\n", bad);
    return bad;
}
