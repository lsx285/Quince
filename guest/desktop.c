#include <ApplicationServices/ApplicationServices.h>
#include <CoreServices/CoreServices.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <IOKit/hidsystem/event_status_driver.h>
#include <IOSurface/IOSurface.h>
#include <bsm/audit.h>
#include <bsm/audit_session.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "desk.h"

typedef void (^Frame)(int status, uint64_t time, IOSurfaceRef surface, CFTypeRef update);

extern int create_and_switch_to_per_session_launchd(const char *, int), load_launchd_jobs_at_loginwindow_prompt(int);
extern void SLSSessionSetCurrentSessionProperties(CFDictionaryRef);
extern void SLSSetAppearanceThemeLegacy(bool);
extern int SLSMainConnectionID(void), SLSSetLoginwindowConnection(int), SLSSetLoginName(int, const char *), SLSGetEventPort(int, mach_port_t *);
extern int SLSSetSpaceManagementMode(int, int);
extern int SLSRegisterNotifyProc(void (*)(uint32_t, void *, size_t, void *), uint32_t, void *);
extern int SLSRequestNotificationsForWindows(int, const uint32_t *, int);
extern int SLSOrderWindow(int, uint32_t, int, uint32_t), SLSGetWindowOwner(int, uint32_t, int *), SLSGetConnectionPSN(int, ProcessSerialNumber *);
extern int SLPSGetFrontProcess(ProcessSerialNumber *);
extern int SLPSSetFrontProcessWithOptions(ProcessSerialNumber *, uint32_t, uint32_t), SLPSPostEventRecordTo(ProcessSerialNumber *, uint8_t *);
extern CFTypeRef SLEventCreateNextEvent(int);
extern CFTypeRef SLSWindowQueryWindows(int, CFArrayRef, uint32_t), SLSWindowQueryResultCopyWindows(CFTypeRef);
extern bool SLSWindowIteratorAdvance(CFTypeRef);
extern uint32_t SLSWindowIteratorGetWindowID(CFTypeRef), SLSWindowIteratorGetParentID(CFTypeRef);
extern int SLSWindowIteratorGetLevel(CFTypeRef, int), SLSWindowIteratorGetPID(CFTypeRef);
extern uint64_t SLSWindowIteratorGetTags(CFTypeRef);
extern CGRect SLSWindowIteratorGetBounds(CFTypeRef);
extern CFTypeRef SLSHWCaptureStreamCreateWithWindow(uint32_t, uint32_t, CFDictionaryRef, dispatch_queue_t, Frame);
extern int SLDisplayStreamStart(CFTypeRef), SLDisplayStreamStop(CFTypeRef);
extern uint32_t SLSCurrentCursorSeed(void);
extern int SLSGetGlobalCursorDataSize(int, int *), SLSGetGlobalCursorData(int, void *, int *, int *, CGRect *, CGPoint *, int *, int *, int *);
extern AXError _AXUIElementGetWindow(AXUIElementRef, uint32_t *);

typedef struct {
    DeskWindow w;
    CFTypeRef stream;
    IOSurfaceRef held[2];
    AXUIElementRef element;
    AXObserverRef observer;
    bool seen;
} Window;

static Window windows[DESK_ROOM];
static uint32_t count, pointer, closing[DESK_ROOM];
static int desk, server;
static bool dirty;
static dispatch_queue_t asking;

static Window *find(uint32_t id)
{
    for (uint32_t i = 0; i < count; i++)
        if (windows[i].w.id == id) return &windows[i];
    return nullptr;
}

static id make(const char *class) { return ((id (*)(Class, SEL))objc_msgSend)(objc_getClass(class), sel_registerName("new")); }
static void set(id object, const char *name, uintptr_t value) { ((void (*)(id, SEL, uintptr_t))objc_msgSend)(object, sel_registerName(name), value); }

