#include "base.h"

static int cmd_unxip(wchar_t **a)
{
    unxip(a[0], a[1]);
    return 0;
}

static int cmd_unaea(wchar_t **a)
{
    View v = map_file(a[0]);
    HANDLE h = CreateFileW(a[1], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) die("cannot create %ls (%lu)", a[1], GetLastError());
    aea_decrypt(v.data, v.size, h);
    return 0;
}

static int cmd_unapfs(wchar_t **a)
{
    apfs_extract(a[0], a[1]);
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

static const struct {
    const wchar_t *name;
    int args;
    int (*run)(wchar_t **);
    const char *help;
} commands[] = {
    {L"unxip", 2, cmd_unxip, "unxip <archive.xip> <dir>"},
    {L"unaea", 2, cmd_unaea, "unaea <image.aea> <image>"},
    {L"unapfs", 2, cmd_unapfs, "unapfs <image> <dir>"},
    {L"undmg", 2, cmd_undmg, "undmg <image.dmg> <image>"},
};

int wmain(int argc, wchar_t **argv)
{
    for (u32 i = 0; i < countof(commands); i++)
        if (argc == commands[i].args + 2 && !wcscmp(argv[1], commands[i].name)) return commands[i].run(argv + 2);
    for (u32 i = 0; i < countof(commands); i++) fprintf(stderr, "%s quince %s\n", i ? "      " : "usage:", commands[i].help);
    return 2;
}
