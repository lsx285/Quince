#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#define CK(n, c) do { int ok = !!(c); bad += !ok; printf("%s %s\n", ok ? "ok  " : "FAIL", n); } while (0)
int main(void)
{
    int bad = 0, status;
    sem_unlink("quince.sem");
    CK("missing", sem_open("quince.sem", 0) == SEM_FAILED && errno == ENOENT);
    sem_t *a = sem_open("quince.sem", O_CREAT | O_EXCL, 0600, 1), *b = sem_open("quince.sem", 0);
    CK("open", a != SEM_FAILED && b != SEM_FAILED);
    CK("exclusive", sem_open("quince.sem", O_CREAT | O_EXCL, 0600, 1) == SEM_FAILED && errno == EEXIST);
    CK("count", !sem_trywait(a) && sem_trywait(b) == -1 && errno == EAGAIN);
    CK("unlink", !sem_unlink("quince.sem") && sem_unlink("quince.sem") == -1 && errno == ENOENT);
    pid_t pid = fork();
    if (!pid) {
        usleep(50000);
        _exit(sem_post(b));
    }
    CK("post from child", !sem_wait(a) && waitpid(pid, &status, 0) == pid && !status);
    CK("close", !sem_close(a) && !sem_close(b) && sem_post(a) == -1 && errno == EBADF);
    printf("%d bad\n", bad);
    return bad;
}