static void log_in(char **v)
{
    const char *user = v[3];
    char *start[] = {"launchctl", "kickstart", "system/com.apple.WindowServer", nullptr};
    pid_t child;
    posix_spawn(&child, "/bin/launchctl", nullptr, nullptr, start, nullptr);
    waitpid(child, nullptr, 0);
    uid_t uid = (uid_t)atoi(v[4]);
    auditinfo_addr_t a = {.ai_auid = uid, .ai_asid = AU_ASSIGN_ASID, .ai_flags = 0x6030};
    setaudit_addr(&a, sizeof a);
    load_launchd_jobs_at_loginwindow_prompt(0);
    seteuid(uid);
    create_and_switch_to_per_session_launchd(user, 0);
    seteuid(0);
    server = SLSMainConnectionID();
    SLSSetLoginwindowConnection(server);
    SLSSetLoginName(server, user);
    const void *done = CFSTR("kCGSSessionLoginDoneKey"), *yes = kCFBooleanTrue;
    CFDictionaryRef state = CFDictionaryCreate(nullptr, &done, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SLSSessionSetCurrentSessionProperties(state);
    CFRelease(state);
    uint64_t click = 500000000;
    IOHIDSetParameter(NXOpenEventStatus(), CFSTR(kIOHIDClickTimeKey), &click, sizeof click);
    child = fork();
    if (!child) {
        setgid(20), setuid(uid);
        execl(v[0], v[0], v[1], v[2], nullptr);
        _exit(127);
    }
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
        int status;
        waitpid(child, &status, 0);
        fprintf(stderr, "desktop ended with status %x\n", status);
        exit(1);
    });
    id app = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    set(app, "setActivationPolicy:", 2);
    set(app, "run", 0);
}

static void add_display(uint32_t width, uint32_t height)
{
    id d = make("CGVirtualDisplayDescriptor"), s = make("CGVirtualDisplaySettings"), mode = make("CGVirtualDisplayMode");
    set(d, "setVendorID:", 0x5143), set(d, "setProductID:", 1), set(d, "setSerialNum:", 1);
    set(d, "setName:", (uintptr_t)CFSTR("Windows")), set(d, "setQueue:", (uintptr_t)dispatch_get_main_queue());
    set(d, "setMaxPixelsWide:", width), set(d, "setMaxPixelsHigh:", height);
    ((void (*)(id, SEL, CGSize))objc_msgSend)(d, sel_registerName("setSizeInMillimeters:"), CGSizeMake(width * 25.4 / 96, height * 25.4 / 96));
    mode = ((id (*)(id, SEL, uint32_t, uint32_t, double))objc_msgSend)(mode, sel_registerName("initWithWidth:height:refreshRate:"), width, height, 60);
    set(s, "setModes:", (uintptr_t)CFArrayCreate(nullptr, (const void **)&mode, 1, &kCFTypeArrayCallBacks));
    id display = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("CGVirtualDisplay"), sel_registerName("alloc"));
    display = ((id (*)(id, SEL, id))objc_msgSend)(display, sel_registerName("initWithDescriptor:"), d);
    set(display, "applySettings:", (uintptr_t)s);
}

static void watch(Window *w)
{
    uint32_t id = w->w.id;
    CFDictionaryRef options = CFDictionaryCreate(nullptr, (const void *[]){*(const void **)dlsym(RTLD_DEFAULT, "kCGDisplayStreamShowCursor")}, (const void *[]){kCFBooleanFalse}, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    w->stream = SLSHWCaptureStreamCreateWithWindow(id, 0, options, dispatch_get_main_queue(), ^(int status, uint64_t time, IOSurfaceRef surface, CFTypeRef update) {
        Window *at = find(id);
        if (!at || !surface) return;
        if (at->held[1]) CFRelease(at->held[1]);
        at->held[1] = at->held[0];
        at->held[0] = (IOSurfaceRef)CFRetain(surface);
        write(desk, &(DeskFrame){id, IOSurfaceGetID(surface)}, sizeof(DeskFrame));
    });
    CFRelease(options);
    if (w->stream) SLDisplayStreamStart(w->stream);
}

static void drop(Window *w)
{
    if (w->stream) SLDisplayStreamStop(w->stream), CFRelease(w->stream);
    for (int i = 0; i < 2; i++)
        if (w->held[i]) CFRelease(w->held[i]);
    if (w->observer) CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(w->observer), kCFRunLoopDefaultMode), CFRelease(w->observer);
    if (w->element) CFRelease(w->element);
}

static bool value(AXUIElementRef e, CFStringRef name, AXValueType type, void *out)
{
    CFTypeRef v;
    if (AXUIElementCopyAttributeValue(e, name, &v)) return false;
    bool ok = AXValueGetValue(v, type, out);
    CFRelease(v);
    return ok;
}

static void publish(void)
{
    DeskWindow list[DESK_ROOM];
    for (uint32_t i = 0; i < count; i++) list[i] = windows[i].w;
    write(desk, list, count * sizeof *list);
}

