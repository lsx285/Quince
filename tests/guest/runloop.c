#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
static int ticks;
static void tick(CFRunLoopTimerRef t, void *i) { (void)t, (void)i; if (++ticks == 200) CFRunLoopStop(CFRunLoopGetCurrent()); }
int main(void)
{
    CFRunLoopTimerRef t = CFRunLoopTimerCreate(0, CFAbsoluteTimeGetCurrent(), 0.005, 0, 0, tick, 0);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), t, kCFRunLoopDefaultMode);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 20, false);
    printf("%d of 200\n", ticks);
    return ticks != 200;
}
