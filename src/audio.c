#define COBJMACROS
#include "file.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>

#pragma comment(lib, "ole32")
#pragma comment(lib, "avrt")

enum { ROOM = 32768, MARGIN = 480, RATE = 48000, SETTLE = 20000000 };

static const GUID enumerator_class = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID enumerator_id = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID client_id = {0x7ED4EE07, 0x8E67, 0x4CD4, {0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42}};
static const GUID clock_id = {0xCD63314F, 0x3FBA, 0x4A1B, {0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7}};
static const GUID render_id = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};

typedef struct Ring {
    _Atomic u32 head, tail;
    _Atomic u32 block;
    _Atomic double pace;
    _Atomic bool idle;
    u64 frames[ROOM];
} Ring;

u64 audio_read(void *buf, u64 n)
{
    double pace = K->audio->pace;
    n = min(n, sizeof pace);
    memcpy(buf, &pace, n);
    return n;
}

u64 audio_write(const void *buf, u64 n)
{
    Ring *r = K->audio;
    u32 head = r->head, count = (u32)min(n / 8, ROOM - (head - r->tail)), at = head % ROOM, first = min(count, ROOM - at);
    memcpy(r->frames + at, buf, first * 8ull);
    memcpy(r->frames, (const u64 *)buf + first, (count - first) * 8ull);
    r->block = count;
    r->head = head + count;
    if (r->idle) {
        lock();
        wake_all(r);
        unlock();
    }
    return n;
}

static void fill(Ring *r, u64 *out, u32 n, u32 *delay)
{
    u32 tail = r->tail, have = r->head - tail, block = r->block;
    if (!have) *delay = MARGIN;
    u32 wait = min(n, *delay);
    memset(out, 0, wait * 8ull);
    *delay -= wait, out += wait, n -= wait;
    if (have > 2 * (block + MARGIN) + n) tail += have - block - MARGIN, have = block + MARGIN;
    u32 count = min(n, have), at = tail % ROOM, first = min(count, ROOM - at);
    memcpy(out, r->frames + at, first * 8ull);
    memcpy(out + first, r->frames, (count - first) * 8ull);
    memset(out + count, 0, (n - count) * 8ull);
    r->tail = tail + count;
}

static void measure(Ring *r, IAudioClock *clock, u64 rate, u64 *from)
{
    u64 at, when;
    if (FAILED(IAudioClock_GetPosition(clock, &at, &when)) || !at) return;
    if (!from[1]) from[0] = at, from[1] = when;
    else if (when - from[1] > SETTLE) r->pace = (double)(when - from[1]) * (double)rate / ((double)(at - from[0]) * 1e7);
}

static HRESULT play(Ring *r, IMMDeviceEnumerator *all, HANDLE ready)
{
    static const WAVEFORMATEX format = {WAVE_FORMAT_IEEE_FLOAT, 2, RATE, RATE * 8, 8, 32};
    IMMDevice *device = nullptr;
    IAudioClient3 *c = nullptr;
    IAudioRenderClient *out = nullptr;
    IAudioClock *clock = nullptr;
    u64 rate, from[2] = {};
    u32 room, queued, quiet = 0, delay = MARGIN;
    HRESULT e = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, eRender, eConsole, &device);
    if (SUCCEEDED(e)) e = IMMDevice_Activate(device, &client_id, CLSCTX_ALL, nullptr, (void **)&c);
    if (SUCCEEDED(e)) e = IAudioClient3_Initialize(c, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 0, 0, &format, nullptr);
    if (SUCCEEDED(e)) e = IAudioClient3_SetEventHandle(c, ready);
    if (SUCCEEDED(e)) e = IAudioClient3_GetBufferSize(c, &room);
    if (SUCCEEDED(e)) e = IAudioClient3_GetService(c, &render_id, (void **)&out);
    if (SUCCEEDED(e)) e = IAudioClient3_GetService(c, &clock_id, (void **)&clock);
    if (SUCCEEDED(e)) e = IAudioClock_GetFrequency(clock, &rate);
    if (SUCCEEDED(e)) e = IAudioClient3_Start(c);
    while (SUCCEEDED(e) && quiet < RATE) {
        if (WaitForSingleObject(ready, 1000)) break;
        if (FAILED(e = IAudioClient3_GetCurrentPadding(c, &queued)) || room == queued) continue;
        u32 n = room - queued;
        BYTE *to;
        if (FAILED(e = IAudioRenderClient_GetBuffer(out, n, &to))) break;
        quiet = r->head == r->tail ? quiet + n : 0;
        fill(r, (u64 *)to, n, &delay);
        measure(r, clock, rate, from);
        e = IAudioRenderClient_ReleaseBuffer(out, n, 0);
    }
    if (clock) IAudioClock_Release(clock);
    if (out) IAudioRenderClient_Release(out);
    if (c) IAudioClient3_Stop(c), IAudioClient3_Release(c);
    if (device) IMMDevice_Release(device);
    return e;
}

static DWORD WINAPI speaker(void *arg)
{
    Ring *r = arg;
    IMMDeviceEnumerator *all;
    DWORD group = 0;
    lock();
    kernel_thread();
    unlock();
    HRESULT e = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(e)) e = CoCreateInstance(&enumerator_class, nullptr, CLSCTX_ALL, &enumerator_id, (void **)&all);
    if (FAILED(e)) return tracef("no Windows audio (%lx)\n", e), 0;
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    AvSetMmThreadCharacteristicsW(L"Pro Audio", &group);
    for (;;) {
        lock();
        while (r->idle = true, r->head == r->tail) sleep_on(r, FOREVER);
        r->idle = false;
        unlock();
        if (SUCCEEDED(e = play(r, all, ready))) continue;
        tracef("Windows audio stopped (%lx)\n", e);
        Sleep(1000);
        r->tail = r->head;
    }
}

void audio_start(void)
{
    K->audio = kalloc(sizeof(Ring));
    K->audio->pace = 1;
    CloseHandle(CreateThread(nullptr, 0, speaker, K->audio, 0, nullptr));
}
