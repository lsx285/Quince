#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

int main(void)
{
    static char in[400][7], out[400][7];
    struct iovec w[400], r[400];
    for (int i = 0; i < 400; i++) {
        snprintf(in[i], 7, "%06d", i);
        w[i] = (struct iovec){in[i], 7};
        r[i] = (struct iovec){out[i], 7};
    }
    int fd = open("/private/tmp/t/vector.bin", O_RDWR | O_CREAT | O_TRUNC, 0644), s[2];
    ssize_t a = writev(fd, w, 400);
    lseek(fd, 0, SEEK_SET);
    ssize_t b = readv(fd, r, 400);
    printf("file %zd %zd same %d\n", a, b, !memcmp(in, out, sizeof in));
    memset(out, 0, sizeof out);
    b = preadv(fd, r, 10, 14);
    printf("preadv %zd %s %s\n", b, out[0], out[9]);
    socketpair(AF_UNIX, SOCK_DGRAM, 0, s);
    a = writev(s[0], w, 33);
    char buf[1000];
    printf("datagram %zd %zd\n", a, read(s[1], buf, sizeof buf));
    printf("too many %zd\n", writev(fd, w, 1025));
}
