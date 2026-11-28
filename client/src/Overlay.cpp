#include "ao/Overlay.h"

#include "Log.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <deque>
#include <mutex>

namespace ao {

namespace {
constexpr int kPanelX      = 12;
constexpr int kPanelY      = 110;
constexpr int kPanelWidth  = 380;
constexpr int kPanelHeight = 300;
constexpr int kLineHeight = 16;

constexpr size_t kMaxChatLines = 8;
constexpr size_t kMaxPlayerLines = 10;
constexpr size_t kMaxInputLen = 120; // keeps room under proto::kMaxChatLen (128)

constexpr unsigned int kVkChat   = 'T';
constexpr unsigned int kVkToggle = VK_F10;
} // namespace

struct Overlay::Impl {
    HANDLE thread = nullptr;
    volatile bool running = false;
    volatile bool stopRequested = false;

    std::mutex mutex;
    std::string status = "AndreasOnline: starting...";
    std::vector<std::pair<uint32_t, std::string>> players;
    std::deque<std::string> chatLines;

    // Visibility (F10) and typing state: touched only on the game's render
    // thread now (RenderFrame is called from D3DHook's EndScene hook, and
    // PollKeyboardAndEditBuffer runs on our own thread below - see the
    // 'visible' comment on PollKeyboardAndEditBuffer for why this one flag
    // is still safe without a lock even though two threads touch it).
    volatile bool visible = true;
    bool typing = false;
    std::string inputBuffer;
    bool prevKeyDown[256] = {};

    std::function<void(const std::string&)> sendCallback;

    void PollKeyboardAndEditBuffer();
    void Paint(HDC hdc, int width, int height);
};

namespace {

bool EdgeDown(Overlay::Impl* impl, unsigned int vk) {
    const bool down = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    const bool edge = down && !impl->prevKeyDown[vk & 0xFF];
    impl->prevKeyDown[vk & 0xFF] = down;
    return edge;
}

// Fix (2026-11-28): no window anymore (see Overlay.h's class comment) - this
// thread now ONLY polls the keyboard and edits the chat input buffer.
// RenderFrame() (called from D3DHook's EndScene hook, on the game's own
// render thread) reads the same Impl fields this writes - 'visible' is a
// single bool (word-sized, read/write is atomic on x86 without a lock by
// construction) and inputBuffer/typing are only ever READ by RenderFrame,
// never written by it, so a plain std::mutex around the already-shared
// status/players/chatLines fields (unchanged from before) is enough; no new
// synchronization is needed for the fields this adds.
DWORD WINAPI OverlayThreadProc(LPVOID param) {
    auto* impl = static_cast<Overlay::Impl*>(param);
    impl->running = true;

    while (!impl->stopRequested) {
        impl->PollKeyboardAndEditBuffer();
        Sleep(15);
    }

    impl->running = false;
    return 0;
}

} // namespace

void Overlay::Impl::PollKeyboardAndEditBuffer() {
    if (!typing) {
        if (EdgeDown(this, kVkToggle)) {
            visible = !visible;
        }
        if (EdgeDown(this, kVkChat)) {
            typing = true;
            inputBuffer.clear();
        }
        return;
    }

    // While typing, also keep F10 working (chat shouldn't block hiding).
    if (EdgeDown(this, kVkToggle)) {
        visible = !visible;
    }

    if (EdgeDown(this, VK_RETURN)) {
        if (!inputBuffer.empty() && sendCallback) {
            sendCallback(inputBuffer);
        }
        inputBuffer.clear();
        typing = false;
        return;
    }
    if (EdgeDown(this, VK_ESCAPE)) {
        inputBuffer.clear();
        typing = false;
        return;
    }
    if (EdgeDown(this, VK_BACK)) {
        if (!inputBuffer.empty()) inputBuffer.pop_back();
        return;
    }
    if (EdgeDown(this, VK_SPACE)) {
        if (inputBuffer.size() < kMaxInputLen) inputBuffer.push_back(' ');
        return;
    }

    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    for (unsigned int vk = '0'; vk <= '9'; ++vk) {
        if (EdgeDown(this, vk) && inputBuffer.size() < kMaxInputLen) {
            inputBuffer.push_back(static_cast<char>(vk));
        }
    }
    for (unsigned int vk = 'A'; vk <= 'Z'; ++vk) {
        if (EdgeDown(this, vk) && inputBuffer.size() < kMaxInputLen) {
            char c = static_cast<char>(vk);
            if (!shift) c = static_cast<char>(c - 'A' + 'a');
            inputBuffer.push_back(c);
        }
    }
}

// Fix (2026-11-28): draws onto whatever HDC D3DHook hands us (the game's own
// back buffer, via IDirect3DSurface9::GetDC - see D3DHook.cpp), at a fixed
// inset from the top-left corner, clamped to the actual frame size so this
// never tries to draw outside the back buffer if the game is running at a
// smaller resolution than the panel. No real per-pixel alpha blending here
// (unlike the old layered window's LWA_ALPHA) - GetDC's HDC has no alpha
// channel of its own, and adding true translucency would need a separate
// AlphaBlend (msimg32.lib) pass; a plain solid panel is a reasonable first
// cut and strictly an improvement over "invisible in fullscreen", not a
// regression from the old windowed look, which disclosed real translucency
// but was broken for this user's setup entirely.
void Overlay::Impl::Paint(HDC hdc, int width, int height) {
    RECT rc;
    rc.left   = kPanelX;
    rc.top    = kPanelY;
    rc.right  = std::min(width,  kPanelX + kPanelWidth);
    rc.bottom = std::min(height, kPanelY + kPanelHeight);
    if (rc.right <= rc.left || rc.bottom <= rc.top) return; // frame too small

    HBRUSH bg = CreateSolidBrush(RGB(18, 18, 18));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    FrameRect(hdc, &rc, reinterpret_cast<HBRUSH>(GetStockObject(DKGRAY_BRUSH)));

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));

    std::string statusCopy;
    std::vector<std::pair<uint32_t, std::string>> playersCopy;
    std::deque<std::string> chatCopy;
    {
        std::lock_guard<std::mutex> lock(mutex);
        statusCopy = status;
        playersCopy = players;
        chatCopy = chatLines;
    }

    // Text coordinates are now in whole-back-buffer device space (hdc is the
    // game's own back buffer, not a window with its own 0,0-origin client
    // area), so every line is offset by the panel's top-left corner.
    int y = kPanelY + 6;
    auto DrawLine = [&](const std::string& text, COLORREF color) {
        SetTextColor(hdc, color);
        TextOutA(hdc, kPanelX + 8, y, text.c_str(), static_cast<int>(text.size()));
        y += kLineHeight;
    };

    DrawLine(statusCopy, RGB(255, 200, 60));
    y += 4;

    char buf[160];
    std::snprintf(buf, sizeof(buf), "Players (%zu):", playersCopy.size());
    DrawLine(buf, RGB(200, 200, 255));
    size_t shown = 0;
    for (const auto& p : playersCopy) {
        if (shown++ >= kMaxPlayerLines) {
            DrawLine("  ...", RGB(150, 150, 150));
            break;
        }
        std::snprintf(buf, sizeof(buf), "  [%u] %s", p.first, p.second.c_str());
        DrawLine(buf, RGB(255, 255, 255));
    }
    y += 4;

    DrawLine("Chat:", RGB(200, 200, 255));
    for (const auto& line : chatCopy) {
        DrawLine(line, RGB(230, 230, 230));
    }
    y += 4;

    if (typing) {
        std::string line = "> " + inputBuffer + "_";
        DrawLine(line, RGB(120, 255, 120));
    } else {
        DrawLine("[T] chat   [F10] hide", RGB(140, 140, 140));
    }
}

