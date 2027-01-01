#include <dispatch/dispatch.h>
#include <stdio.h>
#include <unistd.h>
int main(void)
{
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    for (int i = 0; i < 2; i++) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 7 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{ dispatch_semaphore_signal(done); });
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC))) return puts("timer never fired"), 1;
        printf("timer %d fired\n", i);
    }
    return 0;
}
