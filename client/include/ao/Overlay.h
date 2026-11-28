#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

struct HDC__; // forward-declare HDC's pointee so this header stays windows.h-free
using HDC = HDC__*;

namespace ao {

// Fix (2026-11-28): this used to be its own always-on-top Win32 window,
// drawn entirely outside the game's renderer. That worked in windowed mode,
// but the user runs the game in real exclusive fullscreen - a DirectX
// exclusive-fullscreen surface owns the entire display and does not
// composite with ANY other window, however WS_EX_TOPMOST it is, so the old
// window was always invisible (not a z-order bug, a fundamental fullscreen
// limitation). The fix is ao::D3DHook (D3DHook.h/.cpp): it hooks
// IDirect3DDevice9::EndScene itself (a generic, engine-independent Win32
// technique - no GTA-specific address needed at all, unlike everything in
// GameAddrs.h) and calls RenderFrame() below once per frame, drawing with
// plain GDI directly onto the game's own back buffer via
// IDirect3DSurface9::GetDC. This class now ONLY owns the overlay's data
// (status/players/chat) and keyboard handling (still polled globally with
// GetAsyncKeyState, unrelated to any window) - Start()/Stop() just run that
// keyboard-polling thread; there is no window anymore.
//
// Controls (polled globally with GetAsyncKeyState, same as before - this
// never took or needed keyboard focus):
//   F10     - show/hide the panel
//   T       - open the chat input line
//   Enter   - send the typed line (sent via the callback set with
//             SetSendCallback; the line itself is not echoed locally - it
//             shows up once the server broadcasts it back, same as for
//             every other player)
//   Escape  - cancel typing without sending
//   Backspace, letters, digits, space - edit the typed line
class Overlay {
public:
    Overlay();
    ~Overlay();

    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    // Spawns the keyboard-polling thread. Safe to call only once. Never
    // fatal if it fails for some reason - it logs and the overlay is simply
    // never interactive; nothing else in the plugin depends on it.
    void Start();
    void Stop();

    // Thread-safe: called from the network polling thread.
    void SetStatus(const std::string& line);
    void SetPlayers(std::vector<std::pair<uint32_t, std::string>> players);
    void AddChatLine(const std::string& line);

    // Invoked on the overlay's own thread when the user presses Enter with a
    // non-empty typed line. Set this before Start().
    void SetSendCallback(std::function<void(const std::string&)> cb);

    // Draws the HUD (status/players/chat/input line) onto an already-selected
    // GDI device context, 'width' x 'height' in size, at a small fixed inset
    // from its top-left corner. Called by D3DHook once per frame, from
    // inside the game's own EndScene - see D3DHook.cpp. Thread-safe the same
    // way the Set*/Add* methods above are (takes the same internal lock).
    // Does nothing (returns immediately) if the panel is currently hidden
    // (F10).
    void RenderFrame(HDC hdc, int width, int height);

    // Implementation detail (Pimpl), public only so the free functions that
    // implement the window thread in Overlay.cpp can name the type - nothing
    // outside Overlay.cpp should ever reference ao::Overlay::Impl.
    struct Impl;

private:
    Impl* m_impl = nullptr;
};

} // namespace ao
