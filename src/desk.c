#include "file.h"
#include "desk.h"
#include <shellapi.h>
#include <shlobj.h>

#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "advapi32")
#pragma comment(lib, "shell32")

enum { ORDERS = 64, SHOWS = 8, MENU_LEVEL = 101, ESCAPE = 1 << 16 };

typedef struct Desk {
    u32 count, head, tail, done, shown, shows;
    DeskShow show[SHOWS];
    u32 surface[DESK_ROOM];
    DeskWindow list[DESK_ROOM];
    DeskOrder orders[ORDERS];
    DeskCursor cursor;
} Desk;

typedef struct {
    DeskWindow w;
    HWND window;
    HDC dc;
    HBITMAP bitmap;
    u32 *pixels, surface;
    i32 width, height, pressed;
    bool known;
} Pane;

static Pane panes[DESK_ROOM];
static u32 npanes;
static i32 screen_width, screen_height;
static bool applying;
static HCURSOR cursor;
static u32 cursor_seed, raised;

static Desk *desk(void)
{
    if (!K->desk) K->desk = kalloc(sizeof(Desk));
    return K->desk;
}

void desk_write(const void *buf, u64 n)
{
    if (n == sizeof(DeskCursor)) {
        static DeskCursor c;
        memcpy(&c, buf, sizeof c);
        lock();
        desk()->cursor = c;
        unlock();
        SetEvent(frame_event(DESKTOP));
        return;
    }
    if (n == sizeof(DeskShow)) {
        lock();
        Desk *d = desk();
        if (d->shows - d->shown < SHOWS) memcpy(&d->show[d->shows++ % SHOWS], buf, n);
        unlock();
        SetEvent(frame_event(DESKTOP));
        return;
    }
    static DeskWindow list[DESK_ROOM];
    DeskFrame f;
    u32 count = (u32)min(n / sizeof *list, DESK_ROOM), surface[DESK_ROOM] = {};
    bool frame = n == sizeof f;
    if (frame) memcpy(&f, buf, sizeof f);
    else memcpy(list, buf, count * sizeof *list);
    lock();
    Desk *d = desk();
    for (u32 i = 0; i < d->count; i++) {
        if (frame && d->list[i].id == f.id) d->surface[i] = f.surface;
        for (u32 k = 0; k < count; k++)
            if (list[k].id == d->list[i].id) surface[k] = d->surface[i];
    }
    if (!frame) {
        memcpy(d->list, list, count * sizeof *list);
        memcpy(d->surface, surface, sizeof surface);
        d->count = count;
    }
    unlock();
    SetEvent(frame_event(DESKTOP));
}

i32 desk_read(void *buf, u64 n)
{
    i32 e = 0;
    lock();
    Desk *d = desk();
    d->done = d->tail;
    while (d->head == d->tail && !e) e = sleep_on(d, FOREVER);
    DeskOrder o = e ? (DeskOrder){} : d->orders[d->tail++ % ORDERS];
    unlock();
    memcpy(buf, &o, min(n, sizeof o));
    return e;
}

static void order(OrderKind kind, u32 id, const RECT *r)
{
    lock();
    Desk *d = desk();
    DeskOrder *o = d->head != d->tail ? &d->orders[(d->head - 1) % ORDERS] : nullptr;
    if (!o || o->kind != kind || o->id != id) o = d->head - d->tail < ORDERS ? &d->orders[d->head++ % ORDERS] : nullptr;
    if (o) *o = (DeskOrder){kind, id, r ? r->left : 0, r ? r->top : 0, r ? r->right - r->left : 0, r ? r->bottom - r->top : 0};
    if (kind == ORDER_FOCUS) raised = d->head;
    wake_all(d);
    unlock();
}