Overlay::Overlay() : m_impl(new Impl()) {}

Overlay::~Overlay() {
    Stop();
    delete m_impl;
}

void Overlay::Start() {
    if (m_impl->thread) return; // already started
    m_impl->stopRequested = false;
    m_impl->thread = CreateThread(nullptr, 0, OverlayThreadProc, m_impl, 0, nullptr);
    if (!m_impl->thread) {
        log::Error("Overlay: CreateThread failed (%lu) - HUD disabled", GetLastError());
    }
}

void Overlay::Stop() {
    if (!m_impl->thread) return;
    m_impl->stopRequested = true;
    WaitForSingleObject(m_impl->thread, 2000);
    CloseHandle(m_impl->thread);
    m_impl->thread = nullptr;
}

void Overlay::RenderFrame(HDC hdc, int width, int height) {
    if (!m_impl->visible) return;
    m_impl->Paint(reinterpret_cast<::HDC>(hdc), width, height);
}

void Overlay::SetStatus(const std::string& line) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->status = line;
}

void Overlay::SetPlayers(std::vector<std::pair<uint32_t, std::string>> players) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->players = std::move(players);
}

void Overlay::AddChatLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->chatLines.push_back(line);
    while (m_impl->chatLines.size() > kMaxChatLines) m_impl->chatLines.pop_front();
}

void Overlay::SetSendCallback(std::function<void(const std::string&)> cb) {
    // Only ever written before Start() per the header's contract, and only
    // ever read on the overlay's own thread afterwards - no lock needed.
    m_impl->sendCallback = std::move(cb);
}

} // namespace ao
