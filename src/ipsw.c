#include "kern.h"

static u64 wide(const u8 *extra, u32 size, u32 index)
{
    for (const u8 *end = extra + size; extra + 4 <= end; extra += 4 + rd16(extra + 2))
        if (rd16(extra) == 1) return rd64(extra + 4 + index * 8);
    die("the restore image is damaged");
}

static View member(View zip, const char *name)
{
    const u8 *end = zip.data + zip.size - 22;
    while (end > zip.data && rd32(end) != 0x06054B50) end--;
    u64 n = rd16(end + 10), at = rd32(end + 16);
    if (end >= zip.data + 20 && rd32(end - 20) == 0x07064B50) {
        const u8 *big = zip.data + rd64(end - 12);
        n = rd64(big + 32), at = rd64(big + 48);
    }
    for (const u8 *e = zip.data + at; n--; e += 46 + rd16(e + 28) + rd16(e + 30) + rd16(e + 32)) {
        u32 len = rd16(e + 28), index = 0;
        if (at >= zip.size || rd32(e) != 0x02014B50) die("the restore image is damaged");
        if (len != strlen(name) || memcmp(e + 46, name, len)) continue;
        u64 size = rd32(e + 24), packed = rd32(e + 20), from = rd32(e + 42);
        if (size == ~0u) size = wide(e + 46 + len, rd16(e + 30), index++);
        if (packed == ~0u) packed = wide(e + 46 + len, rd16(e + 30), index++);
        if (from == ~0u) from = wide(e + 46 + len, rd16(e + 30), index);
        const u8 *data = zip.data + from + 30 + rd16(zip.data + from + 26) + rd16(zip.data + from + 28);
        if (!rd16(e + 10)) return (View){data, size};
        u8 *plain = malloc(size + 1);
        if (inflate_zlib(data - 2, packed + 2, plain, size) != size) die("cannot unpack %s", name);
        plain[size] = 0;
        return (View){plain, size};
    }
    die("the restore image has no %s", name);
}

static View image(View zip, const char *manifest, const char *part)
{
    char key[64], name[128];
    snprintf(key, sizeof key, "<key>%s</key>", part);
    for (const char *p = manifest; (p = strstr(p, key));) {
        p += strlen(key);
        p += strspn(p, " \t\r\n");
        if (strncmp(p, "<dict>", 6)) continue;
        if ((p = strstr(p, "<key>Path</key>")) && sscanf(p, "<key>Path</key> <string>%127[^<]", name) == 1) return member(zip, name);
        break;
    }
    die("the restore image does not name its %s volume", part);
}

static void unpack(View image, const wchar_t *root, const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    HANDLE plain = nullptr;
    if (!memcmp(image.data, "AEA1", 4)) {
        swprintf(path, countof(path), L"%ls.dmg", root);
        plain = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (plain == INVALID_HANDLE_VALUE) die("cannot create %ls (%lu)", path, GetLastError());
        aea_decrypt(image.data, image.size, nullptr, plain);
        image = map_handle(plain);
    }
    swprintf(path, countof(path), L"%ls%ls", root, dir);
    apfs_extract(image, path);
    if (!plain) return;
    UnmapViewOfFile(image.data);
    CloseHandle(plain);
}

void install(const wchar_t *ipsw, const wchar_t *xip, const wchar_t *root)
{
    wchar_t path[MAX_PATH];
    View zip = map_file(ipsw);
    const char *manifest = (const char *)member(zip, "BuildManifest.plist").data;
    unpack(image(zip, manifest, "OS"), root, L"");
    swprintf(path, countof(path), L"%ls\\System\\Volumes\\Preboot\\Cryptexes", root);
    CreateDirectoryW(path, nullptr);
    unpack(image(zip, manifest, "Cryptex1,SystemOS"), root, L"\\System\\Volumes\\Preboot\\Cryptexes\\OS");
    unpack(image(zip, manifest, "Cryptex1,AppOS"), root, L"\\System\\Volumes\\Preboot\\Cryptexes\\App");
    UnmapViewOfFile(zip.data);
    swprintf(path, countof(path), L"%ls\\Applications", root);
    unxip(xip, path);
    setup(root);
}
