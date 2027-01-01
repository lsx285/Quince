#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#define THREADS 8
#define ROUNDS 20000
int main(void)
{
    static long count[4];
    static dispatch_queue_t q[4];
    for (int i = 0; i < 4; i++) q[i] = dispatch_queue_create("stress", DISPATCH_QUEUE_SERIAL);
    dispatch_apply(THREADS, DISPATCH_APPLY_AUTO, ^(size_t t) {
        for (int i = 0; i < ROUNDS; i++) {
            long *at = &count[(i + t) % 4];
            if (i % 3) dispatch_async(q[(i + t) % 4], ^{ ++*at; });
            else dispatch_sync(q[(i + t) % 4], ^{ ++*at; });
        }
    });
    long all = 0;
    for (int i = 0; i < 4; i++) dispatch_sync(q[i], ^{});
    for (int i = 0; i < 4; i++) all += count[i];
    printf("%ld of %d\n", all, THREADS * ROUNDS);
    return all != THREADS * ROUNDS;
}
