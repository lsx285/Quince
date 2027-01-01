#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <spawn.h>
#include <servers/bootstrap.h>

extern char **environ;

static CFNumberRef num(int v) { return CFNumberCreate(nullptr, kCFNumberIntType, &v); }

int main(int argc, char **argv)
{
    if (argc > 1) {
        IOSurfaceRef s = IOSurfaceLookup((IOSurfaceID)atoi(argv[1]));
        if (!s) return 1;
        IOSurfaceLock(s, 0, nullptr);
        unsigned *p = IOSurfaceGetBaseAddress(s);
        int ok = p[5] == 0x11223344;
        p[6] = 77;
        IOSurfaceUnlock(s, 0, nullptr);
        IOSurfaceIncrementUseCount(s);
        CFStringRef v = IOSurfaceCopyValue(s, CFSTR("colour"));
        ok &= v && CFEqual(v, CFSTR("plum"));
        return !ok;
    }
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(d, kIOSurfaceWidth, num(1206));
    CFDictionarySetValue(d, kIOSurfaceHeight, num(2622));
    CFDictionarySetValue(d, kIOSurfaceBytesPerElement, num(4));
    CFDictionarySetValue(d, kIOSurfacePixelFormat, num('BGRA'));
    IOSurfaceRef s = IOSurfaceCreate(d);
    printf("surface %p\n", s);
    if (!s) return 1;
    printf("id %u %zux%zu row %zu bytes %zu format %x planes %zu size %zu\n", IOSurfaceGetID(s) > 0, IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), IOSurfaceGetBytesPerRow(s), IOSurfaceGetBytesPerElement(s), IOSurfaceGetPixelFormat(s), IOSurfaceGetPlaneCount(s), IOSurfaceGetAllocSize(s));
    uint32_t a = 0, b = 0;
    printf("lock %d", IOSurfaceLock(s, 0, &a));
    unsigned *p = IOSurfaceGetBaseAddress(s);
    p[5] = 0x11223344;
    printf(" unlock %d seeds %d\n", IOSurfaceUnlock(s, 0, &b), b - a);
    IOSurfaceSetValue(s, CFSTR("colour"), CFSTR("plum"));
    IOSurfaceSetValue(s, kIOSurfaceColorSpace, CFSTR("sRGB-ish"));
    CFTypeRef v = IOSurfaceCopyValue(s, CFSTR("colour"));
    printf("value %d\n", v && CFEqual(v, CFSTR("plum")));
    CFDictionaryRef all = IOSurfaceCopyAllValues(s);
    printf("values %ld\n", all ? CFDictionaryGetCount(all) : -1);
    char id[16];
    snprintf(id, sizeof id, "%u", IOSurfaceGetID(s));
    pid_t pid;
    int st = -1;
    posix_spawn(&pid, argv[0], nullptr, nullptr, (char *[]){argv[0], id, nullptr}, environ);
    waitpid(pid, &st, 0);
    printf("child %d wrote %u in use %d\n", st, p[6], IOSurfaceIsInUse(s));
    mach_port_t port = IOSurfaceCreateMachPort(s);
    IOSurfaceRef t = IOSurfaceLookupFromMachPort(port);
    printf("port %d same %d\n", port != 0, t && IOSurfaceGetID(t) == IOSurfaceGetID(s));
    IOSurfaceRemoveValue(s, CFSTR("colour"));
    printf("removed %d\n", IOSurfaceCopyValue(s, CFSTR("colour")) == nullptr);
    CFRelease(t);
    IOSurfaceID old = IOSurfaceGetID(s);
    CFRelease(s);
    mach_port_deallocate(mach_task_self(), port);
    printf("gone %d\n", IOSurfaceLookup(old) == nullptr);
}