static const u8 USAGE[128] = {
    0, 41, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 45, 46, 42, 43, 20, 26, 8, 21, 23, 28, 24, 12, 18, 19, 47, 48, 40, 227, 4, 22,
    7, 9, 10, 11, 13, 14, 15, 51, 52, 53, 225, 49, 29, 27, 6, 25, 5, 17, 16, 54, 55, 56, 229, 85, 226, 44, 57, 58, 59, 60, 61, 62,
    63, 64, 65, 66, 67, 83, 71, 95, 96, 97, 86, 92, 93, 94, 87, 89, 90, 91, 98, 99, 0, 0, 100, 68, 69, 103,
};
static const struct {
    u8 code, usage;
} EXTENDED[] = {
    {0x1C, 88}, {0x1D, 231}, {0x35, 84}, {0x37, 70}, {0x38, 230}, {0x47, 74}, {0x48, 82}, {0x49, 75}, {0x4B, 80}, {0x4D, 79},
    {0x4F, 77}, {0x50, 81}, {0x51, 78}, {0x52, 73}, {0x53, 76}, {0x5B, 224}, {0x5C, 228}, {0x5D, 101},
};

static void key(LPARAM l)
{
    u32 code = l >> 16 & 0x7F, usage = l >> 24 & 1 ? 0 : USAGE[code];
    bool down = !(l >> 31 & 1);
    for (u32 i = 0; i < countof(EXTENDED) && l >> 24 & 1; i++)
        if (EXTENDED[i].code == code) usage = EXTENDED[i].usage;
    if (usage && !(down && l >> 30 & 1)) hid_key(usage, down);
}

static Pane *pane_of(HWND window)
{
    for (u32 i = 0; i < npanes; i++)
        if (panes[i].window == window) return &panes[i];
    return nullptr;
}

static i32 button_at(const Pane *p, POINT at)
{
    for (i32 i = 0; i < 3; i++) {
        const i16 *b = p->w.button[i];
        i32 x = at.x - p->w.x - b[0], y = at.y - p->w.y - b[1];
        if (x >= 0 && y >= 0 && x < b[2] && y < b[3]) return i;
    }
    return -1;
}

static void press(const Pane *p, i32 button)
{
    if (button == DESK_CLOSE) order(ORDER_CLOSE, p->w.id, nullptr);
    else ShowWindow(p->window, button == DESK_MINIMIZE ? SW_MINIMIZE : IsZoomed(p->window) ? SW_RESTORE : SW_MAXIMIZE);
}

static void pointer(Pane *p, UINT id, WPARAM w, LPARAM l)
{
    POINT at = {(i16)LOWORD(l), (i16)HIWORD(l)};
    ClientToScreen(p->window, &at);
    bool held = w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON);
    if (held) SetCapture(p->window);
    else if (GetCapture() == p->window) ReleaseCapture();
    i32 button = button_at(p, at);
    if (id == WM_LBUTTONDOWN) p->pressed = button;
    if (p->pressed >= 0) {
        if (id == WM_LBUTTONUP) {
            i32 pressed = p->pressed;
            p->pressed = -1;
            if (pressed == button) press(p, button);
        }
        return;
    }
    for (u32 i = 0; i < 250 && held && (i32)(desk()->done - raised) < 0; i++) Sleep(1);
    hid_pointer((double)at.x / screen_width, (double)at.y / screen_height, (w & MK_LBUTTON ? 1 : 0) | (w & MK_RBUTTON ? 2 : 0) | (w & MK_MBUTTON ? 4 : 0));
    order(ORDER_CURSOR, 0, nullptr);
    SetTimer(p->window, 1, 50, nullptr);
}

static Pane *bar(void)
{
    for (u32 i = 0; i < npanes; i++)
        if (panes[i].w.flags & DESK_BAR) return &panes[i];
    return nullptr;
}

