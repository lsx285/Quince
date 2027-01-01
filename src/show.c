#define COBJMACROS
#define INITGUID
#include "kern.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>

#pragma comment(lib, "user32")
#pragma comment(lib, "d3d11")
#pragma comment(lib, "d3dcompiler")
#pragma comment(lib, "delayimp")

static const char shaders[] =
    "Texture2D t; SamplerState s;"
    "float4 v(uint i : SV_VertexID, out float2 u : U) : SV_Position { u = float2(i << 1 & 2, i & 2); return float4(u * float2(2, -2) + float2(-1, 1), 0, 1); }"
    "float4 p(float4 q : SV_Position, float2 u : U) : SV_Target { return t.Sample(s, u); }";

static ID3D11Device *device;
static ID3D11DeviceContext *gpu;
static IDXGISwapChain *chain;
static ID3D11Texture2D *screen;
static ID3D11ShaderResourceView *view;
static u32 width, height;
static Display display;

static void check(HRESULT r, const char *what)
{
    if (FAILED(r)) die("cannot %s (%lx)", what, r);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *code;
    check(D3DCompile(shaders, sizeof shaders - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr), "compile a shader");
    return code;
}

static void open_gpu(HWND window)
{
    DXGI_SWAP_CHAIN_DESC d = {
        .BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc.Count = 1, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = 2, .OutputWindow = window, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
    };
    check(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_SINGLETHREADED, nullptr, 0, D3D11_SDK_VERSION, &d, &chain, &device, nullptr, &gpu), "open the graphics device");
    ID3DBlob *v = compile("v", "vs_5_0"), *p = compile("p", "ps_5_0");
    ID3D11VertexShader *vertex;
    ID3D11PixelShader *pixel;
    ID3D11SamplerState *sampler;
    check(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(v), ID3D10Blob_GetBufferSize(v), nullptr, &vertex), "create a shader");
    check(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(p), ID3D10Blob_GetBufferSize(p), nullptr, &pixel), "create a shader");
    D3D11_SAMPLER_DESC s = {.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .MaxLOD = D3D11_FLOAT32_MAX};
    check(ID3D11Device_CreateSamplerState(device, &s, &sampler), "create a sampler");
    ID3D11DeviceContext_VSSetShader(gpu, vertex, nullptr, 0);
    ID3D11DeviceContext_PSSetShader(gpu, pixel, nullptr, 0);
    ID3D11DeviceContext_PSSetSamplers(gpu, 0, 1, &sampler);
    ID3D11DeviceContext_IASetPrimitiveTopology(gpu, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D10Blob_Release(v);
    ID3D10Blob_Release(p);
}

static void resize_screen(HWND window, const Shown *s)
{
    if (screen) ID3D11ShaderResourceView_Release(view), ID3D11Texture2D_Release(screen);
    width = s->width, height = s->height;
    D3D11_TEXTURE2D_DESC d = {
        .Width = width, .Height = height, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc.Count = 1,
        .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, .MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS,
    };
    check(ID3D11Device_CreateTexture2D(device, &d, nullptr, &screen), "create the screen texture");
    check(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)screen, nullptr, &view), "create the screen view");
    ID3D11DeviceContext_PSSetShaderResources(gpu, 0, 1, &view);
    MONITORINFO m = {.cbSize = sizeof m};
    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &m);
    i32 h = (m.rcWork.bottom - m.rcWork.top) * 85 / 100, w = (i32)((i64)h * width / height);
    if (display == DESKTOP) w = (i32)width, h = (i32)height;
    RECT r = {0, 0, w, h};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(window));
    w = r.right - r.left, h = r.bottom - r.top;
    SetWindowPos(window, nullptr, (m.rcWork.left + m.rcWork.right - w) / 2, (m.rcWork.top + m.rcWork.bottom - h) / 2, w, h, SWP_NOZORDER | SWP_SHOWWINDOW);
}

static void draw(HWND window)
{
    RECT r;
    GetClientRect(window, &r);
    if (!screen || !r.right || !r.bottom) return;
    DXGI_SWAP_CHAIN_DESC d;
    IDXGISwapChain_GetDesc(chain, &d);
    if (d.BufferDesc.Width != (u32)r.right || d.BufferDesc.Height != (u32)r.bottom) check(IDXGISwapChain_ResizeBuffers(chain, 0, (u32)r.right, (u32)r.bottom, DXGI_FORMAT_UNKNOWN, 0), "resize the window buffers");
    ID3D11Texture2D *back;
    ID3D11RenderTargetView *target;
    check(IDXGISwapChain_GetBuffer(chain, 0, &IID_ID3D11Texture2D, (void **)&back), "get the window buffer");
    check(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)back, nullptr, &target), "draw to the window");
    D3D11_VIEWPORT v = {.Width = (float)r.right, .Height = (float)r.bottom, .MaxDepth = 1};
    ID3D11DeviceContext_OMSetRenderTargets(gpu, 1, &target, nullptr);
    ID3D11DeviceContext_RSSetViewports(gpu, 1, &v);
    ID3D11DeviceContext_Draw(gpu, 3, 0);
    ID3D11RenderTargetView_Release(target);
    ID3D11Texture2D_Release(back);
    IDXGISwapChain_Present(chain, 1, 0);
}

