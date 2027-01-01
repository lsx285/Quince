#include "mig.h"

enum { NOT_FOUND = (i32)0xE00002F0, NO_DEVICE = (i32)0xE00002C0, BAD_ARGUMENT = (i32)0xE00002C2, UNSUPPORTED = (i32)0xE00002C7 };
enum : u32 { DICTIONARY = 1, ARRAY, SET, NUMBER, SYMBOL = 8, CHARS, DATA, FLAG, END = 0x80000000 };
enum { RECURSIVE = 1, PARENTS = 2 };
#define ENTRY 0x100000100
enum { ROOT, PLATFORM, POWER, RESOURCES, CHOSEN, OPTIONS, SURFACE, HID, DRIVE, DISK, SYSTEM_VOLUME, BOOT_VOLUME, POINTER, KEYBOARD, NODES };

typedef struct Property {
    const char *name;
    u32 type, size;
    const char *text;
    u64 number;
    const struct Property *item;
} Property;

#define STR(name, s) {name, CHARS, sizeof s - 1, s}
#define BYTES(name, s) {name, DATA, sizeof s, s}
#define WORD(name, v) {name, NUMBER, 32, .number = (v)}
#define LONG(name, v) {name, NUMBER, 64, .number = (v)}
#define DICT(name, items) {name, DICTIONARY, countof(items), .item = (items)}

static const Property HID_INPUT[] = {
    LONG("HIDClickTime", 500000000), {"HIDClickSpace", ARRAY, 2, .number = 5}, LONG("HIDKeyRepeat", 83333333), LONG("HIDInitialKeyRepeat", 500000000),
    LONG("HIDPointerAcceleration", 45056), LONG("HIDMouseAcceleration", 45056), LONG("HIDTrackpadAcceleration", 45056), LONG("HIDScrollAcceleration", 20480),
    LONG("HIDMouseScrollAcceleration", 20480), LONG("HIDTrackpadScrollAcceleration", 20480), LONG("HIDWaitCursorFrameInterval", 16666667), WORD("HIDPointerButtonMode", 2),
    WORD("HIDScrollZoomModifierMask", 0x40000), WORD("HIDFKeyMode", 0), WORD("HIDF12EjectDelay", 250), WORD("HIDSlowKeysDelay", 0),
    WORD("HIDStickyKeysDisabled", 0), WORD("HIDStickyKeysOn", 0), WORD("HIDStickyKeysShiftToggles", 0), WORD("HIDMouseKeysOn", 0),
    WORD("HIDMouseKeysOptionToggles", 0), LONG("HIDAutoDimThreshold", 300000000000), {"HIDKeyboardModifierMappingPairs", ARRAY, 0},
};

static const Property INTERCONNECT[] = {STR("Physical Interconnect", "Apple Fabric"), STR("Physical Interconnect Location", "Internal")};
static const Property ICON[] = {STR("CFBundleIdentifier", "com.apple.iokit.IOStorageFamily"), STR("IOBundleResourceFile", "Internal.icns")};

#define HID_SERVICE(page, usage, product) \
    {"HIDServiceSupport", FLAG, 1}, {"DeviceUsagePairs", ARRAY, 1, .item = &(const Property)DICT(nullptr, ((const Property[]){WORD("DeviceUsagePage", page), WORD("DeviceUsage", usage)}))}, \
    WORD("PrimaryUsagePage", page), WORD("PrimaryUsage", usage), STR("Transport", "USB"), STR("Product", product), WORD("VendorID", 1452), WORD("ProductID", 591), \
    WORD("LocationID", usage), WORD("QueueSize", 16384)

#define VOLUME(number, minor, whole, id) { \
    STR("BSD Name", "disk1" number), WORD("BSD Major", 1), WORD("BSD Minor", minor), WORD("BSD Unit", 1), STR("UUID", id), \
    {"Whole", FLAG, whole}, {"Leaf", FLAG, !whole}, {"Open", FLAG, 1}, {"Writable", FLAG, 1}, {"Ejectable", FLAG, 0}, {"Removable", FLAG, 0}, \
    LONG("Size", 1ull << 40), LONG("Preferred Block Size", 4096), STR("Content", "41504653-0000-11AA-AA11-00306543ECAC"), \
}

