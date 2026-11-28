#include "ao/D3DHook.h"
#include "ao/Overlay.h"
#include "Log.h"

#include <windows.h>
#include <d3d9.h>

namespace ao {
namespace {

// Standard, 0-indexed IDirect3DDevice9 vtable slot for EndScene. This is
// part of the public, documented COM ABI for this interface (fixed by
// Microsoft since DirectX 9 shipped) - not something reverse-engineered
// from this game, and identical for every IDirect3DDevice9 on every
// Windows machine regardless of GPU/driver.
constexpr int kEndSceneVTableIndex = 42;

Overlay* g_overlay = nullptr;
void** g_vtable = nullptr;

typedef HRESULT(WINAPI* EndSceneFn)(IDirect3DDevice9*);
EndSceneFn g_originalEndScene = nullptr;

HRESULT WINAPI Hook_EndScene(IDirect3DDevice9* device) {
    // Always call the real EndScene FIRST - the game must keep rendering
    // completely normally whether or not our own drawing below succeeds.
    const HRESULT hr = g_originalEndScene ? g_originalEndScene(device) : D3D_OK;

    if (g_overlay && device) {
        IDirect3DSurface9* backBuffer = nullptr;
        if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) && backBuffer) {
            D3DSURFACE_DESC desc{};
            backBuffer->GetDesc(&desc);

            HDC hdc = nullptr;
            if (SUCCEEDED(backBuffer->GetDC(&hdc)) && hdc) {
                g_overlay->RenderFrame(hdc, static_cast<int>(desc.Width),
                                       static_cast<int>(desc.Height));
                backBuffer->ReleaseDC(hdc);
            }
            backBuffer->Release();
        }
    }

    return hr;
}

// Creates a throwaway, invisible, minimal Direct3D 9 device purely so its
// vtable can be read (see D3DHook.h's class comment for why this is safe
// and sufficient - the vtable array is shared by every device the same
// driver creates on this machine, this one and the game's real one alike).
// Returns the created device (caller must Release() it) or nullptr on
// failure. On success, *outWindow receives the hidden helper window this
// creates (caller must DestroyWindow it after releasing the device); on
// failure *outWindow is left untouched.
IDirect3DDevice9* CreateDummyDevice(HWND* outWindow) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AndreasOnlineD3DHookDummy";
    // Ignore the return value: if some other instance of this same DLL
    // already registered it in this process, RegisterClassExW fails with
    // ERROR_CLASS_ALREADY_EXISTS and CreateWindowExW below still works fine
    // against the already-registered class.
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        return nullptr;
    }

    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        DestroyWindow(hwnd);
        return nullptr;
    }

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;

    IDirect3DDevice9* device = nullptr;
    const HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                          D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                          &pp, &device);
    d3d->Release();

    if (FAILED(hr) || !device) {
        DestroyWindow(hwnd);
        return nullptr;
    }

    *outWindow = hwnd;
    return device;
}

} // namespace

bool Install(Overlay* overlay) {
    if (g_vtable) {
        return true; // already installed
    }

    g_overlay = overlay;

    HWND dummyWnd = nullptr;
    IDirect3DDevice9* dummyDevice = CreateDummyDevice(&dummyWnd);
    if (!dummyDevice) {
        log::Error("D3DHook::Install: could not create a throwaway D3D9 "
                   "device (no D3D9 driver, or GPU busy?) - in-game HUD "
                   "disabled, everything else in the plugin is unaffected");
        return false;
    }

    // An IDirect3DDevice9* (like every COM object) points at its own vtable
    // as the very first pointer-sized field of the object - this is the
    // standard, documented COM object layout, true for every COM interface
    // on Windows, not something specific to this device or driver.
    void** vtable = *reinterpret_cast<void***>(dummyDevice);

    dummyDevice->Release();
    DestroyWindow(dummyWnd);

    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[kEndSceneVTableIndex], sizeof(void*),
                         PAGE_EXECUTE_READWRITE, &oldProtect)) {
        log::Error("D3DHook::Install: VirtualProtect on the D3D9 vtable "
                   "failed (%lu) - in-game HUD disabled, everything else in "
                   "the plugin is unaffected", GetLastError());
        return false;
    }

    g_originalEndScene = reinterpret_cast<EndSceneFn>(vtable[kEndSceneVTableIndex]);
    vtable[kEndSceneVTableIndex] = reinterpret_cast<void*>(&Hook_EndScene);

    DWORD unused = 0;
    VirtualProtect(&vtable[kEndSceneVTableIndex], sizeof(void*), oldProtect, &unused);

    g_vtable = vtable;

    log::Info("D3DHook: EndScene hook installed - chat/status HUD will now "
              "draw inside the game's own frame");
    return true;
}

void Shutdown() {
    if (!g_vtable || !g_originalEndScene) {
        return;
    }

    DWORD oldProtect = 0;
    if (VirtualProtect(&g_vtable[kEndSceneVTableIndex], sizeof(void*),
                        PAGE_EXECUTE_READWRITE, &oldProtect)) {
        g_vtable[kEndSceneVTableIndex] = reinterpret_cast<void*>(g_originalEndScene);
        DWORD unused = 0;
        VirtualProtect(&g_vtable[kEndSceneVTableIndex], sizeof(void*), oldProtect, &unused);
    }

    g_vtable = nullptr;
    g_originalEndScene = nullptr;
    g_overlay = nullptr;
}

} // namespace ao
