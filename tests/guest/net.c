#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { TOTAL = 64 << 20 };
static int bad;
#define CHECK(x) if (!(x)) printf("line %d: %s, errno %d\n", __LINE__, #x, errno), bad++

static struct sockaddr_in local(int port)
{
    return (struct sockaddr_in){.sin_len = 16, .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
}

static void *fill(void *arg)
{
    char *buf = malloc(1 << 16);
    int fd = *(int *)arg;
    for (size_t n = 0; n < TOTAL;) {
        memset(buf, n >> 16, 1 << 16);
        ssize_t k = write(fd, buf, 1 << 16);
        if (k <= 0) break;
        n += k;
    }
    shutdown(fd, SHUT_WR);
    return 0;
}

static void *churn(void *arg)
{
    struct sockaddr_in a = *(struct sockaddr_in *)arg;
    char buf[4096] = {};
    for (int i = 0; i < 2000; i++) {
        int c = socket(AF_INET, SOCK_STREAM, 0);
        if (!connect(c, (void *)&a, sizeof a)) send(c, buf, sizeof buf, 0), i & 1 ? shutdown(c, SHUT_WR) : 0;
        close(c);
    }
    return 0;
}

static void *greet(void *arg)
{
    char buf[4096];
    for (int s; (s = accept(*(int *)arg, 0, 0)) >= 0; close(s)) read(s, buf, 100), send(s, buf, sizeof buf, 0);
    return 0;
}

int main(void)
{
    struct sockaddr_in a = local(0), b;
    socklen_t n = sizeof a;
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1, e;
    CHECK(!setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, 4));
    CHECK(!bind(l, (void *)&a, sizeof a) && !listen(l, 8) && !getsockname(l, (void *)&a, &n) && a.sin_port);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(c, (void *)&a, sizeof a));
    n = sizeof b;
    int s = accept(l, (void *)&b, &n);
    CHECK(s >= 0 && n == 16 && b.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(connect(c, (void *)&a, sizeof a) == -1 && errno == EISCONN);

    pid_t p = fork();
    char buf[1 << 16];
    if (!p) _exit(read(s, buf, 5) == 5 && !memcmp(buf, "hello", 5) && write(s, "world!", 6) == 6 ? 0 : 1);
    CHECK(write(c, "hello", 5) == 5 && read(c, buf, sizeof buf) == 6 && !memcmp(buf, "world!", 6));
    waitpid(p, &e, 0);
    CHECK(!e);

    struct timespec t0, t1;
    pthread_t t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 5000; i++) write(c, "x", 1), read(s, buf, 1), write(s, "y", 1), read(c, buf, 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("round trip %.1f us\n", ((t1.tv_sec - t0.tv_sec) * 1e9 + t1.tv_nsec - t0.tv_nsec) / 5e6);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_create(&t, 0, fill, &s);
    size_t got = 0;
    for (ssize_t k; (k = read(c, buf, sizeof buf)) > 0; got += k)
        if (buf[0] != (char)(got >> 16) && !(got & 65535)) bad++;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    CHECK(got == TOTAL);
    printf("%.0f MB/s\n", TOTAL / 1e6 / (t1.tv_sec - t0.tv_sec + (t1.tv_nsec - t0.tv_nsec) / 1e9));
    pthread_join(t, 0);
    CHECK(read(c, buf, 1) == 0);
    close(c);
    CHECK(read(s, buf, 1) == 0);
    close(s);

    c = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(c, F_SETFL, O_NONBLOCK);
    CHECK(connect(c, (void *)&a, sizeof a) == -1 && errno == EINPROGRESS);
    int q = kqueue();
    struct kevent v;
    EV_SET(&v, c, EVFILT_WRITE, EV_ADD, 0, 0, 0);
    CHECK(kevent(q, &v, 1, &v, 1, 0) == 1 && v.ident == (uintptr_t)c);
    n = 4;
    CHECK(!getsockopt(c, SOL_SOCKET, SO_ERROR, &e, &n) && !e);
    close(c);
    close(accept(l, 0, 0));
    close(l);

    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (void *)&a, sizeof a) == -1 && errno == ECONNREFUSED);
    close(c);
    c = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(c, F_SETFL, O_NONBLOCK);
    connect(c, (void *)&a, sizeof a);
    struct pollfd f = {c, POLLOUT};
    CHECK(poll(&f, 1, 3000) == 1);
    n = 4;
    CHECK(!getsockopt(c, SOL_SOCKET, SO_ERROR, &e, &n) && e == ECONNREFUSED);

    int u = socket(AF_INET, SOCK_DGRAM, 0), w = socket(AF_INET, SOCK_DGRAM, 0);
    a = local(0);
    n = sizeof a;
    CHECK(!bind(u, (void *)&a, sizeof a) && !getsockname(u, (void *)&a, &n));
    CHECK(sendto(w, "one", 3, 0, (void *)&a, sizeof a) == 3 && sendto(w, "three", 5, 0, (void *)&a, sizeof a) == 5);
    n = sizeof b;
    CHECK(recvfrom(u, buf, sizeof buf, 0, (void *)&b, &n) == 3 && n == 16 && b.sin_port);
    CHECK(recv(u, buf, 2, 0) == 2 && !memcmp(buf, "th", 2));
    CHECK(sendto(u, "back", 4, 0, (void *)&b, sizeof b) == 4 && recv(w, buf, sizeof buf, 0) == 4);

    struct sockaddr_in6 x = {.sin6_len = 28, .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT}, y;
    l = socket(AF_INET6, SOCK_STREAM, 0);
    c = socket(AF_INET6, SOCK_STREAM, 0);
    n = sizeof x;
    CHECK(!bind(l, (void *)&x, sizeof x) && !listen(l, 1) && !getsockname(l, (void *)&x, &n) && n == 28);
    CHECK(!connect(c, (void *)&x, sizeof x));
    n = sizeof y;
    CHECK((s = accept(l, (void *)&y, &n)) >= 0 && y.sin6_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&y.sin6_addr));
    signal(SIGPIPE, SIG_IGN);
    int busy = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in many = local(0);
    n = sizeof many;
    CHECK(!bind(busy, (void *)&many, sizeof many) && !listen(busy, 128) && !getsockname(busy, (void *)&many, &n));
    pthread_t threads[8], host;
    pthread_create(&host, 0, greet, &busy);
    for (int i = 0; i < 8; i++) pthread_create(&threads[i], 0, churn, &many);
    for (int i = 0; i < 8; i++) pthread_join(threads[i], 0);
    printf("net: %d bad\n", bad);
    return bad;
}