static const struct {
    const char *name, *classes;
    u32 parent;
    bool tree;
    Property property[14];
} NODE[NODES] = {
    [ROOT] = {"Root", "IORegistryEntry:OSObject", ROOT, true},
    [PLATFORM] = {"J274AP", "IOPlatformExpertDevice:IOService:IORegistryEntry:OSObject", ROOT, true, {
        STR("IOPlatformUUID", "3E1E5D0C-27A3-4B0E-9C55-5175696E6365"),
        STR("IOPlatformSerialNumber", "QUINCE000001"),
        BYTES("model", "Macmini9,1"),
        BYTES("compatible", "J274AP\0Macmini9,1\0AppleARM"),
        BYTES("manufacturer", "Apple Inc."),
        BYTES("target-type", "J274"),
    }},
    [POWER] = {"IOPMrootDomain", "IOPMrootDomain:IOService:IORegistryEntry:OSObject", PLATFORM, false, {
        LONG("System Capabilities", 15),
        {"IOSleepSupported", FLAG, 1},
    }},
    [RESOURCES] = {"IOResources", "IOResources:IOService:IORegistryEntry:OSObject", ROOT},
    [CHOSEN] = {"chosen", "IOService:IORegistryEntry:OSObject", PLATFORM, true},
    [OPTIONS] = {"options", "IODTNVRAM:IOService:IORegistryEntry:OSObject", PLATFORM, true},
    [SURFACE] = {"IOSurfaceRoot", "IOSurfaceRoot:IOService:IORegistryEntry:OSObject", RESOURCES},
    [HID] = {"IOHIDSystem", "IOHIDSystem:IOService:IORegistryEntry:OSObject", RESOURCES, false, {DICT("HIDParameters", HID_INPUT)}},
    [DRIVE] = {"QuinceDisk", "IOBlockStorageDevice:IOService:IORegistryEntry:OSObject", PLATFORM, false, {DICT("Protocol Characteristics", INTERCONNECT), DICT("IOMediaIcon", ICON)}},
    [DISK] = {"AppleAPFSMedia", "AppleAPFSMedia:IOMedia:IOStorage:IOService:IORegistryEntry:OSObject", DRIVE, false, VOLUME("", 4, 1, "3E1E5D0C-27A3-4B0E-9C55-5175696E0001")},
    [SYSTEM_VOLUME] = {"Macintosh HD", "AppleAPFSVolume:IOMedia:IOStorage:IOService:IORegistryEntry:OSObject", DISK, false, VOLUME("s1", 5, 0, "3E1E5D0C-27A3-4B0E-9C55-5175696E0011")},
    [BOOT_VOLUME] = {"Preboot", "AppleAPFSVolume:IOMedia:IOStorage:IOService:IORegistryEntry:OSObject", DISK, false, VOLUME("s2", 6, 0, "3E1E5D0C-27A3-4B0E-9C55-5175696E0012")},
    [POINTER] = {"QuincePointer", "IOHIDEventDriver:IOHIDEventService:IOService:IORegistryEntry:OSObject", PLATFORM, false, {
        HID_SERVICE(1, 2, "Quince Pointer"),
        STR("HIDPointerAccelerationType", "HIDMouseAcceleration"), STR("HIDScrollAccelerationType", "HIDMouseScrollAcceleration"), LONG("HIDPointerResolution", 400 << 16), LONG("HIDScrollResolution", 9 << 16),
    }},
    [KEYBOARD] = {"QuinceKeyboard", "IOHIDEventDriver:IOHIDEventService:IOService:IORegistryEntry:OSObject", PLATFORM, false, {HID_SERVICE(1, 6, "Quince Keyboard")}},
};
static_assert(NODES <= countof(K->io_node));

u64 hid_entry(u32 device) { return ENTRY + POINTER + device; }

typedef struct {
    u32 n, at;
    u8 node[NODES];
} Iterator;

static Port *node_port(u32 i)
{
    if (!K->io_node[i]) K->io_node[i] = port_new(PORT_IOENTRY, i);
    return K->io_node[i];
}