static void show_bar(bool on)
{
    Pane *b = bar();
    if (b) SetWindowPos(b->window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | (on ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    for (u32 i = 0; i < npanes && !on; i++)
        if (panes[i].w.level == MENU_LEVEL) {
            key(ESCAPE), key(ESCAPE | 1ll << 31);
            return;
        }
}

static LRESULT CALLBACK on_message(HWND window, UINT id, WPARAM w, LPARAM l)
{
    Pane *p = pane_of(window);
    bool main = p && p->w.flags & DESK_MAIN;
    if (id == WM_NCCALCSIZE) return 0;
    if (!p) return DefWindowProcW(window, id, w, l);
    switch (id) {
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        pointer(p, id, w, l);
        return 0;
    case WM_TIMER:
        KillTimer(window, w);
        order(ORDER_CURSOR, 0, nullptr);
        return 0;
    case WM_SETCURSOR: SetCursor(cursor); return TRUE;
    case WM_MOUSEWHEEL: hid_scroll(0, (i16)HIWORD(w) / 120.0); return 0;
    case WM_MOUSEHWHEEL: hid_scroll((i16)HIWORD(w) / -120.0, 0); return 0;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        if (w == VK_F4 && l >> 29 & 1) break;
        key(l);
        return 0;
    case WM_CHAR: case WM_SYSCHAR: return 0;
    case WM_MOUSEACTIVATE: return main ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_ACTIVATE:
        show_bar(LOWORD(w) != WA_INACTIVE || pane_of((HWND)l));
        if (LOWORD(w) != WA_INACTIVE && !HIWORD(w) && main) order(ORDER_FOCUS, p->w.id, nullptr);
        return 0;
    case WM_NCPAINT: return 0;
    case WM_NCACTIVATE: return TRUE;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *m = (MINMAXINFO *)l;
        RECT r;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0);
        if (bar()) r.top = max(r.top, bar()->w.height);
        m->ptMaxPosition = (POINT){r.left, r.top};
        m->ptMaxSize = (POINT){r.right - r.left, r.bottom - r.top};
        return 0;
    }
    case WM_SIZE:
        if (w == SIZE_MINIMIZED) order(ORDER_HIDE, p->w.id, nullptr);
        else if (p->w.flags & DESK_HIDDEN) order(ORDER_SHOW, p->w.id, nullptr);
        return 0;
    case WM_WINDOWPOSCHANGED: {
        const WINDOWPOS *at = (const WINDOWPOS *)l;
        RECT r = {at->x, at->y, at->x + at->cx, at->y + at->cy};
        if (!applying && main && !IsIconic(window) && (at->flags & (SWP_NOMOVE | SWP_NOSIZE)) != (SWP_NOMOVE | SWP_NOSIZE)) order(ORDER_BOUNDS, p->w.id, &r);
        break;
    }
    case WM_CLOSE: order(ORDER_CLOSE, p->w.id, nullptr); return 0;
    }
    return DefWindowProcW(window, id, w, l);
}

static void paint(Pane *p, const Shown *s)
{
    if (IsIconic(p->window)) return;
    bool fresh = p->width != (i32)s->width || p->height != (i32)s->height;
    if (fresh) {
        BITMAPINFO info = {.bmiHeader = {sizeof info.bmiHeader, (i32)s->width, -(i32)s->height, 1, 32}};
        if (!p->dc) p->dc = CreateCompatibleDC(nullptr);
        HBITMAP old = p->bitmap;
        p->bitmap = CreateDIBSection(p->dc, &info, DIB_RGB_COLORS, (void **)&p->pixels, nullptr, 0);
        if (!p->bitmap) die("cannot create a window picture (%lu)", GetLastError());
        SelectObject(p->dc, p->bitmap);
        if (old) DeleteObject(old);
        p->width = (i32)s->width, p->height = (i32)s->height;
    }
    u32 top = 0, bottom = s->height, row = s->width * 4;
    while (!fresh && top < bottom && !memcmp(p->pixels + (u64)top * s->width, s->pixels + (u64)top * s->row, row)) top++;
    while (!fresh && bottom > top && !memcmp(p->pixels + (bottom - 1ull) * s->width, s->pixels + (bottom - 1ull) * s->row, row)) bottom--;
    for (u32 y = top; y < bottom; y++) memcpy(p->pixels + (u64)y * s->width, s->pixels + (u64)y * s->row, row);
    RECT dirty = {0, (i32)top, p->width, (i32)bottom};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UPDATELAYEREDWINDOWINFO u = {sizeof u, nullptr, &(POINT){p->w.x, p->w.y}, &(SIZE){p->width, p->height}, p->dc, &(POINT){}, 0, &blend, ULW_ALPHA, fresh ? nullptr : &dirty};
    applying = true;
    if (top < bottom) UpdateLayeredWindowIndirect(p->window, &u);
    applying = false;
}