static void read_title(AXUIElementRef e, DeskWindow *w)
{
    CFTypeRef title;
    if (AXUIElementCopyAttributeValue(e, kAXTitleAttribute, &title)) return;
    CFStringGetCString(title, w->title, sizeof w->title, kCFStringEncodingUTF8);
    CFRelease(title);
}

static void name(uint32_t id, int tries)
{
    Window *w = find(id);
    if (!w) return;
    read_title(w->element, &w->w);
    publish();
    if (!*w->w.title && tries) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ name(id, tries - 1); });
}

static void renamed(AXObserverRef observer, AXUIElementRef e, CFStringRef what, void *id)
{
    name((uint32_t)(uintptr_t)id, 0);
}

static AXUIElementRef element(uint32_t id, pid_t pid)
{
    AXUIElementRef app = AXUIElementCreateApplication(pid), found = nullptr;
    CFTypeRef list;
    AXUIElementSetMessagingTimeout(app, 2);
    if (!AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &list)) {
        for (CFIndex i = 0; i < CFArrayGetCount(list) && !found; i++) {
            AXUIElementRef e = CFArrayGetValueAtIndex(list, i);
            uint32_t at;
            if (!_AXUIElementGetWindow(e, &at) && at == id) found = (AXUIElementRef)CFRetain(e);
        }
        CFRelease(list);
    }
    CFRelease(app);
    return found;
}

static void ask(uint32_t id, pid_t pid)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), asking, ^{
        AXUIElementRef e = element(id, pid);
        if (!e) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (find(id)) ask(id, pid);
            });
            return;
        }
        CFStringRef names[] = {kAXCloseButtonAttribute, kAXMinimizeButtonAttribute, kAXZoomButtonAttribute};
        __block DeskWindow w = {};
        CGPoint origin = {};
        value(e, kAXPositionAttribute, kAXValueTypeCGPoint, &origin);
        for (int i = 0; i < 3; i++) {
            CFTypeRef b;
            CGPoint p;
            CGSize s;
            if (AXUIElementCopyAttributeValue(e, names[i], &b)) continue;
            if (value(b, kAXPositionAttribute, kAXValueTypeCGPoint, &p) && value(b, kAXSizeAttribute, kAXValueTypeCGSize, &s)) {
                int16_t r[] = {(int16_t)(p.x - origin.x), (int16_t)(p.y - origin.y), (int16_t)s.width, (int16_t)s.height};
                memcpy(w.button[i], r, sizeof r);
            }
            CFRelease(b);
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            Window *at = find(id);
            if (!at || at->element) return (void)CFRelease(e);
            at->element = e;
            name(id, 60);
            if (!AXObserverCreate(pid, renamed, &at->observer)) {
                AXObserverAddNotification(at->observer, e, kAXTitleChangedNotification, (void *)(uintptr_t)id);
                CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(at->observer), kCFRunLoopDefaultMode);
            }
            memcpy(at->w.button, w.button, sizeof w.button);
            publish();
        });
    });
}

static void quit(pid_t pid)
{
    AEAddressDesc to;
    AppleEvent event;
    AECreateDesc(typeKernelProcessID, &pid, sizeof pid, &to);
    AECreateAppleEvent(kCoreEventClass, kAEQuitApplication, &to, kAutoGenerateReturnID, kAnyTransactionID, &event);
    AESendMessage(&event, nullptr, kAENoReply, kAEDefaultTimeout);
    AEDisposeDesc(&to);
    AEDisposeDesc(&event);
}

static void find_pointer(void)
{
    CFArrayRef all = CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
    for (CFIndex i = 0; i < CFArrayGetCount(all); i++) {
        CFDictionaryRef w = CFArrayGetValueAtIndex(all, i);
        int level;
        CFNumberGetValue(CFDictionaryGetValue(w, kCGWindowLayer), kCFNumberIntType, &level);
        if (level == CGWindowLevelForKey(kCGCursorWindowLevelKey)) CFNumberGetValue(CFDictionaryGetValue(w, kCGWindowNumber), kCFNumberIntType, &pointer);
    }
    CFRelease(all);
}

static void subscribe(void)
{
    CFArrayRef all = CGWindowListCreate(kCGWindowListOptionAll, kCGNullWindowID);
    CFIndex n = CFArrayGetCount(all);
    uint32_t ids[1024];
    if (n > 1024) n = 1024;
    for (CFIndex i = 0; i < n; i++) ids[i] = (uint32_t)(uintptr_t)CFArrayGetValueAtIndex(all, i);
    SLSRequestNotificationsForWindows(server, ids, (int)n);
    CFRelease(all);
}