static bool conforms(const char *classes, const char *name)
{
    for (size_t n = strlen(name); classes; classes = strchr(classes, ':')) {
        classes += *classes == ':';
        if (!strncmp(classes, name, n) && (!classes[n] || classes[n] == ':')) return true;
    }
    return false;
}

static const char *text(const Call *c, u32 *off)
{
    const u8 *p = c->in + *off;
    if (c->end - p < 8) return nullptr;
    u32 n = rd32(p + 4);
    if (!n || n > (u64)(c->end - p - 8) || p[7 + n]) return nullptr;
    *off += 8 + ((n + 3) & ~3u);
    return (const char *)p + 8;
}

static void put_text(Call *c, const char *s, size_t n)
{
    char buf[512] = {};
    memcpy(buf, s, n);
    put32(c, 0);
    put32(c, (u32)n + 1);
    put(c, buf, (u32)n + 1);
}

static const u8 *skip(const u8 *p, const u8 *end)
{
    if (!p || end - p < 4) return nullptr;
    u32 key = rd32(p), type = key >> 24 & 0x7F, n = key & 0xFFFFFF;
    p += 4;
    if (type == DICTIONARY || type == ARRAY || type == SET) {
        for (u32 i = type == DICTIONARY ? n * 2 : n; i && p; i--) p = skip(p, end);
        return p;
    }
    u64 size = type == NUMBER ? 8 : type == SYMBOL || type == CHARS || type == DATA ? (n + 3ull) & ~3ull : 0;
    return size > (u64)(end - p) ? nullptr : p + size;
}

static bool same(const u8 *value, const char *s)
{
    u32 key = rd32(value), type = key >> 24 & 0x7F, n = key & 0xFFFFFF;
    size_t len = strlen(s);
    return (type == CHARS || type == SYMBOL) && strnlen((const char *)value + 4, n) == len && !memcmp(value + 4, s, len);
}

static bool has(u32 node, const u8 *name, const u8 *value)
{
    for (const Property *v = NODE[node].property; v < NODE[node].property + countof(NODE[node].property) && v->name; v++)
        if (same(name, v->name)) return v->type == CHARS ? same(value, v->text) : v->type == NUMBER ? (rd32(value) >> 24 & 0x7F) == NUMBER && rd64(value + 4) == v->number : v->type == FLAG && rd32(value) << 1 == (FLAG << 24 | v->size) << 1;
    return false;
}

static bool has_all(u32 node, const u8 *p, const u8 *end)
{
    u32 key = rd32(p), type = key >> 24 & 0x7F, n = key & 0xFFFFFF;
    p += 4;
    for (u32 i = 0; i < n; i++) {
        const u8 *value = type == DICTIONARY ? skip(p, end) : p;
        if (type == DICTIONARY && !has(node, p, value)) return false;
        if (type == ARRAY && has_all(node, p, end)) return true;
        p = skip(value, end);
    }
    return type == DICTIONARY;
}

static bool matches(u32 node, const u8 *p, const u8 *end)
{
    u32 count = rd32(p + 4) & 0xFFFFFF;
    p += 8;
    for (u32 i = 0; i < count; i++) {
        const u8 *value = skip(p, end), *next = skip(value, end);
        if (!next) return false;
        char class[128] = {};
        if (same(p, "IOProviderClass")) {
            memcpy(class, value + 4, min(rd32(value) & 0xFFFFFF, sizeof class - 1));
            if (!conforms(NODE[node].classes, class)) return false;
        } else if (same(p, "IONameMatch")) {
            if (!same(value, NODE[node].name)) return false;
        } else if (same(p, "IORegistryEntryID")) {
            if (rd64(value + 4) != ENTRY + node) return false;
        } else if (same(p, "IOPropertyMatch")) {
            if (!has_all(node, value, end)) return false;
        } else if (!has(node, p, value)) {
            if (trace) tracef("[%u] IOKit match key %.40s\n", task->pid, (const char *)p + 4);
            return false;
        }
        p = next;
    }
    return count;
}

static const u8 *table(const Call *c, u32 off, const u8 **end)
{
    const u8 *p = c->in + off + 4;
    if (c->end - p < 8) return nullptr;
    u32 n = rd32(p - 4);
    *end = p + n;
    return n < 8 || n > (u64)(c->end - p) || rd32(p) != 0xD3 || (rd32(p + 4) >> 24 & 0x7F) != DICTIONARY ? nullptr : p;
}

