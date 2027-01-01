#include <os/lock.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
static os_unfair_lock l = OS_UNFAIR_LOCK_INIT;
static long n;
static void *run(void *a)
{
    for (int i = 0; i < 20000; i++) {
        os_unfair_lock_lock(&l);
        n++;
        if (i % 500 == 0) usleep(50);
        os_unfair_lock_unlock(&l);
    }
    return a;
}
int main(void)
{
    pthread_t t[12];
    for (int i = 0; i < 12; i++) pthread_create(&t[i], 0, run, 0);
    for (int i = 0; i < 12; i++) pthread_join(t[i], 0);
    printf("%ld of 240000\n", n);
    return n != 240000;
}