static void focus(const Window *w)
{
    int owner;
    ProcessSerialNumber psn;
    uint8_t event[0xf8] = {[4] = 0xf8, [0x3a] = 0x10};
    if (SLSGetWindowOwner(server, w->w.id, &owner) || SLSGetConnectionPSN(owner, &psn)) return;
    SLSOrderWindow(server, w->w.id, 1, 0);
    SLPSSetFrontProcessWithOptions(&psn, w->w.id, 0x200);
    memset(event + 0x20, 0xff, 0x10);
    memcpy(event + 0x3c, &w->w.id, 4);
    for (uint8_t i = 1; i <= 2; i++) event[8] = i, SLPSPostEventRecordTo(&psn, event);
    if (w->element) AXUIElementPerformAction(w->element, kAXRaiseAction);
}

static void want(CFMutableArrayRef list, uint32_t id)
{
    CFNumberRef v = CFNumberCreate(nullptr, kCFNumberSInt32Type, &id);
    if (!CFArrayContainsValue(list, CFRangeMake(0, CFArrayGetCount(list)), v)) CFArrayAppendValue(list, v);
    CFRelease(v);
}

static void scan(void)
{
    subscribe();
    CFMutableArrayRef wanted = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    CFArrayRef shown = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    Window next[DESK_ROOM];
    uint32_t n = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(shown); i++) want(wanted, (uint32_t)(uintptr_t)CFArrayGetValueAtIndex(shown, i));
    for (uint32_t i = 0; i < count; i++) {
        windows[i].seen = false;
        if (windows[i].w.flags & DESK_HIDDEN) want(wanted, windows[i].w.id);
    }
    CFTypeRef found = SLSWindowQueryWindows(server, wanted, (uint32_t)CFArrayGetCount(wanted)), each = SLSWindowQueryResultCopyWindows(found);
    while (SLSWindowIteratorAdvance(each) && n < DESK_ROOM) {
        pid_t pid = SLSWindowIteratorGetPID(each);
        int level = SLSWindowIteratorGetLevel(each, 0);
        uint32_t id = SLSWindowIteratorGetWindowID(each);
        CGRect b = SLSWindowIteratorGetBounds(each);
        bool bar = !pid && level == CGWindowLevelForKey(kCGMainMenuWindowLevelKey);
        if ((!pid && !bar) || pid == getpid() || level < 0) continue;
        Window *old = find(id), *w = &next[n];
        *w = old ? *old : (Window){};
        if (old) old->seen = true;
        w->w.id = id, w->w.pid = (uint32_t)pid, w->w.level = level, w->w.parent = SLSWindowIteratorGetParentID(each);
        w->w.x = (int32_t)b.origin.x, w->w.y = (int32_t)b.origin.y, w->w.width = (int32_t)b.size.width, w->w.height = (int32_t)b.size.height;
        w->w.flags = (w->w.flags & DESK_HIDDEN) | (!w->w.parent && !level && SLSWindowIteratorGetTags(each) & 1 ? DESK_MAIN : bar ? DESK_BAR : 0);
        n++;
    }
    for (uint32_t i = 0; i < count; i++)
        if (!windows[i].seen) drop(&windows[i]);
    memcpy(windows, next, n * sizeof *next);
    count = n;
    publish();
    ProcessSerialNumber front = {};
    for (uint32_t i = 0; i < n; i++) {
        if (windows[i].stream) continue;
        watch(&windows[i]);
        if (!(windows[i].w.flags & DESK_MAIN)) continue;
        ask(windows[i].w.id, (pid_t)windows[i].w.pid);
        if (SLPSGetFrontProcess(&front) || !front.lowLongOfPSN) focus(&windows[i]);
    }
    for (uint32_t i = 0; i < DESK_ROOM; i++) {
        bool open = false;
        for (uint32_t k = 0; k < n; k++) open |= windows[k].w.pid == closing[i] && windows[k].w.flags & DESK_MAIN;
        if (closing[i] && !open) quit((pid_t)closing[i]), closing[i] = 0;
    }
    CFRelease(each), CFRelease(found), CFRelease(shown), CFRelease(wanted);
}

