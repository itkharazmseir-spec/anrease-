// Andreas Online - client entry point (ASI plugin).
//
// plugin-sdk convention: a global object whose constructor runs when the
// ASI Loader loads this DLL. We only *register* callbacks here; all game
// access happens later inside those callbacks, on the game's main thread.
//
// --- RGL BUILD NOTICE -------------------------------------------------
// This exe (Rockstar Games Launcher build - confirmed via the embedded
// "RLAUNCHER"/"RLAUNCHER_HS" strings) is not one of the versions
// plugin-sdk recognises (PLUGIN_SGV_10US / PLUGIN_SGV_STEAM only cover up
// to the Dec-2014 "NewSteam R2" patch). Two things had to change from the
// original 1.0-only design as a result:
//
//   1. GetGameVersion()/ValidateGameVersion() are no longer used: they
//      would reject this exe outright (as they already were doing, which
//      is how this was first caught). We instead verify our own, manually
//      found FindPlayerPed address against a byte fingerprint at runtime -
//      see ao/GameAddrs.h for exactly how it was found and why it's
//      trustworthy.
//
//   2. Events::gameProcessEvent / drawingEvent / initGameEvent /
//      shutdownRwEvent are no longer registered. Those hook specific CALL
//      instructions inside specific game functions that we have NOT found
//      for this build yet (unlike FindPlayerPed, they don't have the same
//      "called from everywhere, easy to fingerprint by xref count"
//      property - they're one-off call sites). Registering them with the
//      old 1.0 addresses would patch the wrong bytes in this exe and very
//      likely crash the game on load.
//
//      Instead, a plain Win32 thread polls LocalPlayer::Update() every
//      50ms. This gets position/health/vehicle tracking and file logging
//      working without needing those four addresses at all. The trade-off
//      is the on-screen F9 overlay: safely drawing with CFont/RenderWare
//      needs to happen on the game's own thread at a point the engine
//      considers safe to render (that's what drawingEvent provided) - a
//      separate polling thread cannot do this safely, so the overlay is
//      disabled rather than shipped as a likely crash. DebugOverlay.*/
//      the F9 toggle are left in the tree, unused, for whoever finds the
//      real drawingEvent address later.
//
// --- NETWORKING (step 2) -----------------------------------------------
// The same polling thread now also pumps NetworkClient::Poll() and sends a
// PlayerState snapshot ~10 times/sec once the handshake is accepted.
// Connecting is entirely best-effort: if AndreasOnline.cfg is missing, or
// points at an address nobody is listening on, the plugin logs that and
// keeps working exactly as it did before networking existed - position
// tracking and the local log are never affected by the network state.
// An overlay (ao::Overlay) also shows connection status, the player roster,
// and chat. It used to be its own separate always-on-top Win32 window,
// drawn entirely outside the game's own renderer; as of 2026-11-28 it is
// instead drawn directly inside the game's own Direct3D frame via
// ao::D3DHook, because the old separate window is invisible under this
// user's real exclusive fullscreen (see Overlay.h and D3DHook.h for the
// full story). Either way it keeps working regardless of the game-address
// risk below.
//
// --- REMOTE PEDS + VEHICLE SYNC (step 3, 2026-11-26) --------------------
// CPopulation::AddPed's real address for this RGL build was found (see
// ao/GameAddrs.h for the full evidence chain) - remote players now get a
// real, visible CPed via ao::RemotePedManager (RemotePeds.h/.cpp), spawned
// and updated from NetworkClient's PlayerState/PlayerLeft callbacks, wired
// up below. CCarCtrl::CreateCarForScript's real address was found the same
// way shortly after (also in GameAddrs.h) - a remote player who is driving
// now shows up as a real, moving CVehicle of the right model instead of a
// ped floating at the car's position; RemotePedManager switches between a
// ped and a vehicle per player as their PlayerState.vehicleModel changes.
// This is the riskiest game-memory interaction in the project so far:
// unlike every previous address (all read-only), AddPed/CreateCarForScript
// allocate into and mutate the game's own global ped/vehicle pools from this
// background polling thread, with no verified-safe main-thread hook to do
// it on instead - see RemotePeds.h for the full risk disclosure. Treat this
// as experimental: save your game before testing, and watch for crashes.
//
// --- CRASH FIX (2026-11-27) ----------------------------------------------
// User testing with FakePlayer.exe (a standalone network-test tool, not part
// of this project) surfaced the risk disclosed two paragraphs up as a real,
// 100%-reproducible crash the moment a remote player's first PlayerState
// arrives: Windows Event Viewer confirmed it as an access violation inside
// gta_sa.exe itself (not this .asi). A first attempt suspended only the
// game's assumed "main" thread by id - real re-testing showed the crash
// still happened, meaning that assumption didn't hold for this RGL build.
// RemotePedManager's AddPed/CreateCarForScript calls now instead briefly
// suspend EVERY OTHER thread in the whole process for just the duration of
// each call, via AllThreadsSuspendGuard - no "which thread is the main one"
// guess required at all. See client/src/MainThreadGuard.h for the full
// design, its revision history, and its own, different, honestly-disclosed
// residual risk (a rare deadlock instead of a crash).
//
// --- DAMAGE SYNC (item 5, 2026-11-27) -----------------------------------
// Real weapon-fire detection (CPed::GiveWeapon or equivalent) was
// investigated and could not be completed for this build - see
// docs/RGL_COMPAT_NOTES.md's "Item 5" section for the full, honest account
// (merged/un-splittable function blobs, one false-positive address, and an
// unresolvable CFG-style indirect thunk). Instead, RemotePedManager watches
// each remote avatar's CPed::m_fHealth/m_fArmour - fields this project
// already reads/writes safely - for a drop caused by OUR OWN local engine
// (we shot it, an explosion, a collision, anything) and reports it over the
// network as a new DamageReport message; the real victim's own client then
// applies it to their own real ped. No new game address is used anywhere in
// this feature.

