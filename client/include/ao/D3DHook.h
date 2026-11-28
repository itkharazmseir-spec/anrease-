#pragma once

// D3DHook: renders ao::Overlay's HUD inside the game's own Direct3D 9 frame,
// instead of the old separate overlay window (see Overlay.h's class comment
// for why a separate window doesn't work at all in this user's exclusive
// fullscreen setup).
//
// HOW IT WORKS (and why it needs no new GTA-specific reverse-engineered
// address at all, unlike every other file under ao/):
//
//   1. Install() creates its OWN throwaway Direct3D 9 device, via the
//      standard public Direct3DCreate9()/CreateDevice() Win32 API - nothing
//      to do with GTA, just a tiny invisible helper window. This throwaway
//      device is only ever used to read ONE thing: the address of its
//      IDirect3DDevice9 vtable.
//   2. That vtable address is NOT private to our throwaway device. Every
//      IDirect3DDevice9 instance created by the same graphics driver on the
//      same machine (ours, and the game's real one) shares the exact same
//      vtable array in memory - this is standard COM/C++ virtual-function-
//      table behavior, not something specific to Direct3D or to GTA. So
//      patching one function pointer in THAT shared array - EndScene, at
//      its fixed, standard-ABI vtable slot (42) - redirects the GAME's own
//      calls to EndScene too, even though we never touched, found, or even
//      looked at the game's own device pointer.
//   3. The throwaway device is released right after its vtable pointer is
//      read (the vtable memory itself persists - it belongs to the driver's
//      loaded module, not to any one device instance, so releasing our
//      device does not invalidate it).
//   4. Our replacement EndScene always calls the ORIGINAL EndScene first
//      (via the pointer we saved before overwriting it), so the game keeps
//      rendering completely normally; only AFTER that do we grab the real
//      back buffer via the real device's own
//      IDirect3DDevice9::GetBackBuffer/IDirect3DSurface9::GetDC and draw the
//      HUD on top with plain GDI (Overlay::RenderFrame). ReleaseDC restores
//      the surface before returning.
//
// Risk/limitations honestly disclosed:
//   - This patches a *process-wide*, driver-owned vtable for as long as the
//     plugin is loaded. Shutdown() restores the original pointer; if the
//     process is killed without going through an orderly unload, the patch
//     is never reverted, but the whole process is exiting at that point
//     anyway, so there is nothing left for it to affect.
//   - Device loss / Reset() (e.g. Alt-Tab in fullscreen, a resolution
//     change) does NOT invalidate this hook: Reset() is a method on the
//     existing device object, it doesn't get a new vtable or move the
//     EndScene slot, so the patched pointer keeps working across a Reset()
//     with no extra handling needed.
//   - If some other overlay (Steam, Discord, RGSC, etc.) ALSO hooks
//     EndScene, whichever installs last wins the outer slot and calls the
//     other's hook as its "original" - every D3D9 overlay mod on earth is in
//     this same situation; it is not specific to this project.

namespace ao {

class Overlay;

// Call once, any time after DLL load (Install() creates its own throwaway
// device and never touches the game's real device, so there is no ordering
// requirement against the game's own D3D9 initialization).
//
// 'overlay' must outlive the hook - pass the same global ao::Overlay
// instance Main.cpp already owns. Install() does not take ownership of it,
// and does not call Overlay::Start() - that is still Main.cpp's job.
//
// Returns false (and logs why) if it could not create a throwaway D3D9
// device or could not make the vtable's memory page writable; in that case
// the HUD simply never draws and nothing else in the plugin is affected.
bool Install(Overlay* overlay);

// Restores the original EndScene pointer. Safe to call even if Install()
// failed or was never called.
void Shutdown();

} // namespace ao