static void send_cursor(void)
{
    static DeskCursor c;
    uint32_t seed = SLSCurrentCursorSeed();
    int size = 0, row, depth, parts, bits;
    CGRect r;
    CGPoint spot;
    if (seed == c.seed || SLSGetGlobalCursorDataSize(server, &size) || size <= 0) return;
    uint8_t *data = malloc((size_t)size);
    if (!SLSGetGlobalCursorData(server, data, &size, &row, &r, &spot, &depth, &parts, &bits) && depth == 32 && r.size.width <= CURSOR_ROOM && r.size.height <= CURSOR_ROOM) {
        c.seed = seed, c.width = (uint32_t)r.size.width, c.height = (uint32_t)r.size.height;
        c.x = (int32_t)spot.x, c.y = (int32_t)spot.y;
        for (uint32_t y = 0; y < c.height; y++) memcpy(c.pixels + y * c.width, data + y * (size_t)row, c.width * 4);
        write(desk, &c, sizeof c);
    }
    free(data);
}

static void changed(uint32_t type, void *data, size_t size, void *context)
{
    if (dirty || (size == 4 && *(uint32_t *)data == pointer)) return;
    dirty = true;
    dispatch_async(dispatch_get_main_queue(), ^{
        dirty = false;
        scan();
    });
}

static void drain(CFMachPortRef port, void *message, CFIndex size, void *context)
{
    for (CFTypeRef e; (e = SLEventCreateNextEvent(server));) CFRelease(e);
}

static void move(AXUIElementRef e, const DeskOrder *o)
{
    CGPoint p = {o->x, o->y};
    CGSize s = {o->width, o->height};
    AXValueRef at = AXValueCreate(kAXValueTypeCGPoint, &p), size = AXValueCreate(kAXValueTypeCGSize, &s);
    AXUIElementSetAttributeValue(e, kAXPositionAttribute, at);
    AXUIElementSetAttributeValue(e, kAXSizeAttribute, size);
    AXUIElementSetAttributeValue(e, kAXPositionAttribute, at);
    CFRelease(at), CFRelease(size);
}

static void shut(Window *w)
{
    CFTypeRef b;
    uint32_t i = 0;
    if (!w->element || AXUIElementCopyAttributeValue(w->element, kAXCloseButtonAttribute, &b)) return;
    while (i < DESK_ROOM - 1 && closing[i] && closing[i] != w->w.pid) i++;
    closing[i] = w->w.pid;
    AXUIElementPerformAction(b, kAXPressAction);
    CFRelease(b);
}

static void obey(const DeskOrder *o)
{
    if (o->kind == ORDER_CURSOR) return send_cursor();
    if (o->kind == ORDER_THEME) return SLSSetAppearanceThemeLegacy(o->id);
    Window *w = find(o->id);
    if (!w) return;
    switch (o->kind) {
    case ORDER_FOCUS: focus(w); break;
    case ORDER_BOUNDS:
        if (w->element) move(w->element, o);
        break;
    case ORDER_CLOSE: shut(w); break;
    case ORDER_HIDE:
        w->w.flags |= DESK_HIDDEN;
        SLSOrderWindow(server, w->w.id, 0, 0);
        break;
    case ORDER_SHOW:
        w->w.flags &= ~DESK_HIDDEN;
        focus(w);
        break;
    }
}

int main(int n, char **v)
{
    mach_port_t port;
    if (n == 5) log_in(v);
    if (n != 3) return 2;
    server = SLSMainConnectionID();
    desk = open("/dev/windows", O_RDWR);
    asking = dispatch_queue_create("accessibility", nullptr);
    add_display((uint32_t)atoi(v[1]), (uint32_t)atoi(v[2]));
    SLSGetEventPort(server, &port);
    CFRunLoopAddSource(CFRunLoopGetMain(), CFMachPortCreateRunLoopSource(nullptr, CFMachPortCreateWithPort(nullptr, port, drain, nullptr, nullptr), 0), kCFRunLoopCommonModes);
    for (uint32_t i = 800; i < 830; i++) SLSRegisterNotifyProc(changed, i, nullptr);
    find_pointer();
    SLSSetSpaceManagementMode(server, 1);
    scan();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        DeskOrder o;
        while (read(desk, &o, sizeof o) == sizeof o) {
            const DeskOrder *one = &o;
            dispatch_sync(dispatch_get_main_queue(), ^{ obey(one); });
        }
    });
    CFRunLoopRun();
}
