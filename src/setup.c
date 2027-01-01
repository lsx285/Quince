#include "kern.h"
#include <winioctl.h>

enum { LINK_DATA = 16384 };

static void copy_link(const wchar_t *from, const wchar_t *to)
{
    static u8 data[LINK_DATA];
    DWORD n;
    HANDLE a = CreateFileW(from, FILE_READ_ATTRIBUTES, 7, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    HANDLE b = CreateFileW(to, FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA, 7, nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (b != INVALID_HANDLE_VALUE) {
        if (!DeviceIoControl(a, FSCTL_GET_REPARSE_POINT, nullptr, 0, data, LINK_DATA, &n, nullptr) || !DeviceIoControl(b, FSCTL_SET_REPARSE_POINT, data, n, nullptr, 0, &n, nullptr)) die("cannot copy the link %ls (%lu)", from, GetLastError());
        CloseHandle(b);
    }
    CloseHandle(a);
}

static void copy_tree(const wchar_t *from, const wchar_t *to)
{
    wchar_t a[1024], b[1024];
    WIN32_FIND_DATAW d;
    CreateDirectoryW(to, nullptr);
    swprintf(a, countof(a), L"%ls\\*", from);
    HANDLE h = FindFirstFileW(a, &d);
    if (h == INVALID_HANDLE_VALUE) die("cannot list %ls (%lu)", from, GetLastError());
    do {
        if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
        swprintf(a, countof(a), L"%ls\\%ls", from, d.cFileName);
        swprintf(b, countof(b), L"%ls\\%ls", to, d.cFileName);
        if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) copy_link(a, b);
        else if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) copy_tree(a, b);
        else if (!CopyFileW(a, b, TRUE) && GetLastError() != ERROR_FILE_EXISTS) die("cannot copy %ls (%lu)", a, GetLastError());
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

static void add_line(const wchar_t *root, const wchar_t *file, const char *line)
{
    wchar_t path[MAX_PATH];
    swprintf(path, countof(path), L"%ls\\private\\etc\\%ls", root, file);
    View v = map_file(path);
    u64 n = strlen(line);
    for (u64 i = 0; i + n <= v.size; i++)
        if (!memcmp(v.data + i, line, n)) return;
    UnmapViewOfFile(v.data);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD done;
    if (!WriteFile(h, line, (DWORD)n, &done, nullptr)) die("cannot extend %ls (%lu)", path, GetLastError());
    CloseHandle(h);
}

void prepare(const wchar_t *dir)
{
    static const wchar_t *const extra[] = {L"Users\\quince", L"Users\\quince\\Library", L"Users\\quince\\Library\\Caches", L"Users\\quince\\Library\\Preferences", L"Users\\quince\\Library\\Developer", L"private\\var\\select", L"private\\var\\folders", L"private\\var\\run", L"private\\var\\db"};
    wchar_t root[MAX_PATH], from[MAX_PATH], path[MAX_PATH];
    GetFullPathNameW(dir, MAX_PATH, root, nullptr);
    swprintf(from, countof(from), L"\\\\?\\%ls\\System\\Library\\Templates\\Data", root);
    swprintf(path, countof(path), L"\\\\?\\%ls", root);
    copy_tree(from, path);
    for (u32 i = 0; i < countof(extra); i++) {
        swprintf(path, countof(path), L"%ls\\%ls", root, extra[i]);
        CreateDirectoryW(path, nullptr);
    }
    swprintf(from, countof(from), L"%ls\\System\\Volumes\\*", root);
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(from, &d);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            swprintf(path, countof(path), L"%ls\\System\\Volumes\\%ls", root, d.cFileName);
            if (*d.cFileName != '.') RemoveDirectoryW(path);
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
    add_line(root, L"passwd", "quince:*:501:20:Quince:/Users/quince:/bin/zsh\n");
    add_line(root, L"master.passwd", "quince:*:501:20::0:0:Quince:/Users/quince:/bin/zsh\n");
    cache_prepare(dir);
}