static HWND owner_of(const DeskWindow *w, const DeskWindow *list, u32 count)
{
    const DeskWindow *best = nullptr;
    for (u32 i = 0; i < count; i++) {
        if (list[i].id == w->parent) best = &list[i];
        else if (!best && list[i].pid == w->pid && list[i].flags & DESK_MAIN) best = &list[i];
    }
    for (u32 i = 0; i < npanes && best; i++)
        if (panes[i].w.id == best->id) return panes[i].window;
    return nullptr;
}

static void open_pane(Pane *p, const DeskWindow *list, u32 count)
{
    bool main = p->w.flags & DESK_MAIN;
    p->pressed = -1;
    p->window = CreateWindowExW(WS_EX_LAYERED | (main ? WS_EX_APPWINDOW : WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE), L"QuinceWindow", L"", WS_POPUP | (main ? WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME : 0),
                                p->w.x, p->w.y, p->w.width, p->w.height, main ? nullptr : owner_of(&p->w, list, count), nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!p->window) die("cannot create a window (%lu)", GetLastError());
}

static void close_pane(Pane *p)
{
    HWND window = p->window;
    p->window = nullptr;
    DestroyWindow(window);
    if (p->dc) DeleteDC(p->dc);
    if (p->bitmap) DeleteObject(p->bitmap);
}

static void update(Pane *p, const DeskWindow *w, bool fresh)
{
    DeskWindow old = p->w;
    wchar_t title[countof(w->title)];
    p->w = *w;
    if (fresh || strcmp(old.title, w->title)) {
        MultiByteToWideChar(CP_UTF8, 0, w->title, -1, title, countof(title));
        SetWindowTextW(p->window, title);
    }
    applying = true;
    if ((old.x != w->x || old.y != w->y) && !IsIconic(p->window)) SetWindowPos(p->window, nullptr, w->x, w->y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    applying = false;
}

static void shape(const DeskCursor *c)
{
    static u32 mask[CURSOR_ROOM * CURSOR_ROOM];
    u32 *pixels;
    BITMAPINFO info = {.bmiHeader = {sizeof info.bmiHeader, (i32)c->width, -(i32)c->height, 1, 32}};
    HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, (void **)&pixels, nullptr, 0);
    for (u32 i = 0; i < c->width * c->height; i++) {
        u32 v = c->pixels[i], a = v >> 24, out = a << 24;
        for (u32 k = 0; k < 24 && a; k += 8) out |= min((v >> k & 255) * 255 / a, 255u) << k;
        pixels[i] = out;
    }
    HBITMAP both = CreateBitmap((i32)c->width, (i32)c->height, 1, 1, mask);
    HCURSOR old = cursor;
    cursor = CreateIconIndirect(&(ICONINFO){FALSE, (DWORD)c->x, (DWORD)c->y, both, color});
    cursor_seed = c->seed;
    DeleteObject(both), DeleteObject(color);
    POINT at;
    GetCursorPos(&at);
    if (pane_of(WindowFromPoint(at))) SetCursor(cursor);
    if (old) DestroyCursor(old);
}

