#include "kern.h"
#include "jit.h"
#include <winioctl.h>

#define BOOT (*(volatile u32 *)0x7FFE02C4)

extern IMAGE_DOS_HEADER __ImageBase;

static void create(Stored *s, Head *want, u64 size)
{
    if (want->start == cache_base) want->stamp = cache_stamp();
    wchar_t path[MAX_PATH + 64];
    vfs_root(path);
    swprintf(path + wcslen(path), 64, L"\\private\\var\\db\\%016llx.code", want->id[0]);
    HANDLE f;
    while ((f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr)) == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) Sleep(10);
    if (f == INVALID_HANDLE_VALUE) die("cannot open the translated code (%lu)", GetLastError());
    Head h = {};
    DWORD n;
    ReadFile(f, &h, sizeof h, &n, nullptr);
    if (memcmp(&h, want, offsetof(Head, clean)) || (!h.clean && h.boot != BOOT)) {
        LARGE_INTEGER zero = {}, end = {.QuadPart = (i64)size};
        SetFilePointerEx(f, zero, nullptr, FILE_BEGIN);
        if (!SetEndOfFile(f) || !DeviceIoControl(f, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &n, nullptr) || !SetFilePointerEx(f, end, nullptr, FILE_BEGIN) || !SetEndOfFile(f))
            die("cannot create the translated code (%lu)", GetLastError());
        h = *want;
    }
    h.clean = false;
    h.boot = BOOT;
    SetFilePointerEx(f, (LARGE_INTEGER){}, nullptr, FILE_BEGIN);
    WriteFile(f, &h, sizeof h, &n, nullptr);
    FlushFileBuffers(f);
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_EXECUTE_READWRITE, 0, 0, nullptr), g = CreateMutexW(nullptr, FALSE, nullptr), me = GetCurrentProcess();
    if (!m || !g || !DuplicateHandle(me, f, server(), &s->file, 0, FALSE, DUPLICATE_SAME_ACCESS) || !DuplicateHandle(me, g, server(), &s->guard, 0, FALSE, DUPLICATE_SAME_ACCESS)
        || !DuplicateHandle(me, m, server(), &s->section, 0, FALSE, DUPLICATE_SAME_ACCESS))
        die("cannot share the translated code (%lu)", GetLastError());
    CloseHandle(f), CloseHandle(g), CloseHandle(m);
    memcpy(s->id, want->id, sizeof s->id);
}

void store_open(Head *want, u64 size, HANDLE *section, HANDLE *guard)
{
    want->build = ((IMAGE_NT_HEADERS *)((u8 *)&__ImageBase + __ImageBase.e_lfanew))->FileHeader.TimeDateStamp;
    lock();
    Stored *s = K->stores;
    while (s->section && memcmp(s->id, want->id, sizeof s->id))
        if (++s == K->stores + countof(K->stores)) die("too many library caches");
    if (!s->section) create(s, want, size);
    HANDLE me = GetCurrentProcess();
    if (!DuplicateHandle(server(), s->section, me, section, 0, FALSE, DUPLICATE_SAME_ACCESS) || !DuplicateHandle(server(), s->guard, me, guard, 0, FALSE, DUPLICATE_SAME_ACCESS))
        die("cannot open the translated code (%lu)", GetLastError());
    unlock();
}

void stores_save(void)
{
    for (Stored *s = K->stores; s < K->stores + countof(K->stores) && s->section; s++) {
        Head *h = MapViewOfFile(s->section, FILE_MAP_WRITE, 0, 0, 0);
        if (!h || !FlushViewOfFile(h, 0) || !FlushFileBuffers(s->file)) continue;
        h->clean = true;
        FlushViewOfFile(h, sizeof *h);
        FlushFileBuffers(s->file);
    }
}
