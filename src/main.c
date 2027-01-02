#include "base.h"

#include "kern.h"

static int cmd_unxip(wchar_t **a)
{
    unxip(a[0], a[1]);
    return 0;
}

static int cmd_unaea(wchar_t **a)
{
    const wchar_t *key = a[2];
    View v = map_file(a[0]);
    HANDLE h = CreateFileW(a[1], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) die("cannot create %ls (%lu)", a[1], GetLastError());
    aea_decrypt(v.data, v.size, key, h);
    return 0;
}

static int cmd_unapfs(wchar_t **a)
{
    apfs_extract(map_file(a[0]), a[1]);
    return 0;
}

static int cmd_undmg(wchar_t **a)
{
    View v = map_file(a[0]);
    HANDLE h = CreateFileW(a[1], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) die("cannot create %ls (%lu)", a[1], GetLastError());
    udif_expand(v, h);
    return 0;
}

static int cmd_install(wchar_t **a)
{
    install(a[0], a[1], a[2]);
    return 0;
}

static int cmd_setup(wchar_t **a)
{
    setup(a[0]);
    return 0;
}

static int cmd_serve(wchar_t **a)
{
    server_main(a[0]);
    return 0;
}

static int cmd_guest(wchar_t **a)
{
    guest_main(a[0]);
    return 0;
}

static int cmd_ps(wchar_t **a)
{
    list_main(a[0]);
    return 0;
}

static int cmd_show(wchar_t **a)
{
    show_main(a[0]);
    return 0;
}

static int cmd_desktop(wchar_t **a)
{
    desk_main(a[0]);
    return 0;
}

static int cmd_stop(wchar_t **a)
{
    stop_main(a[0]);
    return 0;
}

static const struct {
    const wchar_t *name;
    int args;
    int (*run)(wchar_t **);
    const char *help;
} commands[] = {
    {L"install", 3, cmd_install, "install <macos.ipsw> <xcode.xip> <root>"},
    {L"unxip", 2, cmd_unxip, "unxip <archive.xip> <dir>"},
    {L"unaea", 2, cmd_unaea, "unaea <image.aea> <image> [key]"},
    {L"unaea", 3, cmd_unaea},
    {L"unapfs", 2, cmd_unapfs, "unapfs <image> <dir>"},
    {L"undmg", 2, cmd_undmg, "undmg <image.dmg> <image>"},
    {L"setup", 1, cmd_setup, "setup <root>"},
    {L"ps", 1, cmd_ps, "ps <root>"},
    {L"show", 1, cmd_show, "show <root>"},
    {L"desktop", 1, cmd_desktop, "desktop <root>"},
    {L"stop", 1, cmd_stop, "stop <root>"},
    {L"serve", 1, cmd_serve},
    {L"guest", 1, cmd_guest},
};

int wmain(int argc, wchar_t **argv)
{
    bool root = argc > 3 && !wcscmp(argv[1], L"sudo");
    if (root || (argc > 3 && !wcscmp(argv[1], L"run"))) {
        char **args = calloc((size_t)argc, sizeof *args);
        for (int i = 3; i < argc; i++) {
            int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
            args[i - 3] = malloc((size_t)n);
            WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, args[i - 3], n, nullptr, nullptr);
        }
        return client_main(argv[2], root, args);
    }
    for (u32 i = 0; i < countof(commands); i++)
        if (argc == commands[i].args + 2 && !wcscmp(argv[1], commands[i].name)) return commands[i].run(argv + 2);
    for (u32 i = 0; i < countof(commands); i++)
        if (commands[i].help) fprintf(stderr, "%s quince %s\n", i ? "      " : "usage:", commands[i].help);
    fprintf(stderr, "       quince run <root> <program> [arguments]\n       quince sudo <root> <program> [arguments]\n");
    return 2;
}
