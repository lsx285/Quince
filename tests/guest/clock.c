#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

static int bad;

static void near(const char *name, double want, double got)
{
    if (got >= want && got < want + 0.1) return;
    printf("%s took %f, wanted %f\n", name, got, want);
    bad++;
}

static double since(uint64_t from) { return (mach_absolute_time() - from) / 24e6; }

int main(void)
{
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    if (base.numer != 125 || base.denom != 3) bad++;
    uint64_t at = mach_absolute_time(), up = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    near("uptime", at / 24e6, up / 1e9);

    mach_wait_until(at + 2400000);
    near("mach_wait_until", 0.1, since(at));

    int q = kqueue();
    at = mach_absolute_time();
    struct kevent64_s e;
    EV_SET64(&e, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_MACHTIME | NOTE_ABSOLUTE, at + 2400000, 0, 0, 0);
    kevent64(q, &e, 1, &e, 1, 0, 0);
    near("kevent", 0.1, since(at));

    dispatch_semaphore_t never = dispatch_semaphore_create(0);
    at = mach_absolute_time();
    dispatch_semaphore_wait(never, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 10));
    near("semaphore", 0.1, since(at));

    at = mach_absolute_time();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 10), dispatch_get_global_queue(0, 0), ^{ dispatch_semaphore_signal(never); });
    dispatch_semaphore_wait(never, DISPATCH_TIME_FOREVER);
    near("dispatch_after", 0.1, since(at));
    printf("clock: %d bad\n", bad);
    return bad;
}
