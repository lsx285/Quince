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

static void write_text(const wchar_t *root, const wchar_t *file, const char *text)
{
    wchar_t path[MAX_PATH];
    swprintf(path, countof(path), L"%ls\\%ls", root, file);
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD done;
    if (h == INVALID_HANDLE_VALUE || !WriteFile(h, text, (DWORD)strlen(text), &done, nullptr)) die("cannot write %ls (%lu)", path, GetLastError());
    CloseHandle(h);
}

static void add_user(const wchar_t *root)
{
    static const char record[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
        "<key>name</key><array><string>quince</string></array>"
        "<key>passwd</key><array><string>*</string></array>"
        "<key>uid</key><array><string>501</string></array>"
        "<key>gid</key><array><string>20</string></array>"
        "<key>realname</key><array><string>Quince</string></array>"
        "<key>home</key><array><string>/Users/quince</string></array>"
        "<key>shell</key><array><string>/bin/zsh</string></array>"
        "<key>generateduid</key><array><string>51554E43-4500-4000-8000-0000000001F5</string></array>"
        "</dict></plist>\n";
    write_text(root, L"private\\var\\db\\dslocal\\nodes\\Default\\users\\quince.plist", record);
}

static void add_network(const wchar_t *root)
{
    write_text(root, L"System\\Library\\LaunchDaemons\\quince.network.plist",
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
               "<key>Label</key><string>quince.network</string>"
               "<key>ProgramArguments</key><array><string>/usr/sbin/scutil</string></array>"
               "<key>StandardInPath</key><string>/private/var/run/quince.network</string>"
               "<key>RunAtLoad</key><true/>"
               "</dict></plist>\n");
}

static void switch_off(const wchar_t *path)
{
    wchar_t off[1024];
    swprintf(off, countof(off), L"%ls.off", path);
    if (!MoveFileExW(path, off, MOVEFILE_REPLACE_EXISTING) && GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) die("cannot rename %ls (%lu)", path, GetLastError());
}

static void move_services(const wchar_t *from, const wchar_t *to, const wchar_t *const *names, u32 n, bool named)
{
    wchar_t a[1024], b[1024];
    WIN32_FIND_DATAW d;
    swprintf(a, countof(a), L"%ls\\*.plist", from);
    HANDLE h = FindFirstFileW(a, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        u32 i = 0;
        d.cFileName[wcslen(d.cFileName) - 6] = 0;
        while (i < n && wcscmp(names[i], d.cFileName)) i++;
        if ((i < n) != named) continue;
        swprintf(a, countof(a), L"%ls\\%ls.plist", from, d.cFileName);
        swprintf(b, countof(b), L"%ls\\%ls.plist", to, d.cFileName);
        if (!MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING)) die("cannot move %ls (%lu)", a, GetLastError());
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

static void keep_services(const wchar_t *root, const wchar_t *dir, const wchar_t *const *keep, u32 n)
{
    wchar_t on[1024], off[1024];
    swprintf(on, countof(on), L"%ls\\%ls", root, dir);
    swprintf(off, countof(off), L"%ls.off", on);
    CreateDirectoryW(off, nullptr);
    move_services(on, off, keep, n, false);
    move_services(off, on, keep, n, true);
}

static void keep_programs(const wchar_t *root)
{
    static const wchar_t *const boot[] = {
        L"usr\\libexec\\sysstatuscheck", L"usr\\libexec\\MobileAssetEarlyBootTask", L"usr\\libexec\\aidearlyboot", L"usr\\libexec\\tzinit",
        L"usr\\libexec\\applekeystored", L"usr\\libexec\\init_data_protection", L"usr\\libexec\\systemstats_boot", L"usr\\libexec\\rootless-init",
        L"usr\\libexec\\prng_seedctl", L"usr\\libexec\\endpointsecurityd", L"usr\\libexec\\mobile_obliterator",
        L"usr\\libexec\\init_exclavekit", L"usr\\sbin\\BootCacheControl", L"private\\etc\\rc.netboot", L"System\\Library\\CoreServices\\rc.trampoline",
        L"System\\Library\\PrivateFrameworks\\MobileAccessoryUpdater.framework\\Support\\auearlyboot", L"System\\Library\\xpc\\launchd.plist", L"System\\Library\\xpc\\launchd.plist.sig", L"System\\Library\\Audio\\Plug-Ins\\HAL"};
    static const wchar_t *const daemons[] = {
        L"com.apple.notifyd", L"com.apple.cfprefsd.xpc.daemon", L"com.apple.opendirectoryd", L"com.apple.distnoted.xpc.daemon", L"com.apple.lsd",
        L"com.apple.coreservicesd", L"com.apple.bsd.dirhelper", L"com.apple.trustd", L"com.apple.securityd", L"com.apple.taskgated",
        L"com.apple.configd", L"com.apple.containermanagerd.system", L"com.apple.FileCoordination", L"com.apple.iconservices.iconservicesagent", L"com.apple.iconservices.iconservicesd", L"com.apple.coreservices.appleevents", L"com.apple.coreservices.launchservicesd", L"com.apple.diskarbitrationd", L"com.apple.runningboardd",
        L"com.apple.tccd.system", L"com.apple.xpc.roleaccountd", L"com.apple.WindowServer", L"com.apple.mDNSResponder", L"com.apple.mDNSResponderHelper", L"com.apple.powerd", L"com.apple.audio.coreaudiod", L"com.apple.audio.AudioComponentRegistrar.daemon"};
    static const wchar_t *const agents[] = {
        L"com.apple.cfprefsd.xpc.agent", L"com.apple.containermanagerd", L"com.apple.coreservices.sharedfilelistd", L"com.apple.coreservices.uiagent", L"com.apple.csuseragent",
        L"com.apple.distnoted.xpc.agent", L"com.apple.fontd.useragent", L"com.apple.iconservices.iconservicesagent", L"com.apple.lsd", L"com.apple.nsurlsessiond", L"com.apple.pboard",
        L"com.apple.pbs", L"com.apple.scopedbookmarkagent.xpc", L"com.apple.secd", L"com.apple.secinitd", L"com.apple.tccd", L"com.apple.trustd.agent", L"com.apple.audio.AudioComponentRegistrar"};
    wchar_t path[1024];
    for (u32 i = 0; i < countof(boot); i++) {
        swprintf(path, countof(path), L"%ls\\%ls", root, boot[i]);
        switch_off(path);
    }
    static const wchar_t *const idle[] = {L"dirs_cleaner", L"cc_fips_test"};
    for (u32 i = 0; i < countof(idle); i++) {
        wchar_t yes[1024];
        swprintf(yes, countof(yes), L"%ls\\usr\\bin\\true", root);
        swprintf(path, countof(path), L"%ls\\usr\\libexec\\%ls", root, idle[i]);
        if (!CopyFileW(yes, path, FALSE)) die("cannot replace %ls (%lu)", path, GetLastError());
    }
    keep_services(root, L"System\\Library\\LaunchDaemons", daemons, countof(daemons));
    keep_services(root, L"Library\\LaunchDaemons", nullptr, 0);
    keep_services(root, L"Library\\Apple\\System\\Library\\LaunchDaemons", nullptr, 0);
    keep_services(root, L"System\\Library\\LaunchAgents", agents, countof(agents));
    keep_services(root, L"System\\Library\\LaunchAngels", nullptr, 0);
    keep_services(root, L"Library\\Apple\\System\\Library\\LaunchAgents", nullptr, 0);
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
    add_user(root);
    keep_programs(root);
    add_network(root);
    cache_prepare(dir);
}
