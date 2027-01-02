#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

static int bad;

static void check(const char *name, int good)
{
    if (!good) printf("%s is wrong (errno %d)\n", name, errno), bad++;
}

static int gets_text(int f, const char *want)
{
    char b[256] = {};
    size_t n = 0, need = strlen(want);
    while (n < need) {
        ssize_t r = read(f, b + n, sizeof b - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    if (!strcmp(b, want)) return 1;
    printf("got %zu bytes \"%s\"\n", n, b);
    return 0;
}

int main(void)
{
    int m, s;
    char name[128];
    check("openpty", !openpty(&m, &s, name, 0, 0));
    check("isatty", isatty(s) && isatty(m));
    check("name", ttyname(s) && !strcmp(ttyname(s), name));

    write(m, "helo\x7flo\n", 8);
    check("line", gets_text(s, "hello\n"));
    check("echo", gets_text(m, "helo\b \blo\r\n"));
    write(m, "one\ntwo\n", 8);
    check("first line", gets_text(s, "one\n"));
    check("second line", gets_text(s, "two\n"));
    check("echoes", gets_text(m, "one\r\ntwo\r\n"));
    write(m, "\x04", 1);
    char c;
    check("end of file", read(s, &c, 1) == 0);

    struct termios t;
    tcgetattr(s, &t);
    cfmakeraw(&t);
    check("raw", !tcsetattr(s, TCSANOW, &t));
    write(m, "a\x03\n", 3);
    check("raw input", gets_text(s, "a\x03\n"));
    write(s, "x\ny", 3);
    check("raw output", gets_text(m, "x\ny"));

    struct winsize w = {40, 100, 0, 0}, v = {};
    ioctl(m, TIOCSWINSZ, &w), ioctl(s, TIOCGWINSZ, &v);
    check("size", v.ws_row == 40 && v.ws_col == 100);
    close(s);
    check("hang up", read(m, &c, 1) == 0);
    close(m);

    pid_t p = forkpty(&m, name, 0, &w);
    if (!p) {
        int f = open("/dev/tty", O_RDWR);
        write(f, "ready\n", 6);
        for (;;) pause();
    }
    check("child", p > 0 && gets_text(m, "ready\r\n"));
    write(m, "\x03", 1);
    int status = 0;
    waitpid(p, &status, 0);
    check("interrupt", WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);
    printf("pty: %d bad\n", bad);
    return bad;
}
