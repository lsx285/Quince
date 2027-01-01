#include <IOKit/IOKitLib.h>
#include <stdio.h>
int main(void)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    io_name_t name = "", class = "";
    IORegistryEntryGetName(s, name);
    IOObjectGetClass(s, class);
    CFTypeRef id = IORegistryEntryCreateCFProperty(s, CFSTR("IOPlatformUUID"), 0, 0);
    CFMutableDictionaryRef all = 0;
    kern_return_t r = IORegistryEntryCreateCFProperties(s, &all, 0, 0);
    printf("service %x name %s class %s all %x count %ld\n", s, name, class, r, all ? CFDictionaryGetCount(all) : -1);
    CFShow(id);
    io_iterator_t it = 0;
    r = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOMedia"), &it);
    printf("media %x next %x\n", r, IOIteratorNext(it));
    r = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOService"), &it);
    for (io_object_t o; (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        io_string_t path = "";
        IORegistryEntryGetPath(o, kIOServicePlane, path);
        printf("%s conforms %d\n", path, IOObjectConformsTo(o, "IORegistryEntry"));
    }
    printf("options %x missing %x\n", IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options"), IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/nope"));
}