static Iterator find(const Call *c, u32 off)
{
    Iterator it = {};
    const u8 *end, *p = table(c, off, &end);
    for (u32 i = PLATFORM; p && i < NODES; i++)
        if (matches(i, p, end)) it.node[it.n++] = (u8)i;
    return it;
}

static void put_iterator(Call *c, const Iterator *it)
{
    Iterator *o = kalloc(sizeof *o);
    *o = *it;
    put_port(c, port_new(PORT_IOITER, (u64)o));
}

static bool below(u32 node, u32 top)
{
    while (node != top && node) node = NODE[node].parent;
    return node == top;
}

static Iterator children(u32 top, bool tree, u32 options)
{
    Iterator it = {};
    if (options & PARENTS) {
        for (u32 i = top; i; i = NODE[i].parent) {
            it.node[it.n++] = (u8)NODE[i].parent;
            if (!(options & RECURSIVE)) break;
        }
        return it;
    }
    for (u32 i = 1; i < NODES; i++)
        if (i != top && (NODE[i].tree || !tree) && (options & RECURSIVE ? below(i, top) : NODE[i].parent == top)) it.node[it.n++] = (u8)i;
    return it;
}

static u8 *add(u8 *p, u32 type, const void *data, u32 n, u32 end)
{
    u32 key = type << 24 | n | end;
    memcpy(p, &key, 4);
    memset(p + 4 + (n & ~3u), 0, 4);
    memcpy(p + 4, data, n);
    return p + 4 + ((n + 3) & ~3u);
}

static u8 *add_value(u8 *p, const Property *v, u32 end)
{
    if (v->type == DICTIONARY || v->type == ARRAY) {
        u32 n = v->size, head = v->type << 24 | n | end;
        memcpy(p, &head, 4);
        p += 4;
        for (u32 i = 0; i < n; i++) {
            const Property number = LONG(nullptr, v->number), *item = v->item ? &v->item[i] : &number;
            if (item->name) p = add(p, SYMBOL, item->name, (u32)strlen(item->name) + 1, 0);
            p = add_value(p, item, i == n - 1 ? END : 0);
        }
        return p;
    }
    if (v->type == CHARS || v->type == DATA) return add(p, v->type, v->text, v->size, end);
    u32 key = v->type << 24 | v->size | end;
    memcpy(p, &key, 4);
    if (v->type == FLAG) return p + 4;
    memcpy(p + 4, &v->number, 8);
    return p + 12;
}

static const Property *property(u32 node, const char *name)
{
    for (u32 i = 0; i < countof(NODE[node].property) && NODE[node].property[i].name; i++)
        if (!strcmp(NODE[node].property[i].name, name)) return &NODE[node].property[i];
    return nullptr;
}

static u32 reply(Call *c, const u8 *from, const u8 *to, u64 buf, u64 room, bool sized)
{
    u64 n = (u64)(to - from);
    bool fits = sized && buf && n <= room;
    if (fits) {
        memcpy((void *)buf, from, n);
    } else {
        c->data = kalloc(n);
        c->data_size = (u32)n;
        memcpy(c->data, from, n);
    }
    c->ool = true;
    if (sized) put64(c, fits ? n : 0);
    return 0;
}

static u32 from_path(Call *c, const char *path)
{
    const char *rest = path ? strchr(path, ':') : nullptr;
    if (!rest) return BAD_ARGUMENT;
    if (!strcmp(path, "IOPower:/IOPowerConnection/IOPMrootDomain")) {
        put_port(c, node_port(POWER));
        return 0;
    }
    bool tree = !strncmp(path, "IODeviceTree:", 13);
    u32 at = tree ? PLATFORM : ROOT;
    for (rest++; *rest == '/' && rest[1];) {
        size_t n = strcspn(++rest, "/");
        Iterator it = children(at, tree, 0);
        u32 i = 0;
        while (i < it.n && (strlen(NODE[it.node[i]].name) != n || strncmp(NODE[it.node[i]].name, rest, n))) i++;
        if (i == it.n) {
            put_port(c, nullptr);
            return 0;
        }
        at = it.node[i];
        rest += n;
    }
    put_port(c, node_port(at));
    return 0;
}

