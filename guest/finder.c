#include "desk.h"
#include <ApplicationServices/ApplicationServices.h>
#include <CoreServices/CoreServices.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

static int desk;

static id get(id object, const char *name) { return ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName(name)); }

static void show_file(const char *url, long size, bool reveal)
{
    DeskShow s = {.reveal = reveal};
    CFURLRef file = CFURLCreateWithBytes(nullptr, (const UInt8 *)url, size, kCFStringEncodingUTF8, nullptr);
    if (!file) return;
    if (CFURLGetFileSystemRepresentation(file, true, (UInt8 *)s.path, sizeof s.path)) write(desk, &s, sizeof s);
    CFRelease(file);
}

static void show_board(id board, bool reveal)
{
    CFArrayRef items = (CFArrayRef)get(board, "pasteboardItems");
    for (CFIndex i = 0; items && i < CFArrayGetCount(items); i++) {
        char url[3072];
        CFStringRef text = ((CFStringRef (*)(id, SEL, CFStringRef))objc_msgSend)((id)CFArrayGetValueAtIndex(items, i), sel_registerName("stringForType:"), CFSTR("public.file-url"));
        if (text && CFStringGetCString(text, url, sizeof url, kCFStringEncodingUTF8)) show_file(url, (long)strlen(url), reveal);
    }
}

static void open_service(id self, SEL name, id board, id data, id *error) { show_board(board, false); }
static void reveal_service(id self, SEL name, id board, id data, id *error) { show_board(board, true); }

static OSErr show(const AppleEvent *event, AppleEvent *reply, SRefCon reveal)
{
    AEDescList list;
    long n = 0;
    (void)reply;
    if (AEGetParamDesc(event, keyDirectObject, typeAEList, &list)) return noErr;
    AECountItems(&list, &n);
    for (long i = 1; i <= n; i++) {
        char url[3072];
        AEKeyword key;
        DescType type;
        Size size;
        if (AEGetNthPtr(&list, i, typeFileURL, &key, &type, url, sizeof url, &size) || size > (Size)sizeof url) continue;
        show_file(url, size, reveal != nullptr);
    }
    AEDisposeDesc(&list);
    return noErr;
}

static OSErr browse(const AppleEvent *event, AppleEvent *reply, SRefCon context)
{
    DeskShow s = {.link = true};
    DescType type;
    Size size;
    (void)reply, (void)context;
    if (!AEGetParamPtr(event, keyDirectObject, typeUTF8Text, &type, s.path, sizeof s.path - 1, &size) && size < (Size)sizeof s.path) write(desk, &s, sizeof s);
    return noErr;
}

int main(void)
{
    desk = open("/dev/windows", O_WRONLY);
    id app = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    get(app, "finishLaunching");
    AEInstallEventHandler(kCoreEventClass, kAEOpenDocuments, NewAEEventHandlerUPP(show), nullptr, false);
    AEInstallEventHandler(kAEMiscStandards, kAEMakeObjectsVisible, NewAEEventHandlerUPP(show), (SRefCon)1, false);
    AEInstallEventHandler(kInternetEventClass, kAEGetURL, NewAEEventHandlerUPP(browse), nullptr, false);
    Class services = objc_allocateClassPair(objc_getClass("NSObject"), "Services", 0);
    class_addMethod(services, sel_registerName("open:userData:error:"), (IMP)open_service, "v@:@@^@");
    class_addMethod(services, sel_registerName("reveal:userData:error:"), (IMP)reveal_service, "v@:@@^@");
    objc_registerClassPair(services);
    ((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("setServicesProvider:"), get((id)services, "new"));
    get(app, "run");
}
