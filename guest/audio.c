#include <CoreAudio/AudioServerPlugIn.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <unistd.h>

enum { DEVICE = 2, STREAM, RATE = 48000, FRAME = 8, PERIOD = 16384, NONE = ~0u };

static atomic_int clients;
static uint64_t edge, period, nominal;
static Float64 passed;
static int output = -1;

static const AudioStreamBasicDescription format = {
    RATE, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked, FRAME, 1, FRAME, 2, 32, 0,
};

static UInt32 number(void *out, UInt32 v) { return *(UInt32 *)out = v, 4; }
static UInt32 string(void *out, CFStringRef v) { return *(CFStringRef *)out = v, sizeof v; }

static UInt32 get(AudioObjectID id, const AudioObjectPropertyAddress *a, const void *with, void *out)
{
    bool device = id == DEVICE, input = a->mScope == kAudioObjectPropertyScopeInput;
    if (id < kAudioObjectPlugInObject || id > STREAM) return NONE;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return number(out, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return number(out, device ? kAudioDeviceClassID : id == STREAM ? kAudioStreamClassID : kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: return number(out, id - 1);
    case kAudioObjectPropertyOwnedObjects: return id == STREAM || input ? 0 : number(out, id + 1);
    case kAudioObjectPropertyManufacturer: return string(out, CFSTR("Quince"));
    case kAudioObjectPropertyName: return string(out, CFSTR("Windows Audio"));
    }
    if (id == kAudioObjectPlugInObject) switch (a->mSelector) {
    case kAudioPlugInPropertyDeviceList: return number(out, DEVICE);
    case kAudioPlugInPropertyTranslateUIDToDevice: return number(out, with && CFEqual(*(CFStringRef *)with, CFSTR("quince.audio")) ? DEVICE : 0);
    case kAudioPlugInPropertyResourceBundle: return string(out, CFSTR(""));
    default: return NONE;
    }
    if (device) switch (a->mSelector) {
    case kAudioDevicePropertyDeviceUID: return string(out, CFSTR("quince.audio"));
    case kAudioDevicePropertyModelUID: return string(out, CFSTR("quince.audio.model"));
    case kAudioDevicePropertyTransportType: return number(out, kAudioDeviceTransportTypeBuiltIn);
    case kAudioDevicePropertyRelatedDevices: return number(out, DEVICE);
    case kAudioDevicePropertyDeviceIsAlive: case kAudioDevicePropertyClockIsStable: return number(out, 1);
    case kAudioDevicePropertyDeviceIsRunning: return number(out, clients > 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice: case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return number(out, !input);
    case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyLatency: case kAudioDevicePropertySafetyOffset: case kAudioDevicePropertyIsHidden: return number(out, 0);
    case kAudioDevicePropertyStreams: return input ? 0 : number(out, STREAM);
    case kAudioObjectPropertyControlList: return 0;
    case kAudioDevicePropertyNominalSampleRate: return *(Float64 *)out = RATE, sizeof(Float64);
    case kAudioDevicePropertyAvailableNominalSampleRates: return *(AudioValueRange *)out = (AudioValueRange){RATE, RATE}, sizeof(AudioValueRange);
    case kAudioDevicePropertyPreferredChannelsForStereo: return ((UInt32 *)out)[0] = 1, ((UInt32 *)out)[1] = 2, 8;
    case kAudioDevicePropertyZeroTimeStampPeriod: return number(out, PERIOD);
    case kAudioDevicePropertyPreferredChannelLayout:
        *(AudioChannelLayout *)out = (AudioChannelLayout){.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo};
        return offsetof(AudioChannelLayout, mChannelDescriptions);
    default: return NONE;
    }
    switch (a->mSelector) {
    case kAudioStreamPropertyIsActive: case kAudioStreamPropertyStartingChannel: return number(out, 1);
    case kAudioStreamPropertyDirection: case kAudioStreamPropertyLatency: return number(out, 0);
    case kAudioStreamPropertyTerminalType: return number(out, kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: return *(AudioStreamBasicDescription *)out = format, sizeof format;
    case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
        *(AudioStreamRangedDescription *)out = (AudioStreamRangedDescription){format, {RATE, RATE}};
        return sizeof(AudioStreamRangedDescription);
    default: return NONE;
    }
}

static Boolean has(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a)
{
    UInt64 v[16];
    return get(id, a, NULL, v) != NONE;
}

static OSStatus settable(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out)
{
    *out = false;
    return has(d, id, pid, a) ? noErr : kAudioHardwareUnknownPropertyError;
}

static OSStatus size_of(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 n, const void *with, UInt32 *size)
{
    UInt64 v[16];
    *size = get(id, a, n ? with : NULL, v);
    return *size == NONE ? kAudioHardwareUnknownPropertyError : noErr;
}

static OSStatus read_property(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 n, const void *with, UInt32 room, UInt32 *size, void *out)
{
    UInt64 v[16];
    UInt32 got = get(id, a, n ? with : NULL, v);
    if (got == NONE) return kAudioHardwareUnknownPropertyError;
    *size = got < room ? got : room;
    memcpy(out, v, *size);
    return noErr;
}

static OSStatus write_property(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 n, const void *with, UInt32 size, const void *data)
{
    return has(d, id, pid, a) ? noErr : kAudioHardwareUnknownPropertyError;
}

static OSStatus start(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 client)
{
    if (atomic_fetch_add(&clients, 1)) return noErr;
    edge = mach_absolute_time();
    passed = 0;
    period = nominal;
    return noErr;
}

static OSStatus stop(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 client)
{
    atomic_fetch_sub(&clients, 1);
    return noErr;
}

static OSStatus stamp(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 client, Float64 *sample, UInt64 *host, UInt64 *seed)
{
    while (mach_absolute_time() - edge >= period) {
        Float64 pace;
        edge += period;
        passed += PERIOD;
        if (read(output, &pace, sizeof pace) == sizeof pace) period = (uint64_t)((Float64)nominal * pace);
    }
    *sample = passed;
    *host = edge;
    *seed = 1;
    return noErr;
}

static OSStatus will(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 client, UInt32 op, Boolean *yes, Boolean *in_place)
{
    *yes = op == kAudioServerPlugInIOOperationWriteMix;
    *in_place = true;
    return noErr;
}

static OSStatus around(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) { return noErr; }

static OSStatus transfer(AudioServerPlugInDriverRef d, AudioObjectID id, AudioObjectID stream, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *data, void *second)
{
    if (op == kAudioServerPlugInIOOperationWriteMix) write(output, data, frames * FRAME);
    return noErr;
}

static OSStatus initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host)
{
    mach_timebase_info_data_t t;
    mach_timebase_info(&t);
    nominal = (UInt64)PERIOD * 1000000000 / RATE * t.denom / t.numer;
    output = open("/dev/audio", O_RDWR | O_CLOEXEC);
    return output < 0 ? kAudioHardwareUnspecifiedError : noErr;
}

static OSStatus create(AudioServerPlugInDriverRef d, CFDictionaryRef what, const AudioServerPlugInClientInfo *by, AudioObjectID *id) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus destroy(AudioServerPlugInDriverRef d, AudioObjectID id) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus client(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *who) { return noErr; }
static OSStatus configure(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 action, void *info) { return noErr; }
static ULONG keep(void *d) { return 1; }
static HRESULT query(void *d, REFIID id, LPVOID *out);

static AudioServerPlugInDriverInterface table = {
    NULL, query, keep, keep, initialize, create, destroy, client, client, configure, configure,
    has, settable, size_of, read_property, write_property, start, stop, stamp, will, around, transfer, around,
};
static AudioServerPlugInDriverInterface *driver = &table;

static HRESULT query(void *d, REFIID id, LPVOID *out)
{
    CFUUIDRef want = CFUUIDCreateFromUUIDBytes(NULL, id);
    bool known = CFEqual(want, IUnknownUUID) || CFEqual(want, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(want);
    *out = known ? &driver : NULL;
    return known ? S_OK : E_NOINTERFACE;
}

__attribute__((visibility("default"))) void *quince_audio(CFAllocatorRef allocator, CFUUIDRef type)
{
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? &driver : NULL;
}
