#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <unistd.h>
#include <time.h>
static pthread_rwlock_t l = PTHREAD_RWLOCK_INITIALIZER;
static _Atomic int readers, writers, bad; static _Atomic long done; static long rounds;
static void *run(void *p) {
    unsigned s = (unsigned)(long)p * 7919 + 1;
    for (long i = 0; i < rounds; i++) {
        s = s * 1103515245 + 12345; unsigned r = s >> 16 & 7;
        if (r < 2) { pthread_rwlock_wrlock(&l); if (writers++ || readers) bad++; for (volatile int k = 0; k < (int)(s >> 20 & 63); k++); writers--; }
        else { pthread_rwlock_rdlock(&l); readers++; if (writers) bad++; for (volatile int k = 0; k < (int)(s >> 20 & 63); k++); readers--; }
        pthread_rwlock_unlock(&l); done++;
    }
    return 0;
}
int main(int c, char **v) {
    int n = c > 1 ? atoi(v[1]) : 2; rounds = c > 2 ? atol(v[2]) : 100000; pthread_t t[64];
    for (long i = 0; i < n; i++) pthread_create(&t[i], 0, run, (void *)i);
    for (long was = -1;;) { sleep(2); if (done == n * rounds) break; if (done == was) { printf("stuck at %ld of %ld, bad %d\n", (long)done, n * rounds, bad); return 1; } was = done; }
    printf("%ld done, bad %d\n", (long)done, bad); return bad != 0;
}