#include "plugin.h"

#include "ao/Version.h"
#include "ao/GameAddrs.h"
#include "ao/NetworkClient.h"
#include "ao/Overlay.h"
#include "ao/D3DHook.h"
#include "LocalPlayer.h"
#include "Log.h"
#include "NetworkConfig.h"
#include "RemotePeds.h"
#include "MainThreadDispatch.h"

#include "eWeaponType.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <windows.h>

using namespace plugin;

namespace {

ao::LocalPlayer      g_localPlayer;
ao::NetworkClient    g_network;
ao::Overlay          g_overlay;
ao::RemotePedManager g_remotePeds;

constexpr DWORD kPollIntervalMs    = 25;    // local player snapshot refresh rate (2026-12-22: was 50)
constexpr DWORD kLogIntervalMs     = 5000;  // unchanged from the original design
constexpr DWORD kNetSendIntervalMs = 50;    // ~20 Hz PlayerState updates (2026-12-22: was 100 = 10 Hz,
                                            // too sparse for smooth remote movement)
constexpr DWORD kOverlaySyncMs     = 250;   // player-list/status refresh rate for the HUD

DWORD WINAPI PollThreadProc(LPVOID) {
    DWORD msSinceLastLog = 0;
    DWORD msSinceLastSend = 0;
    DWORD msSinceOverlaySync = 0;

    // Spawn-position log (2026-11-27): logged exactly ONCE, the first time
    // this poll loop sees a valid local-player snapshot - i.e. wherever the
    // game actually put the player this session (a fresh new game, a loaded
    // save, whatever the user's own routine is - this makes no assumption
    // about it). This exists purely to make testing with FakePlayer.exe
    // easier: instead of guessing a hardcoded in-game coordinate (which
    // could be wrong, or simply not match what "default" means for this
    // user's own save/testing routine), this one line always has the exact
    // answer, as soon as the game loads, with no waiting for the periodic
    // "pos" log below.
    bool loggedSpawnPos = false;

    for (;;) {
        g_localPlayer.Update();
        g_network.Poll();

        // Delivers damage detected on remote avatars to the network layer
        // (this thread) and, only if the main-thread hook is not running,
        // does the remote-player frame update from here as a fallback.
        // Normally remote players are moved every frame by
        // RemotePedManager::FrameUpdate on the game's own thread.
        g_remotePeds.Tick();

        const auto& s = g_localPlayer.Snapshot();
        g_remotePeds.SetLocalPosition(s.x, s.y, s.valid, s.interior);

        if (s.valid && !loggedSpawnPos) {
            loggedSpawnPos = true;
            ao::log::Info("SPAWN pos %.3f %.3f %.3f  heading %.3f rad - use these "
                          "three numbers (x y z) as FakePlayer.exe's start position "
                          "to see the fake player appear right where you are now",
                          s.x, s.y, s.z, s.headingRad);
        }

        if (s.valid && msSinceLastSend >= kNetSendIntervalMs) {
            msSinceLastSend = 0;

            ao::proto::PlayerState state{};
            state.x = s.x;
            state.y = s.y;
            state.z = s.z;
            state.headingRad = s.headingRad;
            state.health = s.health;
            state.armour = s.armour;
            state.vehicleModel = s.inVehicle ? s.vehicleModel : -1;
            state.pedModel = s.pedModel;
            g_network.SendPlayerState(state);
        }

        if (s.valid && msSinceLastLog >= kLogIntervalMs) {
            msSinceLastLog = 0;
            ao::log::Info("pos %.3f %.3f %.3f  heading %.3f rad  veh %d",
                          s.x, s.y, s.z, s.headingRad,
                          s.inVehicle ? s.vehicleModel : -1);
        }

        if (msSinceOverlaySync >= kOverlaySyncMs) {
            msSinceOverlaySync = 0;

            char statusBuf[160];
            if (g_network.IsReady()) {
                std::snprintf(statusBuf, sizeof(statusBuf),
                              "AndreasOnline - connected (id %u)", g_network.LocalPlayerId());
            } else if (g_network.IsConnected()) {
                std::snprintf(statusBuf, sizeof(statusBuf), "AndreasOnline - connecting...");
            } else {
                std::snprintf(statusBuf, sizeof(statusBuf),
                              "AndreasOnline - no server (see AndreasOnline.cfg)");
            }
            g_overlay.SetStatus(statusBuf);
            g_overlay.SetPlayers(g_network.GetPlayers());
        }

        Sleep(kPollIntervalMs);
        msSinceLastLog += kPollIntervalMs;
        msSinceLastSend += kPollIntervalMs;
        msSinceOverlaySync += kPollIntervalMs;
    }
    return 0;
}

class AndreasOnlineClient {
public:
    AndreasOnlineClient() {
        // GetPluginDirRelativePathA returns a pointer to an internal buffer:
        // copy it immediately.
        const std::string logPath = paths::GetPluginDirRelativePathA("AndreasOnline.log");
        ao::log::Init(logPath);
        ao::log::Info("%s %s loading (protocol %u)",
                      ao::kProductName, ao::kVersionString,
                      static_cast<unsigned>(ao::kProtocolVersion));
        ao::log::Info("RGL build detected (plugin-sdk version check bypassed - "
                      "see Main.cpp/GameAddrs.h)");

        if (!ao::VerifyFindPlayerPedFingerprint()) {
            ao::log::Error("FindPlayerPed fingerprint mismatch - game was "
                           "updated since this build's addresses were "
                           "verified. Plugin disabled; re-run the Ghidra "
                           "analysis in GameAddrs.h and update the address "
                           "before re-enabling.");
            return;
        }

        // Wire the overlay's chat input up to the network layer, and route
        // every incoming ChatMessage (including the echo of our own sent
        // lines - the server broadcasts to everyone, sender included) back
        // to the overlay's chat log. Both callbacks must be set before
        // Start()/the polling thread begins.
        g_overlay.SetSendCallback([](const std::string& text) {
            // Item 6 ("weapon give", 2026-11-27): "/giveweapon <id> <ammo>"
            // is a LOCAL-ONLY test command, never sent to the server or any
            // other client - it calls LocalPlayer::GiveWeapon() directly on
            // our own real ped (see LocalPlayer.h/.cpp and docs/MEMORY.md).
            // <id> is an eWeaponType numeric value (e.g. 0x1E = AK47, 0x16 =
            // Pistol - see plugin-sdk's game_sa/enums/eWeaponType.h for the
            // full list). This exists purely to test the direct-struct-
            // write weapon-give mechanism before it is wired to the planned
            // store/purchase feature - see docs/MEMORY.md.
            if (text.rfind("/giveweapon", 0) == 0) {
                // %i (not %u) so "0x1E" parses as hex and a plain "30"
                // still parses as decimal - most people will copy weapon
                // ids in hex straight out of eWeaponType.h.
                int weaponId = 0;
                int ammo = 100;
                const int parsed = std::sscanf(text.c_str(), "/giveweapon %i %i", &weaponId, &ammo);
                if (parsed >= 1) {
                    const bool ok = g_localPlayer.GiveWeapon(
                        static_cast<eWeaponType>(static_cast<unsigned int>(weaponId)),
                        static_cast<uint32_t>(ammo));
                    char line[160];
                    std::snprintf(line, sizeof(line),
                                  ok ? "[local] gave weapon 0x%X x%u ammo"
                                     : "[local] FAILED to give weapon 0x%X "
                                       "(no slot for this id, or no local ped)",
                                  weaponId, ammo);
                    g_overlay.AddChatLine(line);
                } else {
                    g_overlay.AddChatLine("[local] usage: /giveweapon <idHexOrDec> [ammo]");
                }
                return;
            }
            g_network.SendChatMessage(text);
        });
        g_network.SetChatCallback([](uint32_t playerId, const std::string& text) {
            char line[200];
            std::snprintf(line, sizeof(line), "[%u] %s", playerId, text.c_str());
            g_overlay.AddChatLine(line);
        });

        // Wire remote-player PlayerState/PlayerLeft to RemotePedManager, so
        // other players get a real CPed (or CVehicle while driving) - see
        // RemotePeds.h for how and the risk disclosure. If either fingerprint
        // doesn't match (game updated since 2026-11-26), RemotePedManager
        // itself refuses every spawn attempt for that one rather than
        // calling into unknown code - these are only log lines here, they do
        // not disable the rest of the plugin.
        if (!ao::VerifyAddPedFingerprint()) {
            ao::log::Error("AddPed fingerprint mismatch - remote players will "
                           "not get a real in-game character (overlay roster "
                           "still works). Re-run the Ghidra analysis in "
                           "GameAddrs.h and update the address.");
        }
        if (!ao::VerifyCreateCarForScriptFingerprint()) {
            ao::log::Error("CreateCarForScript fingerprint mismatch - remote "
                           "players driving a vehicle will not get a real "
                           "in-game vehicle. Re-run the Ghidra analysis in "
                           "GameAddrs.h and update the address.");
        }
        if (!ao::VerifySetHeadingFingerprint()) {
            ao::log::Error("SetHeading fingerprint mismatch - remote peds/"
                           "vehicles will be positioned correctly but will "
                           "not visually turn to face the right direction. "
                           "Re-run the Ghidra analysis in GameAddrs.h and "
                           "update the address.");
        }
        g_network.SetPlayerStateCallback([](const ao::proto::PlayerState& state) {
            // Only records this as the next interpolation keyframe; it does
            // not move the ped/vehicle itself. PollThreadProc's Tick() call
            // (every 50ms) is what actually blends towards it, smoothing out
            // the ~100ms gaps between PlayerState packets instead of
            // teleporting to each one as it arrives.
            g_remotePeds.OnNetworkUpdate(state);
        });
        g_network.SetPlayerLeftCallback([](uint32_t playerId) {
            g_remotePeds.MarkDisconnected(playerId);
        });

        // Item 5 ("weapon/damage sync", 2026-11-27): RemotePedManager
        // watches each remote avatar ped for a health/armour drop caused by
        // OUR OWN local game engine (we shot it, it was in an explosion,
        // etc. - see RemotePeds.h's class comment for the full design) and
        // reports it here; we forward it to the server, which relays it to
        // the real victim's own client. Conversely, when a DamageReport
        // arrives naming US as the victim, we apply it to our own real ped.
        // No new game address is used anywhere in this - see Protocol.h's
        // DamageReport struct for why.
        g_remotePeds.SetDamageDetectedCallback([](uint32_t victimPlayerId, float healthDelta, float armourDelta) {
            g_network.SendDamageReport(victimPlayerId, healthDelta, armourDelta);
        });
        g_network.SetDamageReportCallback([](const ao::proto::DamageReport& report) {
            if (report.victimPlayerId != g_network.LocalPlayerId()) {
                return; // meant for a different client; we just saw the broadcast echo
            }
            g_localPlayer.ApplyDamage(report.healthDelta, report.armourDelta);
            ao::log::Info("took %.1f hp / %.1f armour damage from player %u",
                          report.healthDelta, report.armourDelta, report.attackerPlayerId);
        });

        // Item 7 ("store/purchase delivery", 2026-11-27): the server only
        // ever sends this addressed to a specific accountId (see
        // server/src/Main.cpp's PollPurchaseQueue) - still re-check it here
        // rather than trusting the server alone, since LocalAccountId() is
        // the one piece of ground truth this client actually has for "is
        // this purchase really mine". A purchase for an anonymous
        // connection (LocalAccountId() == 0) can never match, since
        // accountId 0 is never sent by the server either - see Protocol.h.
        g_network.SetPurchaseDeliveryCallback([](const ao::proto::PurchaseDelivery& delivery) {
            if (delivery.accountId == 0 || delivery.accountId != g_network.LocalAccountId()) {
                return; // not for us
            }
            const auto& snap = g_localPlayer.Snapshot();
            if (!snap.valid) {
                ao::log::Error("PurchaseDelivery arrived but there's no local player ped "
                               "right now (main menu/loading?) - item lost: itemKind %d, "
                               "itemId %d, amount %u",
                               (int)delivery.itemKind, delivery.itemId, delivery.amount);
                return;
            }
            if (delivery.itemKind == ao::proto::PurchaseItemKind::Vehicle) {
                const bool ok = g_remotePeds.SpawnStandaloneVehicle(delivery.itemId, snap.x, snap.y, snap.z);
                ao::log::Info("store delivery: vehicle model %d %s", delivery.itemId,
                              ok ? "spawned at your position" : "FAILED to spawn");
            } else if (delivery.itemKind == ao::proto::PurchaseItemKind::Weapon) {
                const bool ok = g_localPlayer.GiveWeapon(
                    static_cast<eWeaponType>(static_cast<unsigned int>(delivery.itemId)),
                    delivery.amount);
                ao::log::Info("store delivery: weapon 0x%X x%u ammo %s", delivery.itemId,
                              delivery.amount, ok ? "given" : "FAILED (no slot for this id?)");
            }
        });

        g_overlay.Start();

        // Fix (2026-11-28): draws the overlay's HUD inside the game's own
        // Direct3D frame instead of the old separate window, which is
        // invisible under this user's real exclusive fullscreen (DirectX
        // exclusive fullscreen never composites with any other window - see
        // Overlay.h's class comment and D3DHook.h for the full story).
        // Install() creates its own throwaway D3D9 device purely to patch a
        // shared, driver-wide vtable slot; it never touches the game's own
        // device, so it is safe to call from here regardless of whether the
        // game's own D3D9 device already exists yet.
        if (!ao::Install(&g_overlay)) {
            ao::log::Error("D3DHook::Install failed - the chat/status HUD "
                           "will not be visible this session, but nothing "
                           "else in the plugin is affected");
        }

        const std::string cfgPath = paths::GetPluginDirRelativePathA("AndreasOnline.cfg");
        const ao::NetworkConfig netCfg = ao::LoadNetworkConfig(cfgPath);
        ao::log::Info("network config: server=%s:%u name='%s' account='%s' "
                      "(create/edit AndreasOnline.cfg next to this .asi to change)",
                      netCfg.serverIp.c_str(), netCfg.serverPort, netCfg.playerName.c_str(),
                      netCfg.accountUser.empty() ? "(anonymous)" : netCfg.accountUser.c_str());
        g_network.Connect(netCfg.serverIp, netCfg.serverPort, netCfg.playerName,
                           netCfg.accountUser, netCfg.accountPassword);

        // 2026-12-22: remote players are moved once per FRAME on the game's
        // own thread (see RemotePeds.h), not every 50 ms from the poll thread.
        ao::MainThreadDispatch::SetFrameCallback([]() { g_remotePeds.FrameUpdate(); });
        if (ao::MainThreadDispatch::Install()) {
            ao::log::Info("main-thread dispatch installed (PeekMessageA import hook): remote "
                          "players are spawned and moved on the game's own thread, every frame");
            ao::log::Info("remote driver seat: %s, remote walking animation: %s",
                          ao::VerifyCarSeatFingerprints() ? "enabled" : "DISABLED (fingerprint mismatch)",
                          ao::VerifyWalkTaskFingerprints() ? "enabled" : "DISABLED (fingerprint mismatch)");
            ao::log::Info("build 2026-12-23: model streaming check: %s, world re-register: %s, "
                          "remote ped AI off: %s",
                          ao::VerifyModelLoadStateFingerprint() ? "enabled" : "DISABLED (fingerprint mismatch)",
                          ao::VerifyWorldFingerprints() ? "enabled" : "DISABLED (fingerprint mismatch)",
                          ao::VerifyDecisionMakerFingerprint() ? "enabled" : "DISABLED (fingerprint mismatch)");
        } else {
            ao::log::Error("main-thread dispatch NOT installed - falling back to suspending all "
                           "threads around spawns (less safe)");
        }

        HANDLE hThread = CreateThread(nullptr, 0, PollThreadProc, nullptr, 0, nullptr);
        if (!hThread) {
            ao::log::Error("CreateThread failed (%lu) - plugin disabled", GetLastError());
            return;
        }
        CloseHandle(hThread); // we don't need the handle; the thread runs detached

        ao::log::Info("polling thread started (%lu ms interval)", kPollIntervalMs);
    }
} g_client;

} // namespace
