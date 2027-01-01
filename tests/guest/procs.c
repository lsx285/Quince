#include <stdio.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    int go[2], q = kqueue();
    pipe(go);
    pid_t p = fork();
    if (!p) {
        char c;
        read(go[0], &c, 1);
        if (!fork()) _exit(0);
        wait(nullptr);
        usleep(200000);
        execl("/usr/bin/true", "true", nullptr);
        _exit(1);
    }
    struct kevent e;
    EV_SET(&e, p, EVFILT_PROC, EV_ADD | EV_CLEAR, NOTE_FORK | NOTE_EXEC | NOTE_EXIT, 0, nullptr);
    kevent(q, &e, 1, nullptr, 0, nullptr);
    write(go[1], "", 1);
    unsigned want[] = {NOTE_FORK, NOTE_EXEC, NOTE_EXIT}, bad = 0;
    for (int i = 0; i < 3; i++) {
        struct timespec t = {5, 0};
        int n = kevent(q, nullptr, 0, &e, 1, &t);
        bad += n != 1 || e.fflags != want[i];
        printf("%d events, flags %x\n", n, n == 1 ? e.fflags : 0);
    }
    waitpid(p, nullptr, 0);
    printf("%u bad\n", bad);
    return bad;
}
