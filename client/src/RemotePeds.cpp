#include "RemotePeds.h"

#include "ao/GameAddrs.h"
#include "CPed.h"
#include "CVehicle.h"
#include "Log.h"
#include "MainThreadGuard.h"
#include "MainThreadDispatch.h"

#include <cmath>
#include <cstddef>
#include <utility>
#include <windows.h>

namespace ao {
namespace {

constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

// Item 5 ("weapon/damage sync", 2026-11-27): minimum health/armour drop (in
// game units, same scale as CPed::m_fHealth/m_fArmour, i.e. 0-100 normally)
// Tick() treats as real damage rather than float-noise. A bare CPed's health
// does not drift on its own between writes, so this is a generous margin,
// not a tight tolerance.
constexpr float kDamageEpsilon = 0.5f;

// Shortest-path angular difference, wrapped into (-pi, pi]. Used so a
// heading interpolation that crosses the 0/2pi boundary (e.g. from 350
// degrees to 10 degrees) turns the short way (20 degrees) instead of the
// long way around (340 degrees).
float NormalizeAngleDelta(float delta) {
    while (delta > kPi)  delta -= kTwoPi;
    while (delta < -kPi) delta += kTwoPi;
    return delta;
}

unsigned long long NowMs() {
    return GetTickCount64();
}

// Raw calls through the verified RGL addresses, the same way FindPlayerPed_RGL
// in LocalPlayer.cpp calls through kAddr_FindPlayerPed_RGL - see GameAddrs.h
// for the full evidence chains and why these are safe to call this way
// without plugin-sdk's own (wrong-address-for-this-exe) wrappers. Both
// __cdecl, matching plugin-sdk's documented 1.0 US signatures exactly; only
// the addresses differ between builds.
using AddPedFn = CPed*(__cdecl*)(ePedType, unsigned int, const CVector&, bool);

// NOTE the CVector here is passed BY VALUE, not by reference - this matches
// CCarCtrl::CreateCarForScript's real 1.0 US signature (plugin-sdk
// CCarCtrl.h:49) and the decompiled RGL function, which takes modelid/x/y/z/
// flag as five separate stack slots rather than a pointer to a CVector.
using CreateCarForScriptFn = CVehicle*(__cdecl*)(int, CVector, unsigned char);

// CPlaceable::SetHeading - __thiscall(CPlaceable*, float). Declared against
// a void* "this" rather than CPed*/CVehicle* because neither of those
// classes' plugin-sdk headers actually expose CPlaceable as a visible base
// (the project doesn't pull in the full CEntity/CPhysical chain, just the
// narrow CPed/CVehicle slices it needs elsewhere) - calling through void*
// sidesteps needing that type at all. This is safe because CPlaceable sits
// at object offset 0 in both CPed and CVehicle (single, non-virtual
// inheritance the whole way down for both - see GameAddrs.h for the full
// chain), so a CPed* or CVehicle* is already a valid, unadjusted CPlaceable*
// "this" pointer.
using SetHeadingFn = void(__thiscall*)(void*, float);

void SetHeading_RGL(void* thisPtr, float heading) {
    if (!VerifySetHeadingFingerprint()) {
        return;
    }
    auto fn = reinterpret_cast<SetHeadingFn>(kAddr_SetHeading_RGL);
    fn(thisPtr, heading);
}

// Standard male civilian skin (plugin-sdk eModelID.h: MODEL_MALE01 = 7).
// Chosen specifically because it is a base-game model guaranteed to already
// be resident in memory from the moment the game starts, which sidesteps a
// second, separate unverified-address problem (CStreaming model-loading
// addresses for this build are not verified, so we deliberately never ask
// the game to stream in a model we aren't sure is loaded). Remote vehicles,
// by contrast, use whatever model the remote player is actually driving
// (state.vehicleModel) - that model is, by definition, already loaded on
// THEIR machine, and in practice the base vehicle set is loaded on every
// client, so no separate "is this model resident" problem exists for
// vehicles the way it would for an arbitrary ped skin.
constexpr unsigned int kRemotePedModel = 7; // MODEL_MALE01

// Item 3 ("real player models", 2026-11-27): rather than always using
// kRemotePedModel above, use the remote player's REAL model - but only for
// the two protagonist models that are, by construction, always resident on
// every connected client: MODEL_PLAYER (0, "CJ") and MODEL_CSPLAY (1, the
// alternate player-select skin used by a couple of early missions). Both
// are loaded from the moment the game boots because the local player's own
// ped always exists using one of them, on every machine, in every ordinary
// (unmodified) installation of this game - so a remote player's PC always
// having it loaded too is a safe assumption, unlike an arbitrary ped skin.
//
// This deliberately does NOT attempt general custom-skin sync. Doing that
// safely needs a model-loaded check equivalent to plugin-sdk's
// CStreaming::HasModelLoaded - which, per plugin-sdk's own source
// (CStreaming.cpp), isn't a real function call at all but a direct read of
// a global array, CStreaming::ms_aInfoForModel (1.0 US address 0x8E4CC0,
// an array of 26316 20-byte CStreamingInfo entries - see gta-reversed
// Streaming.h/StreamingInfo.h). Finding ITS real address for this RGL
// build needs a byte-pattern/immediate-constant search tool (to anchor on
// e.g. the 26316-entry array bound) that wasn't available this session, so
// it's left as a documented gap rather than guessed. Any pedModel value
// outside the two allowed here safely falls back to kRemotePedModel below
// instead of risking a crash from an unloaded model.
constexpr int kModelPlayerCJ    = 0; // MODEL_PLAYER
constexpr int kModelCutsceneCJ  = 1; // MODEL_CSPLAY

unsigned int ResolveRemotePedModel(int32_t requestedPedModel) {
    // 2026-12-11: WER crash report (gta_sa.exe+0x1E50EC, c0000005) is inside
    // CPed::SetModelIndex, reading the ped-stats table entry of the model.
    // Model 1 (CSPLAY) is not resident in a normal session, so its model info
    // has no valid stat type -> access violation, which the game's own
    // exception handling turns into a hard crash even inside our __try.
    // Only model 0 (CJ) is guaranteed to be loaded, so always use it.
    (void)requestedPedModel;
    return static_cast<unsigned int>(kModelPlayerCJ);
}

CPed* AddPed_RGL(ePedType pedType, unsigned int modelIndex, const CVector& pos, bool makeWander) {
    if (!VerifyAddPedFingerprint()) {
        // Game updated since this was verified, or this isn't the exe we
        // analysed - refuse to call into unknown code.
        return nullptr;
    }
    auto fn = reinterpret_cast<AddPedFn>(kAddr_AddPed_RGL);
    return fn(pedType, modelIndex, pos, makeWander);
}

CVehicle* CreateCarForScript_RGL(int modelId, const CVector& pos, unsigned char doMissionCleanup) {
    if (!VerifyCreateCarForScriptFingerprint()) {
        return nullptr;
    }
    auto fn = reinterpret_cast<CreateCarForScriptFn>(kAddr_CreateCarForScript_RGL);
    return fn(modelId, pos, doMissionCleanup);
}

// Crash fix (2026-11-27) follow-up, real MSVC build failure: error C2712
// ("Cannot use __try in functions that require object unwinding") - a
// __try/__except block cannot share a function with any C++ object that has
// a non-trivial destructor, such as AllThreadsSuspendGuard (MainThreadGuard.h).
// The mingw sync-check used elsewhere in this project does not enforce this
// MSVC-only rule, which is why it wasn't caught until a real CI/MSVC build.
// The two free functions below hold ONLY the __try/__except (no C++ objects
// of any kind - raw pointers/PODs only, so this is safe); SpawnPed()/
// SpawnVehicle() now construct AllThreadsSuspendGuard in their own scope and
// call one of
// these instead of wrapping the raw AddPed_RGL/CreateCarForScript_RGL call
// with an inline __try/__except themselves.
CPed* TryAddPed_RGL(ePedType pedType, unsigned int modelIndex, const CVector& pos, bool makeWander) {
    __try {
        return AddPed_RGL(pedType, modelIndex, pos, makeWander);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

CVehicle* TryCreateCarForScript_RGL(int modelId, const CVector& pos, unsigned char doMissionCleanup) {
    __try {
        return CreateCarForScript_RGL(modelId, pos, doMissionCleanup);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}


// ---------------------------------------------------------------------------
// 2026-12-11: INVISIBLE REMOTE VEHICLES - no-wait model check + substitute.
//
// Real-world finding (AndreasOnline.log from a 10-bot test): EVERY remote
// vehicle spawn logged "model N did not report loaded in time ... vehicle may
// be invisible" (83 of 83). The model request is made from the plugin's own
// polling thread and nothing guarantees the game ever streams the model in
// for that request, so the 2000 ms wait always expired, CreateCarForScript_RGL
// then took its documented "model not loaded" fallback branch (see
// GameAddrs.h) and returned a vehicle with no render data - an invisible car.
// The same 2 s wait also froze network polling once per spawned vehicle.
//
// Fix: HasModelLoaded_RGL is the very check CreateCarForScript_RGL itself uses
// to choose between the real path and the invisible fallback, so it is the
// authoritative answer to "will this model be visible?". We now
//   1. ask the game to stream the wanted model in (fire-and-forget, so that
//      a later spawn of the same model can use it),
//   2. wait only briefly (kModelWaitMs),
//   3. if it is still not resident, spawn the nearest-id ORDINARY CAR that IS
//      resident instead (a visible car of another model beats an invisible one).
// If nothing suitable is resident we fall back to the old behaviour.
// Helpers hold only raw POD data + __try, so they are MSVC C2712-safe.
// ---------------------------------------------------------------------------
bool IsVehicleModelLoadedNow(int modelId) {
    if (!VerifyHasModelLoadedFingerprint()) return false;
    using HasModelLoadedFn = unsigned char(__cdecl*)(int);
    auto fn = reinterpret_cast<HasModelLoadedFn>(kAddr_HasModelLoaded_RGL);
    __try {
        return fn(modelId) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RequestModelNoWait(int modelId) {
    if (!VerifyRequestModelFingerprint()) return;
    using RequestModelFn = void(__cdecl*)(int, int);
    auto fn = reinterpret_cast<RequestModelFn>(kAddr_RequestModel_RGL);
    __try {
        fn(modelId, kStreamingGameRequired);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Ordinary four-wheeled road vehicles only: no boats, aircraft, trains,
// trailers, bikes, RC toys or the Rhino - those would look wrong as a
// stand-in for a car.
bool IsSafeSubstituteVehicle(int m) {
    static const int kExcluded[] = {
        // boats
        430, 446, 452, 453, 454, 472, 473, 484, 493, 595,
        // aircraft
        417, 425, 447, 460, 469, 476, 487, 488, 497, 511, 512, 513, 519, 520,
        548, 553, 563, 577, 592, 593,
        // trains, trailers
        449, 450, 435, 569, 570, 584, 590, 591, 606, 607, 608, 610, 611, 537, 538,
        // bikes
        448, 461, 462, 463, 468, 471, 521, 522, 523, 581, 586,
        // RC toys / tank
        441, 464, 465, 501, 564, 594, 432,
    };
    if (m < 400 || m > 611) return false;
    for (int e : kExcluded) {
        if (e == m) return false;
    }
    return true;
}

// Returns the model to actually spawn. *substituted is true when it differs
// from `wanted` because `wanted` was not resident.
int ChooseRenderableVehicleModel(int wanted, bool* substituted, unsigned waitMs) {
    *substituted = false;
    if (IsVehicleModelLoadedNow(wanted)) return wanted;

    RequestModelNoWait(wanted);
    for (unsigned waited = 0; waited < waitMs; waited += 5) {
        Sleep(5);
        if (IsVehicleModelLoadedNow(wanted)) return wanted;
    }

    for (int d = 1; d <= 211; ++d) {
        const int lo = wanted - d;
        const int hi = wanted + d;
        if (IsSafeSubstituteVehicle(lo) && IsVehicleModelLoadedNow(lo)) {
            *substituted = true;
            return lo;
        }
        if (IsSafeSubstituteVehicle(hi) && IsVehicleModelLoadedNow(hi)) {
            *substituted = true;
            return hi;
        }
    }
    return wanted; // nothing resident that we trust - old behaviour
}


// ---------------------------------------------------------------------------
// 2026-12-11: stability + scalability.
//
//  * Spawns run on the game's own main thread (MainThreadDispatch.h) instead of
//    "suspend every other thread" - the latter could freeze/corrupt the game
//    when several players joined at once (observed crash while the 3rd ped of
//    a 10-bot test was being created).
//  * At most kMaxMaterialized peds/vehicles exist at once and only players
//    within kStreamInRadius of the local player get one, so 1000 connected
//    players cost 1000 small records, not 1000 game entities. Spawns are
//    rate-limited (kMinSpawnGapMs).
//  * Vehicles cannot be deleted (no verified address), so they are recycled:
//    a vehicle nobody drives any more is parked far away and reused. The old
//    code left every vehicle behind on the road; other remote vehicles, which
//    are teleported along their path, then rammed them and exploded.
//  * Every remote vehicle gets its velocity zeroed and health reset each tick
//    (it is moved by teleporting, so physics must not accumulate speed/damage).
// ---------------------------------------------------------------------------
constexpr int   kMaxMaterialized  = 40;
constexpr int   kMaxVehicles      = 24;
constexpr float kStreamInRadius   = 200.0f;
constexpr float kStreamOutRadius  = 260.0f;
constexpr unsigned long long kMinSpawnGapMs    = 200;
constexpr unsigned long long kRebalanceEveryMs = 500;
constexpr DWORD kMainThreadTimeoutMs = 1500;
constexpr float kParkedAltitude = 900.0f;
constexpr unsigned long long kSpawnGraceMs = 4000; // wait after the local player first exists

// CPhysical::m_vecMoveSpeed / m_vecTurnSpeed and CVehicle::m_fHealth, offsets
// verified against plugin-sdk (VALIDATE_OFFSET in CPhysical.h / CVehicle.h).
constexpr std::ptrdiff_t kOffMoveSpeed     = 0x44;
constexpr std::ptrdiff_t kOffTurnSpeed     = 0x50;
constexpr std::ptrdiff_t kOffVehicleHealth = 0x4C0;

bool KeepVehicleCalm(CVehicle* v) {
    if (!v) return false;
    __try {
        char* base = reinterpret_cast<char*>(v);
        float* mv = reinterpret_cast<float*>(base + kOffMoveSpeed);
        float* tv = reinterpret_cast<float*>(base + kOffTurnSpeed);
        mv[0] = mv[1] = mv[2] = 0.0f;
        tv[0] = tv[1] = tv[2] = 0.0f;
        *reinterpret_cast<float*>(base + kOffVehicleHealth) = 1000.0f;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PlaceParkedVehicle(CVehicle* v, float x, float y) {
    if (!v) return false;
    __try {
        v->GetPosition() = CVector(x, y, kParkedAltitude);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return KeepVehicleCalm(v);
}

struct PedJob {
    unsigned model;
    float x, y, z;
    CPed* result;
};

void PedJobFn(void* p) {
    PedJob* j = static_cast<PedJob*>(p);
    j->result = TryAddPed_RGL(PED_TYPE_CIVMALE, j->model, CVector(j->x, j->y, j->z), /*makeWander=*/false);
}

struct VehicleJob {
    int wanted;
    float x, y, z;
    unsigned waitMs;
    int model;
    bool substituted;
    CVehicle* result;
};

void VehicleJobFn(void* p) {
    VehicleJob* j = static_cast<VehicleJob*>(p);
    j->model = ChooseRenderableVehicleModel(j->wanted, &j->substituted, j->waitMs);
    j->result = TryCreateCarForScript_RGL(j->model, CVector(j->x, j->y, j->z), /*doMissionCleanup=*/0);
}

} // namespace

void RemotePedManager::ResetInterpolation(RemoteAvatar& avatar, float x, float y, float z, float heading, unsigned long long nowMs) {
    // "from" == "to" and a zero-length window means Tick()'s very next call
    // just renders (x, y, z, heading) exactly - no stale old position to
    // blend away from right after a fresh spawn or a ped/vehicle switch.
    avatar.fromX = avatar.toX = x;
    avatar.fromY = avatar.toY = y;
    avatar.fromZ = avatar.toZ = z;
    avatar.fromHeading = avatar.toHeading = heading;
    avatar.fromTimeMs = avatar.toTimeMs = nowMs;
}

CPed* RemotePedManager::SpawnPed(const proto::PlayerState& state) {
    CPed* ped = nullptr;

    // See RemotePeds.h for the full risk disclosure, and MainThreadGuard.h
    // for the crash-fix design/revision history: AllThreadsSuspendGuard
    // suspends every OTHER thread in the process for just this one call, so
    // there is provably nothing else touching the pool while we insert into
    // it - this is what actually closes the race a real, confirmed crash
    // exposed (see MainThreadGuard.h; a first attempt that suspended only
    // one assumed "main" thread did not actually fix it in real testing).
    // The __try/__except itself lives inside TryAddPed_RGL (see above)
    // rather than here, because a __try/__except cannot share a function
    // with a C++ object that has a destructor, like this guard (MSVC error
    // C2712 - a real build failure this caused the first time this was
    // compiled with real MSVC, not just mingw).
    {
        PedJob job{ResolveRemotePedModel(state.pedModel), state.x, state.y, state.z, nullptr};
        if (MainThreadDispatch::Active()) {
            // Runs between two frames on the game's own thread. On timeout the
            // job is guaranteed not to run later; the next packet just retries.
            if (!MainThreadDispatch::RunBlocking(PedJobFn, &job, kMainThreadTimeoutMs)) {
                return nullptr;
            }
        } else {
            // Hook not available: old behaviour (suspend every other thread).
            AllThreadsSuspendGuard suspendGuard;
            PedJobFn(&job);
        }
        ped = job.result;
    }

    if (!ped) {
        log::Error("RemotePedManager: AddPed returned null (or crashed and "
                   "was caught) for player %u - fingerprint mismatch, out of "
                   "pool slots, or the race this project's thread-suspend "
                   "guard is meant to close still occurred", state.playerId);
        return nullptr;
    }

    log::Info("RemotePedManager: spawned ped for player %u at %.3f %.3f %.3f",
              state.playerId, state.x, state.y, state.z);
    return ped;
}

CVehicle* RemotePedManager::SpawnVehicle(const proto::PlayerState& state) {
    CVehicle* veh = nullptr;

    // 2026-11-27, real-world finding: unlike SpawnPed above, this call does
    // NOT wrap AllThreadsSuspendGuard around CreateCarForScript_RGL anymore.
    // A real in-game test (FakePlayer's automatic test cycle, phase 3 "IN
    // VEHICLE") reproduced a hang - the whole game froze and then had to be
    // force-closed - every time this phase ran with the guard in place,
    // right at vehicle creation. That matches a classic deadlock, not the
    // original race: CreateCarForScript almost certainly needs to pump
    // CStreaming (the game's background model/collision loader thread) to
    // finish bringing the vehicle's resources in, and AllThreadsSuspendGuard
    // had suspended that very thread for the whole duration of this call -
    // so the call waits forever for a thread that can never run again until
    // this function returns, which it can't do until that thread runs. This
    // is a guaranteed deadlock for any vehicle that needs streaming, not the
    // rare "mid-allocation" hang disclosed for peds in MainThreadGuard.h.
    //
    // Also worth noting: the ORIGINAL 100%-reproducible crash this project
    // fixed was only ever confirmed for ped spawn (AddPed_RGL) via real
    // testing - vehicle spawn was never actually shown to have the same
    // race in the first place. Suspending all threads here was added
    // symmetrically "to be safe," but that assumption turned out to make
    // things strictly worse for vehicles. So for now: SpawnVehicle keeps
    // the __try/__except (TryCreateCarForScript_RGL, below) - which still
    // turns a genuine access-violation crash into a caught nullptr, with no
    // thread-suspension cost at all - but does NOT suspend any other
    // threads around the call.
    //
    // This does leave the original race (if it even exists here) formally
    // unaddressed for vehicles. If real testing ever shows vehicle spawn
    // crashing (not hanging) the same way ped spawn once did, that would
    // need a narrower fix scoped to just the pool-insert step inside
    // CreateCarForScript - not a blanket suspend-every-thread around the
    // whole call, since that call can block on streaming.
    // Fix (2026-11-28): request + wait for the model BEFORE creating the
    // vehicle - see GameAddrs.h's "THE INVISIBLE VEHICLE/WEAPON FIX" comment
    // for the full root-cause writeup. Without this, CreateCarForScript_RGL
    // silently takes its own internal "model not loaded" fallback branch and
    // still returns a non-null vehicle pointer - the old symptom was never a
    // crash or an error, just an invisible vehicle. A timeout here is not
    // treated as fatal: we still attempt creation (same as before this fix),
    // just with an error logged so a real streaming failure is visible
    // instead of silently producing another invisible vehicle.
    // Recycle a parked vehicle first; never create more than kMaxVehicles
    // (they cannot be deleted again).
    veh = AcquireParkedVehicle(state.vehicleModel);
    if (veh) {
        log::Info("RemotePedManager: reusing a parked vehicle for player %u (model %d)",
                  state.playerId, state.vehicleModel);
        return veh;
    }
    if (m_createdVehicles >= kMaxVehicles) {
        return nullptr; // budget used up; the avatar stays hidden until one is parked
    }

    VehicleJob vjob{state.vehicleModel, state.x, state.y, state.z, 0u, state.vehicleModel, false, nullptr};
    if (MainThreadDispatch::Active()) {
        // On the game thread we must not sleep (it would stall streaming);
        // we just use whatever is resident right now.
        vjob.waitMs = 0;
        if (!MainThreadDispatch::RunBlocking(VehicleJobFn, &vjob, kMainThreadTimeoutMs)) {
            return nullptr;
        }
    } else {
        vjob.waitMs = 150;
        VehicleJobFn(&vjob);
    }
    veh = vjob.result;
    const int spawnModel = vjob.model;
    const bool substituted = vjob.substituted;
    if (substituted) {
        log::Info("RemotePedManager: model %d is not resident - spawning loaded "
                  "model %d for player %u instead so the vehicle is visible",
                  state.vehicleModel, spawnModel, state.playerId);
    } else if (!IsVehicleModelLoadedNow(spawnModel)) {
        log::Error("RemotePedManager: model %d not resident and no loaded "
                   "substitute found for player %u - vehicle may be invisible",
                   state.vehicleModel, state.playerId);
    }

    if (!veh) {
        log::Error("RemotePedManager: CreateCarForScript returned null (or "
                   "crashed and was caught) for player %u - fingerprint "
                   "mismatch, invalid model %d, or the game itself refused",
                   state.playerId, state.vehicleModel);
        return nullptr;
    }

    ++m_createdVehicles;
    log::Info("RemotePedManager: spawned vehicle (model %d) for player %u at %.3f %.3f %.3f",
              spawnModel, state.playerId, state.x, state.y, state.z);
    return veh;
}

bool RemotePedManager::SpawnStandaloneVehicle(int32_t modelId, float x, float y, float z) {
    // 2026-11-27, found during the first real in-game test of the store:
    // several vehicle purchases made back-to-back (while standing still)
    // all spawned at the exact same point and piled on top of each other -
    // easy to mistake for "nothing happened" since they're indistinguishable
    // at a glance and the game's own collision response can shove them off
    // in unpredictable directions. Spreading repeated calls around a small
    // circle keeps each one visible and separable. This is purely cosmetic
    // spacing, not game-state - resets to the same sequence each time the
    // plugin (re)loads, which is fine for what it's for.
    static int s_spawnIndex = 0;
    const int index = s_spawnIndex++;
    constexpr float kSpawnRadius = 4.0f;
    const float angle = static_cast<float>(index) * 2.39996323f; // golden-angle spacing
    const float offsetX = kSpawnRadius * std::cos(angle);
    const float offsetY = kSpawnRadius * std::sin(angle);

    // Fix (2026-11-28): same request+wait as SpawnVehicle() above - see
    // GameAddrs.h's "THE INVISIBLE VEHICLE/WEAPON FIX" comment. This is the
    // path a store/shop purchase actually goes through, i.e. this is the fix
    // for the originally-reported "buy a car, it's invisible" bug.
    //
    // Fix (2026-11-29): raised the wait from the default 2000ms to 15000ms,
    // specifically for this standalone/purchase path. Real-world finding
    // testing the custom "Ferrari FXX-K Evo" vehicle mod (replacing model
    // 503, "Hotring Racer B" - see docs/MEMORY.md item 9 and its "Update
    // (2026-11-29)" follow-ups): the model consistently failed to report
    // loaded within the old 2000ms window and the vehicle never spawned at
    // all, even after the replacement TXD was shrunk ~16x (10MB -> ~610KB)
    // and an unusual embedded "Collision Model" clump extension was removed
    // from the DFF - neither change made any difference, which rules out
    // both texture size and that extension as the cause. The one variable
    // that was NOT (and, without proper mesh-decimation tooling, could not
    // safely be) reduced is the replacement DFF's geometry complexity: its
    // two Geometry structs are roughly 118KB and 514KB vs. a vanilla
    // Hotring Racer B whose ENTIRE file (frames+geometry+materials+
    // collision combined) was only ~224KB - i.e. a detailed, "mobile game"-
    // sourced mesh is doing meaningfully more real work (vertex/index
    // buffer creation on the main thread) to finish streaming in than any
    // vanilla SA vehicle. 15000ms is a generous, safe upper bound for that
    // one-time load (it only affects the few hundred milliseconds right
    // after a purchase, never a per-frame cost); it does not change
    // SpawnVehicle()'s default above, since that path hasn't shown this
    // problem for ordinary (vanilla-sized) vehicles other players are
    // driving.
    if (!RequestAndWaitForModel(modelId, 15000)) {
        log::Error("RemotePedManager: model %d did not report loaded in time "
                   "before standalone vehicle creation - continuing anyway, "
                   "vehicle may be invisible", modelId);
    }

    // 2026-11-29 diagnostic (temporary): Ghidra decompile of CreateCarForScript_RGL
    // (0x00432000) shows its FIRST instruction is its own fresh call to
    // HasModelLoaded_RGL(modelId) - it does NOT trust/reuse the result from
    // RequestAndWaitForModel() above. If that fresh check is false, it takes a
    // different internal branch (through a heavily obfuscated/virtualized helper)
    // that never allocates the 0x7e8-byte vehicle object - i.e. it can return
    // null for a reason that has nothing to do with the DFF/TXD content itself,
    // simply because the model slot still isn't "loaded" from the engine's point
    // of view at this exact moment. Logging the fresh value here tells us, for
    // the very next failing test, whether our custom model is really loaded by
    // this point or not - which narrows the whole investigation to either
    // "streaming/loading never completes for our content" (if false) or "it IS
    // loaded and CreateCarForScript_RGL still fails on loaded content" (if true).
    {
        using HasModelLoadedFn = unsigned char(__cdecl*)(int);
        auto hasLoadedFn = reinterpret_cast<HasModelLoadedFn>(kAddr_HasModelLoaded_RGL);
        unsigned char freshLoaded = 0;
        __try {
            freshLoaded = hasLoadedFn(modelId);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            freshLoaded = 0xFF; // sentinel: the check itself crashed
        }
        log::Info("RemotePedManager: [DIAG] fresh HasModelLoaded_RGL(%d) = %d "
                   "right before CreateCarForScript_RGL call", modelId, (int)freshLoaded);
    }

    CVehicle* veh = TryCreateCarForScript_RGL(modelId, CVector(x + offsetX, y + offsetY, z),
                                               /*doMissionCleanup=*/0);
    if (!veh) {
        log::Error("RemotePedManager: SpawnStandaloneVehicle failed (model %d at "
                   "%.3f %.3f %.3f) - fingerprint mismatch, invalid model, or the "
                   "game itself refused",
                   modelId, x, y, z);
        return false;
    }
    log::Info("RemotePedManager: spawned standalone vehicle (model %d) at %.3f %.3f %.3f",
              modelId, x + offsetX, y + offsetY, z);
    return true;
}

void RemotePedManager::RetirePed(CPed* ped) {
    if (!ped) return;
    __try {
        ped->m_fHealth = 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Already gone one way or another - nothing more to do.
    }
}

// 2026-11-27, user feedback after the FakePlayer auto-test cycle: switching
// a remote player's representation from an on-foot ped to a vehicle used
// RetirePed() (health = 0) and looked, every single time, exactly like the
// ped dying - ragdoll/death animation - right before the car appeared
// ("می‌چرخه می‌میره" - "it circles, it dies"). That is a fair complaint:
// entering a car is not the same event as a player disconnecting, so it
// should not look like one.
//
// HideOldPed() does the SAME two field writes RetirePed()/Tick() already do
// elsewhere in this file (CPed::GetPosition() and CPed::m_fHealth - no new
// game address of any kind), just combined and reordered: move the ped deep
// underground FIRST, then kill it. By the time the health write triggers
// the game's own death/ragdoll animation, the ped is already invisible
// underground, so nothing is seen to die - but the game's own per-frame
// corpse-cleanup logic still eventually reclaims the pool slot, exactly as
// it would have under plain RetirePed(). This is strictly an improvement
// over RetirePed() for this one case (switching to a vehicle); RetirePed()
// itself is unchanged and still used as-is for an actual disconnect
// (MarkDisconnected), where showing the avatar going down IS a reasonable
// way to represent "this player just left".
void RemotePedManager::HideOldPed(CPed* ped) {
    if (!ped) return;
    __try {
        CVector& pos = ped->GetPosition();
        pos.z -= 1000.0f;
        ped->m_fHealth = 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Already gone one way or another - nothing more to do.
    }
}

void RemotePedManager::OnNetworkUpdate(const proto::PlayerState& state) {
    RemoteAvatar& avatar = m_avatars[state.playerId]; // default-constructed on first sight
    const bool wantsVehicle = state.vehicleModel >= 0;
    const unsigned long long now = NowMs();

    if (!avatar.ped && !avatar.vehicle) {
        // Not (yet) a game entity: keep only where they are (cheap), and
        // create one only if they are close enough and the budget allows.
        ResetInterpolation(avatar, state.x, state.y, state.z, state.headingRad, now);
        if (!ShouldMaterialize(state, now)) return;
    }

    if (wantsVehicle) {
        // Switched (or newly joined) into a vehicle: hide any on-foot ped
        // first so we never show both at once. Uses HideOldPed() (teleport
        // underground, then kill), not RetirePed() - see HideOldPed's own
        // comment above for why: RetirePed() alone made every vehicle entry
        // look like the ped dying in place.
        if (avatar.ped) {
            HideOldPed(avatar.ped);
            avatar.ped = nullptr;
        }

        // Spawn a new vehicle if we don't have one yet, or if the player
        // switched to a different vehicle model (e.g. got into a different
        // car) - we have no "change model in place" address, so a model
        // change means a fresh spawn; the old vehicle is left parked, same
        // as the on-foot transition described in RemotePeds.h.
        if (!avatar.vehicle || avatar.vehicleModel != state.vehicleModel) {
            if (avatar.vehicle) {
                ParkVehicle(avatar.vehicle, avatar.vehicleModel);
                avatar.vehicle = nullptr;
            }
            avatar.vehicle = SpawnVehicle(state);
            avatar.vehicleModel = state.vehicleModel;
            ResetInterpolation(avatar, state.x, state.y, state.z, state.headingRad, now);
            return;
        }

        // Already have the right vehicle - record this as the next
        // interpolation target; Tick() blends towards it over time instead
        // of snapping straight there (see the movement-smoothing note in
        // RemotePeds.h). No heading write is attempted for vehicles, same
        // as before this change - there is no known vehicle-equivalent of
        // CPed::m_fHeadingCurrent to even try.
        avatar.fromX = avatar.toX; avatar.fromY = avatar.toY; avatar.fromZ = avatar.toZ;
        avatar.fromHeading = avatar.toHeading;
        avatar.fromTimeMs = avatar.toTimeMs;
        avatar.toX = state.x; avatar.toY = state.y; avatar.toZ = state.z;
        avatar.toHeading = state.headingRad;
        avatar.toTimeMs = now;
        return;
    }

    // On foot.
    if (avatar.vehicle) {
        // Switched out of the vehicle: recycle it (parked out of sight, reused
        // later) and fall through to spawn a fresh ped below.
        ParkVehicle(avatar.vehicle, avatar.vehicleModel);
        avatar.vehicle = nullptr;
        avatar.vehicleModel = -1;
    }

    if (!avatar.ped) {
        avatar.ped = SpawnPed(state);
        ResetInterpolation(avatar, state.x, state.y, state.z, state.headingRad, now);

        if (avatar.ped) {
            // Apply the sender's real health/armour immediately rather than
            // leaving the freshly-spawned ped at whatever default the game
            // itself gives a new CPed (observed ~100/0) until the *next*
            // PlayerState arrives. This also gives item 5's damage-drop
            // baseline (lastKnownHealth/Armour) a correct starting value
            // from the very first Tick(), instead of possibly misreading
            // "spawned at 100, sender says 60" as 40 points of locally-
            // caused damage that never actually happened.
            __try {
                avatar.ped->m_fHealth = state.health;
                avatar.ped->m_fArmour = state.armour;
                avatar.lastKnownHealth = state.health;
                avatar.lastKnownArmour = state.armour;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                log::Error("RemotePedManager: stale ped pointer for player %u right after spawn - will respawn", state.playerId);
                avatar.ped = nullptr;
            }
        }
        return;
    }

    // Already spawned: record this as the next interpolation target (see
    // above) and apply health/armour immediately - those are not jittery in
    // the same way continuous movement is, so there is no need to smooth
    // them, just write them straight through as before.
    avatar.fromX = avatar.toX; avatar.fromY = avatar.toY; avatar.fromZ = avatar.toZ;
    avatar.fromHeading = avatar.toHeading;
    avatar.fromTimeMs = avatar.toTimeMs;
    avatar.toX = state.x; avatar.toY = state.y; avatar.toZ = state.z;
    avatar.toHeading = state.headingRad;
    avatar.toTimeMs = now;

    __try {
        avatar.ped->m_fHealth = state.health;
        avatar.ped->m_fArmour = state.armour;
        // This is the authoritative truth from the real owning client - reset
        // item 5's drop-detection baseline to match exactly, so nothing about
        // this write itself (nor any drift Tick() hasn't reported yet) gets
        // misread as a fresh drop on the next Tick().
        avatar.lastKnownHealth = state.health;
        avatar.lastKnownArmour = state.armour;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // The ped pointer we cached may have been freed/recycled by the game
        // itself (e.g. it died some other way, or the pool slot was reused).
        // Forget it so the next PlayerState spawns a fresh one instead of
        // repeatedly faulting on a dangling pointer.
        log::Error("RemotePedManager: stale ped pointer for player %u - will respawn", state.playerId);
        avatar.ped = nullptr;
    }
}

void RemotePedManager::Tick() {
    const unsigned long long now = NowMs();

    Rebalance(now);
    MaintainParkedVehicles();

    for (auto it = m_avatars.begin(); it != m_avatars.end(); ++it) {
        RemoteAvatar& avatar = it->second;
        if (!avatar.ped && !avatar.vehicle) continue;

        // Blend factor across [fromTimeMs, toTimeMs]. duration == 0 (right
        // after a fresh spawn/switch, see ResetInterpolation) means t stays
        // at its default 1.0 - render the target exactly, nothing to blend
        // from yet.
        float t = 1.0f;
        if (avatar.toTimeMs > avatar.fromTimeMs) {
            const unsigned long long duration = avatar.toTimeMs - avatar.fromTimeMs;
            const unsigned long long elapsed = (now > avatar.fromTimeMs) ? (now - avatar.fromTimeMs) : 0;
            t = static_cast<float>(elapsed) / static_cast<float>(duration);
            // Allow a little overshoot (mild extrapolation) when the next
            // network update is running late, so motion doesn't visibly
            // freeze the instant one packet is overdue; clamp hard past
            // that so a real stall (lag spike, disconnect-in-progress)
            // doesn't fling the avatar off into the distance.
            if (t < 0.0f) t = 0.0f;
            if (t > 1.5f) t = 1.5f;
        }

        const float x = avatar.fromX + (avatar.toX - avatar.fromX) * t;
        const float y = avatar.fromY + (avatar.toY - avatar.fromY) * t;
        const float z = avatar.fromZ + (avatar.toZ - avatar.fromZ) * t;
        const float headingDelta = NormalizeAngleDelta(avatar.toHeading - avatar.fromHeading);
        const float heading = avatar.fromHeading + headingDelta * t;

        if (avatar.vehicle) {
            __try {
                avatar.vehicle->GetPosition() = CVector(x, y, z);
                // CPlaceable::SetHeading rewrites the rotation matrix itself
                // (via CMatrix::SetRotateZOnly) - unlike the old
                // ped-only m_fHeadingCurrent write, this is what the game
                // actually renders, and it works for a vehicle for the same
                // reason it works for a ped: CPlaceable sits at object
                // offset 0 in both (see GameAddrs.h). This removes the
                // "vehicle may not visually point the right way" limitation
                // noted in RGL_COMPAT_NOTES.md.
                SetHeading_RGL(avatar.vehicle, heading);
                if (!KeepVehicleCalm(avatar.vehicle)) {
                    log::Error("RemotePedManager: stale vehicle pointer for player %u during Tick - will respawn", it->first);
                    avatar.vehicle = nullptr;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                log::Error("RemotePedManager: stale vehicle pointer for player %u during Tick - will respawn", it->first);
                avatar.vehicle = nullptr;
            }
        } else if (avatar.ped) {
            __try {
                avatar.ped->GetPosition() = CVector(x, y, z);
                // Real rotation (see above), not just the inert
                // m_fHeadingCurrent field - this removes the "ped may not
                // visually face the right direction yet" limitation noted
                // in RGL_COMPAT_NOTES.md. m_fHeadingCurrent is also still
                // kept in sync so the game's own AI heading-blend logic
                // (which reads it elsewhere) doesn't fight the next
                // SetHeading call by trying to blend away from a stale
                // value.
                SetHeading_RGL(avatar.ped, heading);
                avatar.ped->m_fHeadingCurrent = heading;

                // Item 5 ("weapon/damage sync", 2026-11-27) - see the class
                // comment in RemotePeds.h for the full design. This reads the
                // exact same m_fHealth/m_fArmour fields already written just
                // above/in OnNetworkUpdate, so it adds no new game-memory
                // access of any kind, only a comparison against our own last
                // recorded baseline.
                const float currentHealth = avatar.ped->m_fHealth;
                const float currentArmour = avatar.ped->m_fArmour;
                const float healthDrop = avatar.lastKnownHealth - currentHealth;
                const float armourDrop = avatar.lastKnownArmour - currentArmour;
                if ((healthDrop > kDamageEpsilon || armourDrop > kDamageEpsilon) && m_damageDetectedCallback) {
                    m_damageDetectedCallback(it->first,
                                              healthDrop > 0.0f ? healthDrop : 0.0f,
                                              armourDrop > 0.0f ? armourDrop : 0.0f);
                }
                // Always re-baseline to what we just observed - whether or
                // not a callback is wired up, and whether the change was a
                // drop (damage, now reported above) or a rise (e.g. a
                // pickup/script effect on their machine, which this
                // deliberately does not sync - see the class comment).
                avatar.lastKnownHealth = currentHealth;
                avatar.lastKnownArmour = currentArmour;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                log::Error("RemotePedManager: stale ped pointer for player %u during Tick - will respawn", it->first);
                avatar.ped = nullptr;
            }
        }
    }
}

void RemotePedManager::SetLocalPosition(float x, float y, bool valid) {
    m_localX = x;
    m_localY = y;
    m_haveLocal = valid;
    // The game's pools/streaming are only trustworthy once the local player
    // exists in the world. Remember when that first became true.
    if (valid && m_firstValidMs == 0) m_firstValidMs = NowMs();
    if (!valid) m_firstValidMs = 0; // loading screen / new game: pause spawning again
}

bool RemotePedManager::ShouldMaterialize(const proto::PlayerState& s, unsigned long long now) {
    // Never touch the game's pools while it is still loading (this is what
    // crashed instantly at start-up when the bots were already online).
    if (!m_haveLocal || m_firstValidMs == 0 || now - m_firstValidMs < kSpawnGraceMs) return false;
    if (m_haveLocal) {
        const float dx = s.x - m_localX;
        const float dy = s.y - m_localY;
        if (dx * dx + dy * dy > kStreamInRadius * kStreamInRadius) return false;
    }
    if (now - m_lastSpawnMs < kMinSpawnGapMs) return false;

    int alive = 0;
    for (const auto& kv : m_avatars) {
        if (kv.second.ped || kv.second.vehicle) ++alive;
    }
    if (alive >= kMaxMaterialized) return false;

    m_lastSpawnMs = now;
    return true;
}

void RemotePedManager::ParkVehicle(CVehicle* v, int model) {
    if (!v) return;
    if (m_freeVehicles.size() >= static_cast<size_t>(kMaxVehicles)) return;
    ParkedVehicle p;
    p.vehicle = v;
    p.model = model;
    m_freeVehicles.push_back(p);
}

CVehicle* RemotePedManager::AcquireParkedVehicle(int model) {
    if (m_freeVehicles.empty()) return nullptr;
    size_t pick = m_freeVehicles.size() - 1; // default: most recently parked
    for (size_t i = 0; i < m_freeVehicles.size(); ++i) {
        if (m_freeVehicles[i].model == model) { pick = i; break; }
    }
    CVehicle* v = m_freeVehicles[pick].vehicle;
    m_freeVehicles.erase(m_freeVehicles.begin() + static_cast<std::ptrdiff_t>(pick));
    return v;
}

void RemotePedManager::MaintainParkedVehicles() {
    for (size_t i = 0; i < m_freeVehicles.size();) {
        if (PlaceParkedVehicle(m_freeVehicles[i].vehicle, m_localX, m_localY)) {
            ++i;
        } else {
            m_freeVehicles.erase(m_freeVehicles.begin() + static_cast<std::ptrdiff_t>(i)); // stale pointer
        }
    }
}

void RemotePedManager::Rebalance(unsigned long long now) {
    if (!m_haveLocal) return;
    if (now - m_lastRebalanceMs < kRebalanceEveryMs) return;
    m_lastRebalanceMs = now;

    const float out2 = kStreamOutRadius * kStreamOutRadius;
    for (auto& kv : m_avatars) {
        RemoteAvatar& a = kv.second;
        if (!a.ped && !a.vehicle) continue;
        const float dx = a.toX - m_localX;
        const float dy = a.toY - m_localY;
        if (dx * dx + dy * dy <= out2) continue;
        // Out of range: free the game entity, keep only the record.
        if (a.ped) {
            HideOldPed(a.ped);
            a.ped = nullptr;
        }
        if (a.vehicle) {
            ParkVehicle(a.vehicle, a.vehicleModel);
            a.vehicle = nullptr;
            a.vehicleModel = -1;
        }
    }
}

void RemotePedManager::SetDamageDetectedCallback(std::function<void(uint32_t, float, float)> cb) {
    m_damageDetectedCallback = std::move(cb);
}

void RemotePedManager::MarkDisconnected(uint32_t playerId) {
    auto it = m_avatars.find(playerId);
    if (it == m_avatars.end()) return;

    if (it->second.ped) {
        RetirePed(it->second.ped);
        log::Info("RemotePedManager: player %u disconnected, ped left to the game's own death/cleanup logic", playerId);
    } else if (it->second.vehicle) {
        ParkVehicle(it->second.vehicle, it->second.vehicleModel);
        log::Info("RemotePedManager: player %u disconnected while driving - vehicle recycled", playerId);
    }

    m_avatars.erase(it);
}

} // namespace ao
