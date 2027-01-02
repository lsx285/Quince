#include "desk.h"
#include <ApplicationServices/ApplicationServices.h>
#include <CoreServices/CoreServices.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

static int desk;

static OSErr show(const AppleEvent *event, AppleEvent *reply, SRefCon reveal)
{
    AEDescList list;
    SInt32 n = 0;
    (void)reply;
    if (AEGetParamDesc(event, keyDirectObject, typeAEList, &list)) return noErr;
    AECountItems(&list, &n);
    for (SInt32 i = 1; i <= n; i++) {
        DeskShow s = {.reveal = reveal != nullptr};
        char url[sizeof s.path];
        AEKeyword key;
        DescType type;
        Size size;
        if (AEGetNthPtr(&list, i, typeFileURL, &key, &type, url, sizeof url, &size) || size > (Size)sizeof url) continue;
        CFURLRef file = CFURLCreateWithBytes(nullptr, (UInt8 *)url, size, kCFStringEncodingUTF8, nullptr);
        if (!file) continue;
        if (CFURLGetFileSystemRepresentation(file, true, (UInt8 *)s.path, sizeof s.path)) write(desk, &s, sizeof s);
        CFRelease(file);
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
    AEInstallEventHandler(kCoreEventClass, kAEOpenDocuments, NewAEEventHandlerUPP(show), nullptr, false);
    AEInstallEventHandler(kAEMiscStandards, kAEMakeObjectsVisible, NewAEEventHandlerUPP(show), (SRefCon)1, false);
    AEInstallEventHandler(kInternetEventClass, kAEGetURL, NewAEEventHandlerUPP(browse), nullptr, false);
    id app = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    ((void (*)(id, SEL))objc_msgSend)(app, sel_registerName("run"));
}