static void refresh(HWND window)
{
    Shown s;
    if (!surface_shown(display, &s)) return;
    if (s.width != width || s.height != height) resize_screen(window, &s), s.left = s.top = 0, s.right = width, s.bottom = height;
    D3D11_BOX b = {s.left, s.top, 0, min(s.right, width), min(s.bottom, height), 1};
    if (b.left >= b.right || b.top >= b.bottom) return;
    ID3D11DeviceContext_UpdateSubresource(gpu, (ID3D11Resource *)screen, 0, &b, s.pixels + (u64)b.top * s.row + b.left * 4, s.row, 0);
    ID3D11DeviceContext_GenerateMips(gpu, view);
    draw(window);
}

static void touch(HWND window, LPARAM l, Phase phase)
{
    RECT r;
    GetClientRect(window, &r);
    double x = (double)(i16)LOWORD(l) / r.right, y = (double)(i16)HIWORD(l) / r.bottom;
    touch_send(min(max(x, 0.0), 1.0), min(max(y, 0.0), 1.0), phase);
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

static bool control(HWND window, UINT id, WPARAM w, LPARAM l)
{
    static double x, y;
    RECT r;
    switch (id) {
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK:
        GetClientRect(window, &r);
        x = min(max((i16)LOWORD(l), 0), r.right) / (double)r.right, y = min(max((i16)HIWORD(l), 0), r.bottom) / (double)r.bottom;
        if (w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) SetCapture(window);
        else if (GetCapture() == window) ReleaseCapture();
        hid_pointer(x, y, (w & MK_LBUTTON ? 1 : 0) | (w & MK_RBUTTON ? 2 : 0) | (w & MK_MBUTTON ? 4 : 0));
        return true;
    case WM_MOUSEWHEEL: hid_scroll(0, (i16)HIWORD(w) / 120.0); return true;
    case WM_MOUSEHWHEEL: hid_scroll((i16)HIWORD(w) / -120.0, 0); return true;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        if (w == VK_F4 && l >> 29 & 1) return false;
        key(l);
        return true;
    case WM_CHAR: case WM_SYSCHAR: return true;
    }
    return false;
}

static LRESULT CALLBACK on_message(HWND window, UINT id, WPARAM w, LPARAM l)
{
    static u64 moved;
    if (display == DESKTOP && control(window, id, w, l)) return 0;
    switch (id) {
    case WM_LBUTTONDOWN:
        SetCapture(window);
        touch(window, l, TOUCH_DOWN);
        return 0;
    case WM_MOUSEMOVE:
        if (GetCapture() == window && mach_time() - moved >= 16000000) moved = mach_time(), touch(window, l, TOUCH_MOVE);
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == window) ReleaseCapture(), touch(window, l, TOUCH_UP);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_PAINT:
        ValidateRect(window, nullptr);
        draw(window);
        return 0;
    case WM_SIZING: {
        RECT *r = (RECT *)l, edge = {};
        AdjustWindowRectExForDpi(&edge, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(window));
        i32 dx = edge.right - edge.left, dy = edge.bottom - edge.top;
        if (!height) return TRUE;
        if (w == WMSZ_TOP || w == WMSZ_BOTTOM) r->right = r->left + dx + (i32)((i64)(r->bottom - r->top - dy) * width / height);
        else r->bottom = r->top + dy + (i32)((i64)(r->right - r->left - dx) * height / width);
        return TRUE;
    }
    }
    return DefWindowProcW(window, id, w, l);
}

void show_main(const wchar_t *dir, Display d)
{
    display = d;
    vfs_init(dir);
    kernel_open();
    HANDLE wait[] = {frame_event(d), OpenProcess(SYNCHRONIZE, FALSE, K->server)};
    if (!wait[1]) die("nothing is running");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW c = {.lpfnWndProc = on_message, .hInstance = GetModuleHandleW(nullptr), .hCursor = LoadCursorW(nullptr, IDC_ARROW), .lpszClassName = L"Quince"};
    RegisterClassW(&c);
    HWND window = CreateWindowExW(0, c.lpszClassName, d == DESKTOP ? L"Quince Desktop" : L"Quince", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 400, 800, nullptr, nullptr, c.hInstance, nullptr);
    if (!window) die("cannot create a window (%lu)", GetLastError());
    open_gpu(window);
    refresh(window);
    for (;;) {
        u32 r = MsgWaitForMultipleObjects(2, wait, FALSE, INFINITE, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 + 1) return;
        if (r == WAIT_OBJECT_0) refresh(window);
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) {
            if (m.message == WM_QUIT) return;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}