static void show_item(const DeskShow *s)
{
    wchar_t w[1024];
    i32 err;
    if (s->link) {
        MultiByteToWideChar(CP_UTF8, 0, s->path, -1, w, countof(w));
        if (!_wcsnicmp(w, L"http:", 5) || !_wcsnicmp(w, L"https:", 6) || !_wcsnicmp(w, L"mailto:", 7)) ShellExecuteW(nullptr, nullptr, w, nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    HANDLE h = vfs_open(s->path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_OPEN, 0, 0, &err);
    if (!h) return;
    BY_HANDLE_FILE_INFORMATION info;
    DWORD n = GetFinalPathNameByHandleW(h, w, countof(w), VOLUME_NAME_DOS);
    bool folder = GetFileInformationByHandle(h, &info) && info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    CloseHandle(h);
    if (n < 4 || n >= countof(w)) return;
    if (folder && !s->reveal) {
        ShellExecuteW(nullptr, L"explore", w + 4, nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    LPITEMIDLIST item = ILCreateFromPathW(w + 4);
    if (item) SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
    ILFree(item);
}

static void show_items(void)
{
    for (;;) {
        DeskShow s;
        lock();
        Desk *d = desk();
        bool more = d->shown != d->shows;
        if (more) s = d->show[d->shown++ % SHOWS];
        unlock();
        if (!more) return;
        show_item(&s);
    }
}

static void refresh(void)
{
    static DeskCursor c;
    static DeskWindow list[DESK_ROOM];
    u32 surface[DESK_ROOM];
    lock();
    Desk *d = desk();
    u32 count = d->count;
    memcpy(list, d->list, count * sizeof *list);
    memcpy(surface, d->surface, count * sizeof *surface);
    bool changed = d->cursor.seed != cursor_seed;
    if (changed) c = d->cursor;
    unlock();
    if (changed) shape(&c);
    for (u32 i = 0; i < npanes; i++) panes[i].known = false;
    for (u32 i = 0; i < count; i++) {
        Pane *p = panes;
        while (p < panes + npanes && p->w.id != list[i].id) p++;
        bool fresh = p == panes + npanes;
        if (fresh) {
            if (!surface[i] || npanes == DESK_ROOM) continue;
            npanes++;
            *p = (Pane){.w = list[i]};
            open_pane(p, list, count);
        }
        p->known = true;
        update(p, &list[i], fresh);
        if (surface[i] && surface[i] != p->surface) {
            Shown s;
            lock();
            const u8 *view = surface_view(surface[i], &s);
            unlock();
            if (view) paint(p, &s), UnmapViewOfFile(view), p->surface = surface[i];
        }
        if (fresh && p->w.flags & DESK_BAR) show_bar(pane_of(GetForegroundWindow()));
        else if (fresh) ShowWindow(p->window, p->w.flags & DESK_MAIN ? SW_SHOW : SW_SHOWNA);
    }
    for (u32 i = npanes; i--;)
        if (!panes[i].known) close_pane(&panes[i]), panes[i] = panes[--npanes];
}

static HANDLE start_bridge(const wchar_t *dir)
{
    wchar_t line[128];
    swprintf(line, countof(line), L"/Library/Quince/desktop %d %d quince 501", screen_width, screen_height);
    return quince(L"sudo", dir, line);
}

static void send_theme(HKEY key, HANDLE changed)
{
    static DWORD last = 2;
    DWORD light = 1, size = sizeof light;
    RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, changed, TRUE);
    RegGetValueW(key, nullptr, L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    if (light != last) order(ORDER_THEME, !light, nullptr);
    last = light;
}

void desk_main(const wchar_t *dir)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    screen_width = GetSystemMetrics(SM_CXSCREEN), screen_height = GetSystemMetrics(SM_CYSCREEN);
    vfs_init(dir);
    kernel_open();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HKEY themes;
    LSTATUS e = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0, nullptr, 0, KEY_READ, nullptr, &themes, nullptr);
    if (e) die("cannot read the Windows theme (%ld)", e);
    HANDLE wait[] = {frame_event(DESKTOP), start_bridge(dir), CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    WNDCLASSW c = {.lpfnWndProc = on_message, .hInstance = GetModuleHandleW(nullptr), .hCursor = LoadCursorW(nullptr, IDC_ARROW), .lpszClassName = L"QuinceWindow"};
    RegisterClassW(&c);
    cursor = LoadCursorW(nullptr, IDC_ARROW);
    send_theme(themes, wait[2]);
    for (;;) {
        u32 r = MsgWaitForMultipleObjects(countof(wait), wait, FALSE, INFINITE, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 + 1) return;
        if (r == WAIT_OBJECT_0) refresh(), show_items();
        if (r == WAIT_OBJECT_0 + 2) send_theme(themes, wait[2]);
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}