static u32 main_call(Call *c, u32 id)
{
    u32 off = 0;
    Iterator it;
    switch (id) {
    case 2806:
        if (!text(c, &off)) return BAD_ARGUMENT;
        it = children(ROOT, false, arg32(c, off));
        put_iterator(c, &it);
        return 0;
    case 2809: return from_path(c, text(c, &off));
    case 2827: put_port(c, node_port(ROOT)); return 0;
    case 2861: put_text(c, "__kernel__", 10); return 0;
    case 2877: put64(c, 20190926); return 0;
    case 2880:
        it = find(c, 0);
        if (!it.n) return NOT_FOUND;
        put_port(c, node_port(it.node[0]));
        return 0;
    case 2881: case 2884: {
        const char *type = id == 2884 ? text(c, &off) : "";
        if (!type) return BAD_ARGUMENT;
        it = find(c, off);
        if (!strcmp(type, "IOServiceTerminate")) it.n = 0;
        put_iterator(c, &it);
        return 0;
    }
    }
    return MIG_BAD_ID;
}

static u32 entry_call(Call *c, u32 node, u32 id)
{
    u8 buf[4096] = {0xD3}, *p = buf + 4;
    u32 off = 0;
    const char *classes = NODE[node].classes, *plane, *name;
    Iterator it;
    switch (id) {
    case 2800: put_text(c, classes, strcspn(classes, ":")); return 0;
    case 2801:
        if (!(name = text(c, &off))) return BAD_ARGUMENT;
        put32(c, conforms(classes, name));
        return 0;
    case 2810: case 2843: put_text(c, NODE[node].name, strlen(NODE[node].name)); return 0;
    case 2812: {
        if (!(name = text(c, &off))) return BAD_ARGUMENT;
        const Property *v = property(node, name);
        if (!v) return NOT_FOUND;
        const void *from = v->type == NUMBER ? (const void *)&v->number : v->text;
        u32 n = v->type == NUMBER ? v->size / 8 : v->type == CHARS ? v->size + 1 : v->size;
        if (v->type != NUMBER && v->type != CHARS && v->type != DATA) return BAD_ARGUMENT;
        if (n > arg32(c, off)) return (u32)0xE00002DB;
        put32(c, n);
        put(c, from, n);
        return 0;
    }
    case 2813: case 2814: case 2833:
        if (!(plane = text(c, &off))) return BAD_ARGUMENT;
        it = children(node, !strcmp(plane, "IODeviceTree"), id == 2833 ? arg32(c, off) : id == 2814 ? PARENTS : 0);
        put_iterator(c, &it);
        return 0;
    case 2826: {
        if (!(plane = text(c, &off))) return BAD_ARGUMENT;
        char path[256], tail[256] = "";
        for (u32 i = node; i != ROOT && !(NODE[node].tree && i == PLATFORM && !strcmp(plane, "IODeviceTree")); i = NODE[i].parent) {
            snprintf(path, sizeof path, "/%s%s", NODE[i].name, tail);
            memcpy(tail, path, sizeof tail);
        }
        int n = snprintf(path, sizeof path, "%s:%s", plane, *tail ? tail : "/");
        put_text(c, path, (size_t)n);
        return 0;
    }
    case 2828: put32(c, node == HID || node == POINTER || node == KEYBOARD ? 0 : UNSUPPORTED); return 0;
    case 2829:
        if (!(plane = text(c, &off))) return BAD_ARGUMENT;
        put32(c, strcmp(plane, "IODeviceTree") ? !strcmp(plane, "IOService") : NODE[node].tree);
        return 0;
    case 2831: put32(c, 0); return 0;
    case 2832: return 0;
    case 2869:
        it = (Iterator){};
        put_iterator(c, &it);
        return 0;
    case 2854: return NOT_FOUND;
    case 2856: put64(c, 0x1E), put32(c, 0), put64(c, 0); return 0;
    case 2862:
        put_port(c, node == SURFACE ? surface_connect() : port_new(PORT_IOCONNECT, node));
        put32(c, 0);
        return 0;
    case 2871: put64(c, ENTRY + node); return 0;
    case 2882: {
        const u8 *end, *t = table(c, 0, &end);
        if (!t) return BAD_ARGUMENT;
        put32(c, matches(node, t, end));
        return 0;
    }
    case 2878: case 2888: {
        u32 n = 0;
        while (n < countof(NODE[node].property) && NODE[node].property[n].name) n++;
        p = add_value(p, &(Property){.type = DICTIONARY, .size = n, .item = NODE[node].property}, END);
        return id == 2888 ? reply(c, buf, p, arg64(c, 0), arg64(c, 8), true) : reply(c, buf, p, 0, 0, false);
    }
    case 2879: case 2889: {
        if (!(plane = text(c, &off)) || !(name = text(c, &off))) return BAD_ARGUMENT;
        u32 options = arg32(c, off);
        const Property *v = property(node, name);
        if (!v && options & RECURSIVE) {
            it = children(node, !strcmp(plane, "IODeviceTree"), options);
            for (u32 i = 0; i < it.n && !v; i++) v = property(it.node[i], name);
        }
        if (!v) {
            if (trace) tracef("[%u] IOKit %s has no %s\n", task->pid, NODE[node].name, name);
            return NOT_FOUND;
        }
        p = add_value(p, v, END);
        return id == 2889 ? reply(c, buf, p, arg64(c, off + 4), arg64(c, off + 12), true) : reply(c, buf, p, 0, 0, false);
    }
    }
    return MIG_BAD_ID;
}

static u32 iterator_call(Call *c, Iterator *it, u32 id)
{
    switch (id) {
    case 2800: put_text(c, "IOUserIterator", 14); return 0;
    case 2802:
        if (it->at == it->n) return NO_DEVICE;
        put_port(c, node_port(it->node[it->at++]));
        return 0;
    case 2803: it->at = 0; return 0;
    case 2834: put32(c, 1); return 0;
    }
    return MIG_BAD_ID;
}

static u32 map_hid(Call *c)
{
    constexpr u32 SIZE = 0x8000;
    u64 at = arg64(c, 4);
    if (!K->hid_memory) K->hid_memory = memory_new(0, SIZE);
    u32 err = map_memory(&at, SIZE, arg32(c, 20) & 1, 3, K->hid_memory, 0, false);
    if (err) return err;
    const u32 offsets[] = {16, 0x4000};
    memcpy((void *)at, offsets, sizeof offsets);
    put64(c, at), put64(c, SIZE);
    return 0;
}

static u32 hid_call(Call *c, u32 id)
{
    if (id == 2821) {
        put32(c, 0);
        return 0;
    }
    enum { MEMORY = 2863, METHOD = 2865, NOTIFY = 2867 };
    if (id == MEMORY) return map_hid(c);
    if (id == METHOD) {
        tracef("[%u] IOHIDSystem method %u (%llu, %llu)\n", task->pid, arg32(c, 0), arg64(c, 8), arg64(c, 16));
        put32(c, 0), put32(c, 0), put64(c, 0);
        return 0;
    }
    return id == NOTIFY ? 0 : MIG_BAD_ID;
}

void iterator_free(Port *p) { kfree((void *)p->object, sizeof(Iterator)); }

u32 iokit_call(Call *c, Port *p, u32 id)
{
    if (p->kind == PORT_IOMAIN) return main_call(c, id);
    if (p->kind == PORT_IOENTRY) return entry_call(c, (u32)p->object, id);
    if (p->kind == PORT_IOITER) return iterator_call(c, (Iterator *)p->object, id);
    if (id == 2816) return 0;
    if (id == 2817 && p->kind == PORT_IOCONNECT) {
        put_port(c, node_port((u32)p->object));
        return 0;
    }
    if (p->kind == PORT_IOCONNECT && p->object == HID) return hid_call(c, id);
    if (p->kind == PORT_IOCONNECT && (p->object == POINTER || p->object == KEYBOARD)) return hid_device(c, (u32)p->object - POINTER, id);
    if (id == 2865 && p->kind == PORT_SURFACES) return surface_call(c, p);
    if (id == 2865) tracef("[%u] IOKit %s method %u\n", task->pid, NODE[p->object].name, arg32(c, 0));
    return id == 2865 ? UNSUPPORTED : MIG_BAD_ID;
}
