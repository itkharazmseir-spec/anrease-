#include "RemotePeds.h"

#include "ao/GameAddrs.h"
#include "CPed.h"
#include "CVehicle.h"
#include "Log.h"
#include "MainThreadGuard.h"
#include "MainThreadDispatch.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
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
// 2026-12-23: the old version of this called kAddr_HasModelLoaded_RGL, which
// turned out to be CModelInfo::IsBoatModel (see GameAddrs.h) - it answered
// "no" for every car, so cars were created unstreamed (invisible).
bool IsVehicleModelLoadedNow(int modelId) {
    return IsModelLoaded_RGL(modelId);
}

void RequestModelNoWait(int modelId) {
    RequestModel_RGL(modelId);
}

// Aircraft (planes, helicopters, RC air) and trains: always placed directly.
bool IsKinematicOnlyModel(int m) {
    static const int kModels[] = {
        417, 425, 447, 460, 469, 476, 487, 488, 497, 511, 512, 513, 519, 520,
        548, 553, 563, 577, 592, 593, 464, 465, 501,
        449, 537, 538, 569, 570, 590,
    };
    for (int k : kModels) {
        if (k == m) return true;
    }
    return false;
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
// 2026-12-23: was 900 - that is exactly where the game's interiors are
// (the log shows the local player inside one at z = 899.9), so spare cars
// were parked INSIDE the interior the player was standing in.
constexpr float kParkedAltitude = 2500.0f;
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

bool HardPlaceVehicle(CVehicle* v, float x, float y, float z, float heading,
                      float vx, float vy, float vz, int area, bool makeStatic);

// 2026-12-23: parking now goes through CWorld::Remove/Add (HardPlaceVehicle).
// A plain matrix write left a car that the physics engine had put to sleep
// drawn - and solid - where it was last parked on the road.
bool PlaceParkedVehicle(CVehicle* v, float x, float y) {
    if (!v) return false;
    if (!HardPlaceVehicle(v, x, y, kParkedAltitude, 0.0f, 0.0f, 0.0f, 0.0f, -1, /*makeStatic=*/true)) {
        return false;
    }
    return KeepVehicleCalm(v);
}

struct PedJob {
    unsigned model;
    float x, y, z;
    CPed* result;
};

bool SetPedEmptyDecisionMaker(CPed* ped);

void PedJobFn(void* p) {
    PedJob* j = static_cast<PedJob*>(p);
    j->result = TryAddPed_RGL(PED_TYPE_CIVMALE, j->model, CVector(j->x, j->y, j->z), /*makeWander=*/false);
    // A remote player is not an AI civilian: it must not flee from gunfire,
    // cower, dive away from cars or shove back - only the real player on the
    // other machine decides what it does. Physical reactions (being hit,
    // knocked down, dying) still play; they do not come from this.
    if (j->result) SetPedEmptyDecisionMaker(j->result);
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

// ---------------------------------------------------------------------------
// 2026-12-22: game-object helpers for the per-frame update. Each holds only
// POD data plus __try, so they are MSVC C2712-safe. All of them are meant to
// be called on the game's main thread (FrameUpdate); see RemotePeds.h.
// ---------------------------------------------------------------------------
constexpr std::ptrdiff_t kOffVehicleDriver = 0x460; // CVehicle::m_pDriver (plugin-sdk VALIDATE_OFFSET)
constexpr double kMinInterpDelayMs = 60.0;
constexpr double kMaxInterpDelayMs = 300.0;
constexpr double kMaxExtrapolateMs = 150.0;

// 2026-12-23
constexpr float kLocalPedHealth   = 1000.0f; // local health baseline of a remote ped (see EnsureRepresentation)
constexpr float kPhysicsRadius    = 120.0f;  // remote cars nearer than this are physics-driven
constexpr float kVehKp            = 4.0f;    // 1/s   position error -> velocity
constexpr float kVehKi            = 2.0f;    // 1/s^2 removes the steady lag from drag/AI brake
constexpr float kVehKh            = 5.0f;    // 1/s   heading error -> turn rate
constexpr float kVehIntegralMax   = 3.0f;    // m*s
constexpr float kVehMaxCorrection = 8.0f;    // m/s on top of the real velocity
constexpr unsigned long long kLeftCarLingerMs = 30000; // a car someone got out of stays put this long
constexpr float kLeftCarLingerRadius = 150.0f;

void HideOldPed(CPed* ped) {
    if (!ped) return;
    __try {
        CVector& pos = ped->GetPosition();
        pos.z -= 1000.0f;
        ped->m_fHealth = 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RetirePed(CPed* ped) {
    if (!ped) return;
    __try {
        ped->m_fHealth = 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool WritePedPose(CPed* ped, float x, float y, float z, float heading) {
    if (!ped) return false;
    __try {
        ped->GetPosition() = CVector(x, y, z);
        SetHeading_RGL(ped, heading);
        ped->m_fHeadingCurrent = heading;
        float* mv = reinterpret_cast<float*>(reinterpret_cast<char*>(ped) + kOffMoveSpeed);
        mv[0] = mv[1] = 0.0f; // horizontal motion comes from us; keep gravity's z
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WritePedHealth(CPed* ped, float hp, float ar) {
    if (!ped) return false;
    __try {
        ped->m_fHealth = hp;
        ped->m_fArmour = ar;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadPedHealth(CPed* ped, float* hp, float* ar) {
    if (!ped) return false;
    __try {
        *hp = ped->m_fHealth;
        *ar = ped->m_fArmour;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Position + heading + velocity. The velocity (m/s converted to the game's
// "units per 1/50 s" move speed) makes wheels turn and the engine sound
// match; the position is still overwritten every frame, so physics can never
// drift the car away. Turn speed is zeroed and health kept full, as before.
bool WriteVehiclePose(CVehicle* v, float x, float y, float z, float heading,
                      float vx, float vy, float vz, int area = -1) {
    if (!v) return false;
    __try {
        v->GetPosition() = CVector(x, y, z);
        SetHeading_RGL(v, heading);
        char* base = reinterpret_cast<char*>(v);
        float* mv = reinterpret_cast<float*>(base + kOffMoveSpeed);
        float* tv = reinterpret_cast<float*>(base + kOffTurnSpeed);
        mv[0] = vx / 50.0f;
        mv[1] = vy / 50.0f;
        mv[2] = vz / 50.0f;
        tv[0] = tv[1] = tv[2] = 0.0f;
        *reinterpret_cast<float*>(base + kOffVehicleHealth) = 1000.0f;
        // Locked (DOORLOCK_LOCKED = 2): our own player cannot open it and
        // drag the remote driver out of a car that is really someone else's.
        v->m_eDoorLock = static_cast<decltype(v->m_eDoorLock)>(2);
        if (area >= 0 && area <= 255) {
            *reinterpret_cast<unsigned char*>(base + kOffAreaCode) = static_cast<unsigned char>(area);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool VehicleHasDriver(CVehicle* v) {
    if (!v) return false;
    __try {
        return *reinterpret_cast<void**>(reinterpret_cast<char*>(v) + kOffVehicleDriver) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true; // unreadable: treat as "do not reuse"
    }
}

bool PedIsInThisVehicle(CPed* ped, CVehicle* v) {
    if (!ped || !v) return false;
    __try {
        return ped->bInVehicle && ped->m_pVehicle == v;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

using SetPedInCarDirectFn = void(__cdecl*)(CPed*, CVehicle*, int, bool);
using TaskSetPedOutCtorFn = void*(__thiscall*)(void*, CVehicle*, int, bool);
using TaskProcessPedFn    = bool(__thiscall*)(void*, CPed*);
using TaskDtorFn          = void(__thiscall*)(void*);
using TaskNewFn           = void*(__cdecl*)(unsigned int);
using GoToCtorFn          = void*(__thiscall*)(void*, int, const float*, float, float, bool, bool);
using SetTaskFn           = void(__thiscall*)(void*, void*, int, bool);

bool CallSetPedInCarDirect(CPed* ped, CVehicle* v) {
    if (!VerifyCarSeatFingerprints()) return false;
    auto fn = reinterpret_cast<SetPedInCarDirectFn>(kAddr_SetPedInCarDirect_RGL);
    __try {
        fn(ped, v, 0, true);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct TaskStorage {
    alignas(8) unsigned char bytes[0x40];
};

// Same sequence as the game's own "warp char from car" script command:
// construct CTaskSimpleCarSetPedOut on the stack, ProcessPed, destruct.
bool CallSetPedOut(CPed* ped, CVehicle* v) {
    if (!VerifyCarSeatFingerprints()) return false;
    auto ctor = reinterpret_cast<TaskSetPedOutCtorFn>(kAddr_SetPedOutCtor_RGL);
    auto proc = reinterpret_cast<TaskProcessPedFn>(kAddr_SetPedOutProcess_RGL);
    auto dtor = reinterpret_cast<TaskDtorFn>(kAddr_SetPedOutDtor_RGL);
    TaskStorage task;
    std::memset(&task, 0, sizeof(task));
    __try {
        ctor(&task, v, kTargetDoorDriver, false);
        proc(&task, ped);
        dtor(&task); // unregisters the vehicle reference the ctor took
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallGoToPoint(CPed* ped, int moveState, float tx, float ty, float tz) {
    if (!VerifyWalkTaskFingerprints()) return false;
    auto taskNew = reinterpret_cast<TaskNewFn>(kAddr_TaskNew_RGL);
    auto ctor    = reinterpret_cast<GoToCtorFn>(kAddr_GoToPointCtor_RGL);
    auto setTask = reinterpret_cast<SetTaskFn>(kAddr_TaskManagerSetTask_RGL);
    float target[3] = {tx, ty, tz};
    __try {
        char* intel = *reinterpret_cast<char**>(reinterpret_cast<char*>(ped) + kOffPedIntelligence);
        if (!intel) return false;
        void* task = taskNew(kGoToTaskSize);
        if (!task) return false;
        ctor(task, moveState, target, /*radius=*/0.5f, /*moveStateRadius=*/0.0f, false, false);
        setTask(intel + 4, task, kTaskSlotPrimary, false);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}


// ---------------------------------------------------------------------------
// 2026-12-23: world registration, physics-driven remote vehicles, ped AI.
// All POD + __try only (MSVC C2712-safe), main thread only.
// ---------------------------------------------------------------------------
using WorldFn          = void(__cdecl*)(void*);
using SetDecisionFn    = void(__thiscall*)(void*, int);

inline unsigned& EntityFlags(void* e) {
    return *reinterpret_cast<unsigned*>(reinterpret_cast<char*>(e) + kOffEntityFlags);
}

void WriteArea(void* e, int area) {
    if (area < 0 || area > 255) return;
    *reinterpret_cast<unsigned char*>(reinterpret_cast<char*>(e) + kOffAreaCode) =
        static_cast<unsigned char>(area);
}

bool SetPedEmptyDecisionMaker(CPed* ped) {
    if (!ped || !VerifyDecisionMakerFingerprint()) return false;
    auto fn = reinterpret_cast<SetDecisionFn>(kAddr_SetPedDecisionMakerType_RGL);
    __try {
        char* intel = *reinterpret_cast<char**>(reinterpret_cast<char*>(ped) + kOffPedIntelligence);
        if (!intel) return false;
        fn(intel, kDecisionMakerPedEmpty);
        // The game function only writes the "in group" type when the current
        // one is 0; a remote ped is never in a group, so make sure.
        int* dm = reinterpret_cast<int*>(intel + 0xB4); // CPedIntelligence::m_nDecisionMakerType
        if (*dm != kDecisionMakerPedEmpty) *dm = kDecisionMakerPedEmpty;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// True while the game is playing a physical reaction on the ped: hit,
// knocked over by a car, falling, getting up (primary task slots 0-2).
bool PedIsReacting(CPed* ped) {
    if (!ped) return false;
    __try {
        char* intel = *reinterpret_cast<char**>(reinterpret_cast<char*>(ped) + kOffPedIntelligence);
        if (!intel) return false;
        void** slots = reinterpret_cast<void**>(intel + kOffTaskManager);
        return slots[kTaskSlotPhysicalResponse] != nullptr ||
               slots[kTaskSlotEventTemp] != nullptr ||
               slots[kTaskSlotEventNonTemp] != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadEntityPos(void* e, float* out) {
    if (!e) return false;
    __try {
        const CVector& p = static_cast<CPlaceable*>(e)->GetPosition();
        out[0] = p.x; out[1] = p.y; out[2] = p.z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool InMovingList(void* e) {
    __try {
        return *reinterpret_cast<void**>(reinterpret_cast<char*>(e) + kOffMovingList) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// Current position, forward vector (x, y), up-vector z and move speed.
bool ReadVehicleState(CVehicle* v, float* pos, float* fwd, float* upz, float* mv) {
    if (!v) return false;
    __try {
        const char* base = reinterpret_cast<const char*>(v);
        const float* m = *reinterpret_cast<float* const*>(base + 0x14); // CPlaceable::m_matrix
        if (!m) return false;
        fwd[0] = m[4]; fwd[1] = m[5];
        *upz = m[10];
        pos[0] = m[12]; pos[1] = m[13]; pos[2] = m[14];
        const float* s = reinterpret_cast<const float*>(base + kOffMoveSpeed);
        mv[0] = s[0]; mv[1] = s[1]; mv[2] = s[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void KeepRemoteVehicleState(CVehicle* v, int area) {
    char* base = reinterpret_cast<char*>(v);
    *reinterpret_cast<float*>(base + kOffVehicleHealth) = 1000.0f;
    // Locked (DOORLOCK_LOCKED = 2): our own player cannot open it and drag
    // the remote driver out of a car that is really someone else's.
    v->m_eDoorLock = static_cast<decltype(v->m_eDoorLock)>(2);
    WriteArea(v, area);
}

// Teleport-style placement through CWorld::Remove / CWorld::Add, so the car
// is moved to the world sector of its new position, its render frame is
// rebuilt from the matrix and (unless makeStatic) it is back on the physics
// moving list. Used for the first placement, big corrections and parking.
bool HardPlaceVehicle(CVehicle* v, float x, float y, float z, float heading,
                      float vx, float vy, float vz, int area, bool makeStatic) {
    if (!v) return false;
    const bool world = VerifyWorldFingerprints();
    auto add = reinterpret_cast<WorldFn>(kAddr_WorldAdd_RGL);
    auto rem = reinterpret_cast<WorldFn>(kAddr_WorldRemove_RGL);
    __try {
        if (world) rem(v);
        v->GetPosition() = CVector(x, y, z);
        SetHeading_RGL(v, heading);
        char* base = reinterpret_cast<char*>(v);
        float* mv = reinterpret_cast<float*>(base + kOffMoveSpeed);
        float* tv = reinterpret_cast<float*>(base + kOffTurnSpeed);
        mv[0] = vx / 50.0f; mv[1] = vy / 50.0f; mv[2] = vz / 50.0f;
        tv[0] = tv[1] = tv[2] = 0.0f;
        if (makeStatic) EntityFlags(v) |= kEntityFlagStatic;
        else EntityFlags(v) &= ~kEntityFlagStatic;
        KeepRemoteVehicleState(v, area);
        if (world) add(v);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Put a sleeping (static) car back on the moving list without moving it.
bool WakeVehicle(CVehicle* v) {
    if (!v || !VerifyWorldFingerprints()) return false;
    auto add = reinterpret_cast<WorldFn>(kAddr_WorldAdd_RGL);
    auto rem = reinterpret_cast<WorldFn>(kAddr_WorldRemove_RGL);
    __try {
        rem(v);
        EntityFlags(v) &= ~kEntityFlagStatic;
        add(v);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Physics-driven following: only velocities are written, the game's own
// physics moves the car - so it has suspension, tilts on slopes, and a crash
// with our car is a real two-body collision. setVz = false keeps gravity's z.
bool DriveVehicle(CVehicle* v, float vx, float vy, float vz, bool setVz, float yawRate, int area) {
    if (!v) return false;
    __try {
        char* base = reinterpret_cast<char*>(v);
        float* mv = reinterpret_cast<float*>(base + kOffMoveSpeed);
        float* tv = reinterpret_cast<float*>(base + kOffTurnSpeed);
        mv[0] = vx / 50.0f;
        mv[1] = vy / 50.0f;
        if (setVz) mv[2] = vz / 50.0f;
        tv[2] = yawRate / 50.0f;
        KeepRemoteVehicleState(v, area);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int ReadModelIndex(void* e, int fallback) {
    if (!e) return fallback;
    __try {
        return *reinterpret_cast<const short*>(reinterpret_cast<const char*>(e) + 0x22); // CEntity::m_nModelIndex
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return fallback;
    }
}

bool KeepLeftVehicle(CVehicle* v, int area) {
    if (!v) return false;
    __try {
        KeepRemoteVehicleState(v, area);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WritePedArea(CPed* ped, int area) {
    if (!ped) return false;
    __try {
        WriteArea(ped, area);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

// ---------------------------------------------------------------------------

RemotePedManager::RemotePedManager() = default;

void RemotePedManager::SetDamageDetectedCallback(std::function<void(uint32_t, float, float)> cb) {
    m_damageDetectedCallback = std::move(cb);
}

// ---- polling thread --------------------------------------------------------

void RemotePedManager::OnNetworkUpdate(const proto::PlayerState& state) {
    Inbound in;
    in.state = state;
    in.arrivalMs = NowMs();
    in.leave = false;
    std::lock_guard<std::mutex> lock(m_inMutex);
    if (m_inbox.size() < 4096) m_inbox.push_back(in);
}

void RemotePedManager::MarkDisconnected(uint32_t playerId) {
    Inbound in{};
    in.state.playerId = playerId;
    in.arrivalMs = NowMs();
    in.leave = true;
    std::lock_guard<std::mutex> lock(m_inMutex);
    m_inbox.push_back(in);
}

void RemotePedManager::SetLocalPosition(float x, float y, bool valid, int area) {
    std::lock_guard<std::mutex> lock(m_inMutex);
    m_inLocalX = x;
    m_inLocalY = y;
    m_inLocalValid = valid;
    m_inLocalArea = area;
}

void RemotePedManager::Tick() {
    std::vector<DamageOut> out;
    {
        std::lock_guard<std::mutex> lock(m_outMutex);
        out.swap(m_damageOut);
    }
    if (m_damageDetectedCallback) {
        for (const DamageOut& d : out) m_damageDetectedCallback(d.id, d.hp, d.ar);
    }
    // Fallback only: if the game's main loop is not calling our hook (hook
    // not installed, loading screen), keep things working from here.
    if (!MainThreadDispatch::Active()) {
        FrameUpdate();
    }
}

// ---- main thread -----------------------------------------------------------

void RemotePedManager::FrameUpdate() {
    std::unique_lock<std::mutex> frame(m_frameMutex, std::try_to_lock);
    if (!frame.owns_lock()) return;

    std::vector<Inbound> in;
    float lx, ly;
    bool lv;
    int larea;
    {
        std::lock_guard<std::mutex> lock(m_inMutex);
        in.swap(m_inbox);
        lx = m_inLocalX;
        ly = m_inLocalY;
        lv = m_inLocalValid;
        larea = m_inLocalArea;
    }
    m_localArea = larea;

    const unsigned long long now = NowMs();
    m_localX = lx;
    m_localY = ly;
    m_haveLocal = lv;
    if (lv && m_firstValidMs == 0) m_firstValidMs = now;
    if (!lv) m_firstValidMs = 0; // loading screen / new game: pause spawning

    for (const Inbound& item : in) {
        if (item.leave) {
            Disconnect(item.state.playerId);
        } else {
            ApplyState(item.state, item.arrivalMs, now);
        }
    }

    Rebalance(now);
    if (now - m_lastParkedMs >= 250) {
        m_lastParkedMs = now;
        MaintainParkedVehicles(now);
    }

    for (auto& kv : m_avatars) {
        Render(kv.first, kv.second, now);
    }
}

double RemotePedManager::TimelineTime(RemoteAvatar& a, uint32_t tickMs, unsigned long long arrivalMs) {
    const double arrival = static_cast<double>(arrivalMs);
    if (!a.haveTick) {
        a.haveTick = true;
        a.lastTick = tickMs;
        a.tickUnwrapped = 0.0;
        a.lastArrival = arrivalMs;
        a.lastT = arrival;
        return arrival;
    }

    const int32_t dTick = static_cast<int32_t>(tickMs - a.lastTick);
    const double dArr = arrival - static_cast<double>(a.lastArrival);
    a.lastTick = tickMs;
    a.lastArrival = arrivalMs;
    a.tickUnwrapped += static_cast<double>(dTick);

    // Is tickMs really milliseconds? (old bots send a packet counter)
    if (a.tickMode == 0 && dArr >= 0.0 && dArr < 2000.0) {
        a.sumArrival += dArr;
        a.sumTick += static_cast<double>(dTick);
        if (a.sumArrival >= 1500.0) {
            a.tickMode = (std::fabs(a.sumTick - a.sumArrival) < 0.25 * a.sumArrival) ? 1 : 2;
        }
    }

    const double gap = (a.tickMode == 1) ? static_cast<double>(dTick) : dArr;
    if (gap >= 5.0 && gap <= 500.0) a.gapEma += 0.1 * (gap - a.gapEma);

    double t;
    if (a.tickMode == 1) {
        // offset = smallest one-way "arrival - send" seen; drifts up slowly
        // (10 ms per second) so a lasting route change is followed.
        const double sample = arrival - a.tickUnwrapped;
        if (!a.haveOffset || sample < a.offset) {
            a.offset = sample;
            a.haveOffset = true;
        } else {
            const double up = (dArr > 0.0 ? dArr : 0.0) * 0.01;
            a.offset += (sample - a.offset < up) ? (sample - a.offset) : up;
        }
        t = a.tickUnwrapped + a.offset;
    } else {
        // cadence smoothing of arrival times
        const double expected = a.lastT + a.gapEma;
        t = expected + 0.2 * (arrival - expected);
        if (std::fabs(arrival - expected) > 400.0) t = arrival;
    }
    if (t < a.lastT + 1.0) t = a.lastT + 1.0;

    double jit = arrival - t;
    if (jit < 0.0) jit = 0.0;
    if (jit > 500.0) jit = 500.0;
    a.jitterEma += 0.1 * (jit - a.jitterEma);
    a.lastT = t;
    return t;
}

void RemotePedManager::ApplyState(const proto::PlayerState& st, unsigned long long arrivalMs, unsigned long long now) {
    RemoteAvatar& a = m_avatars[st.playerId];
    const double t = TimelineTime(a, st.tickMs, arrivalMs);

    if (!a.snaps.empty()) {
        const Snap& last = a.snaps.back();
        const float dx = st.x - last.x, dy = st.y - last.y, dz = st.z - last.z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float maxJump = (st.vehicleModel >= 0 || last.veh >= 0) ? 150.0f : 40.0f;
        if (dist > maxJump || t - last.t > 2000.0) {
            a.snaps.clear(); // teleport / long gap: do not slide across the map
            a.lastRenderT = 0.0;
        }
    }
    Snap s;
    s.t = t;
    s.x = st.x; s.y = st.y; s.z = st.z; s.h = st.headingRad;
    s.veh = st.vehicleModel;
    a.snaps.push_back(s);
    while (a.snaps.size() > 64) a.snaps.pop_front();

    a.health = st.health;
    a.armour = st.armour;
    a.healthNet = st.health;

    if (!a.ped && !a.vehicle) {
        if (!ShouldMaterialize(st, now)) return;
    }
    EnsureRepresentation(st.playerId, a, st, now);
}

void RemotePedManager::EnsureRepresentation(uint32_t id, RemoteAvatar& a, const proto::PlayerState& st,
                                            unsigned long long now) {
    const bool onMain = MainThreadDispatch::IsMainThread();
    const bool canSeat = onMain && VerifyCarSeatFingerprints();
    const bool wantsVehicle = st.vehicleModel >= 0;

    // ---- death / respawn ----------------------------------------------------
    // The ped only dies when the SERVER says this player is dead (see the
    // health handling in Render). When they are alive again (respawned on
    // their own machine), the corpse is removed and a fresh ped spawned.
    if (a.ped && a.pedDead && st.health > 0.0f) {
        if (a.pedInVehicle) TakePedOutOfVehicle(a);
        if (a.ped) HideOldPed(a.ped);
        a.ped = nullptr;
        a.pedDead = false;
        a.pedInVehicle = false;
    }

    if (wantsVehicle) {
        if (a.vehicle && a.vehicleModel != st.vehicleModel) {
            TakePedOutOfVehicle(a);
            ParkVehicle(a.vehicle, a.vehicleModel);
            a.vehicle = nullptr;
            a.vehicleModel = -1;
        }
        if (!a.vehicle) {
            // 2026-12-23: never create a car whose model is not streamed in
            // (that is the invisible car). Ask the streamer for it and wait
            // for it across frames - streaming runs on this same thread, so
            // it can only make progress between our frames. After 3 s,
            // SpawnVehicle substitutes a loaded look-alike instead.
            const bool parkedMatch = HasParkedVehicle(st.vehicleModel);
            if (!parkedMatch && !IsVehicleModelLoadedNow(st.vehicleModel)) {
                if (a.pendingModel != st.vehicleModel) {
                    a.pendingModel = st.vehicleModel;
                    a.pendingSince = now;
                    a.lastRequestMs = 0;
                }
                if (now - a.lastRequestMs >= 500) {
                    a.lastRequestMs = now;
                    RequestModelNoWait(st.vehicleModel);
                }
                if (now - a.pendingSince < 3000) {
                    a.waitingVehicle = true;
                    return; // keep the current (on-foot) representation for now
                }
            }
            a.waitingVehicle = false;
            a.pendingModel = -1;
            a.vehicle = SpawnVehicle(st);
            if (!a.vehicle) return; // budget used / failed: stays as it is
            a.vehicleModel = st.vehicleModel;
            a.pedInVehicle = false;
            a.vehPlaced = true;
            a.ix = a.iy = 0.0f;
            HardPlaceVehicle(a.vehicle, st.x, st.y, st.z, st.headingRad, 0.0f, 0.0f, 0.0f,
                             m_localArea, /*makeStatic=*/false);
        }
        if (canSeat) {
            if (!a.ped) {
                a.ped = SpawnPed(st);
                a.pedDead = false;
            }
            if (a.ped && !a.pedInVehicle && !PutPedInVehicle(a)) {
                log::Error("RemotePedManager: could not seat player %u in their vehicle - "
                           "showing the vehicle only", id);
                HideOldPed(a.ped);
                a.ped = nullptr;
            }
        } else if (a.ped) {
            // Seat functions unavailable: old behaviour (vehicle only).
            HideOldPed(a.ped);
            a.ped = nullptr;
            a.pedInVehicle = false;
        }
    } else {
        a.waitingVehicle = false;
        a.pendingModel = -1;
        if (a.vehicle) {
            TakePedOutOfVehicle(a);
            ParkVehicle(a.vehicle, a.vehicleModel);
            a.vehicle = nullptr;
            a.vehicleModel = -1;
        }
        if (!a.ped) {
            a.ped = SpawnPed(st);
            a.pedDead = false;
            a.moveState = 0;
            a.lastTaskMs = 0;
        }
    }

    if (a.ped && !a.pedDead) {
        // Locally the ped runs on a large health "baseline": the game can
        // hurt it (bullets, cars, explosions - all detected and reported in
        // Render) but can never kill it on its own. Only the server's
        // health for this player decides death, so a remote player no longer
        // drops dead on our screen while still alive on theirs (and then
        // slides around as a corpse).
        if (!WritePedHealth(a.ped, kLocalPedHealth, 0.0f)) {
            log::Error("RemotePedManager: stale ped pointer for player %u - will respawn", id);
            a.ped = nullptr;
            a.pedInVehicle = false;
        }
    }
}

bool RemotePedManager::PutPedInVehicle(RemoteAvatar& a) {
    if (!a.ped || !a.vehicle) return false;
    if (!CallSetPedInCarDirect(a.ped, a.vehicle)) return false;
    a.pedInVehicle = PedIsInThisVehicle(a.ped, a.vehicle);
    a.moveState = 0;
    a.lastTaskMs = 0;
    return a.pedInVehicle;
}

void RemotePedManager::TakePedOutOfVehicle(RemoteAvatar& a) {
    if (!a.ped || !a.pedInVehicle || !a.vehicle) {
        a.pedInVehicle = false;
        return;
    }
    bool ok = MainThreadDispatch::IsMainThread() && CallSetPedOut(a.ped, a.vehicle);
    if (ok && PedIsInThisVehicle(a.ped, a.vehicle)) ok = false;
    a.pedInVehicle = false;
    a.moveState = 0;
    a.lastTaskMs = 0;
    if (!ok) {
        // Could not take it out cleanly: drop this ped (a fresh one is
        // spawned on foot). The vehicle keeps it and is never reused (see
        // AcquireParkedVehicle).
        HideOldPed(a.ped);
        a.ped = nullptr;
    }
}

void RemotePedManager::ReleaseEntities(RemoteAvatar& a, bool playDeath) {
    if (a.vehicle) {
        TakePedOutOfVehicle(a);
        ParkVehicle(a.vehicle, a.vehicleModel);
        a.vehicle = nullptr;
        a.vehicleModel = -1;
    }
    if (a.ped) {
        if (playDeath) RetirePed(a.ped); else HideOldPed(a.ped);
        a.ped = nullptr;
    }
    a.pedInVehicle = false;
    a.moveState = 0;
}

void RemotePedManager::Disconnect(uint32_t id) {
    auto it = m_avatars.find(id);
    if (it == m_avatars.end()) return;
    const bool wasDriving = it->second.vehicle != nullptr;
    ReleaseEntities(it->second, /*playDeath=*/!wasDriving);
    log::Info("RemotePedManager: player %u disconnected", id);
    m_avatars.erase(it);
}

namespace {
float LerpAngle(float a, float b, float f) {
    return a + NormalizeAngleDelta(b - a) * f;
}
} // namespace

void RemotePedManager::Render(uint32_t id, RemoteAvatar& a, unsigned long long now) {
    if (!a.ped && !a.vehicle) return;
    if (a.snaps.empty()) return;

    double target = a.gapEma * 1.2 + a.jitterEma * 2.0 + 20.0;
    if (target < kMinInterpDelayMs) target = kMinInterpDelayMs;
    if (target > kMaxInterpDelayMs) target = kMaxInterpDelayMs;
    double frameDt = a.lastFrameMs ? static_cast<double>(now - a.lastFrameMs) : 16.0;
    if (frameDt > 200.0) frameDt = 200.0;
    if (a.delayCur < 0.0) {
        a.delayCur = target;
    } else {
        // change the delay slowly (10% of real time) so the avatar never
        // visibly speeds up / slows down when the network gets better/worse
        const double step = frameDt * 0.1;
        const double diff = target - a.delayCur;
        a.delayCur += (diff > step) ? step : ((diff < -step) ? -step : diff);
    }
    double rt = static_cast<double>(now) - a.delayCur;
    if (rt < a.lastRenderT) rt = a.lastRenderT;
    a.lastRenderT = rt;

    // drop snapshots that are no longer needed (keep the pair around rt)
    while (a.snaps.size() > 2 && a.snaps[1].t <= rt - 200.0) a.snaps.pop_front();

    Pose p{};
    const size_t n = a.snaps.size();
    if (n == 1) {
        const Snap& s = a.snaps[0];
        p = Pose{s.x, s.y, s.z, s.h, 0.0f, 0.0f, 0.0f, 0.0f};
    } else {
        size_t i = 0;
        while (i + 1 < n && a.snaps[i + 1].t <= rt) ++i;
        const Snap& s0 = a.snaps[i + 1 < n ? i : n - 2];
        const Snap& s1 = a.snaps[i + 1 < n ? i + 1 : n - 1];
        const double span = s1.t - s0.t;
        const float inv = span > 0.5 ? static_cast<float>(1000.0 / span) : 0.0f;
        p.vx = (s1.x - s0.x) * inv;
        p.vy = (s1.y - s0.y) * inv;
        p.vz = (s1.z - s0.z) * inv;
        p.hr = NormalizeAngleDelta(s1.h - s0.h) * inv;
        if (rt <= s0.t) {
            p = Pose{s0.x, s0.y, s0.z, s0.h, p.vx, p.vy, p.vz, p.hr};
        } else if (rt <= s1.t) {
            const float f = static_cast<float>((rt - s0.t) / (span > 0.0 ? span : 1.0));
            p.x = s0.x + (s1.x - s0.x) * f;
            p.y = s0.y + (s1.y - s0.y) * f;
            p.z = s0.z + (s1.z - s0.z) * f;
            p.h = LerpAngle(s0.h, s1.h, f);
        } else {
            // next packet is late: keep moving a little, then hold
            double ext = rt - s1.t;
            if (ext > kMaxExtrapolateMs) ext = kMaxExtrapolateMs;
            const float e = static_cast<float>(ext / 1000.0);
            p.x = s1.x + p.vx * e;
            p.y = s1.y + p.vy * e;
            p.z = s1.z + p.vz * e;
            p.h = s1.h + p.hr * e;
            if (rt - s1.t > kMaxExtrapolateMs) { p.vx = p.vy = p.vz = 0.0f; p.hr = 0.0f; }
        }
    }

    const double dtMs = frameDt;
    a.lastFrameMs = now;

    // ---- damage done to this avatar by OUR game (item 5) ------------------
    // Done first, so it also works for a driver sitting in a car.
    if (a.ped && !a.pedDead) {
        float hp = 0.0f, ar = 0.0f;
        if (ReadPedHealth(a.ped, &hp, &ar)) {
            (void)ar; // local armour is kept at 0; the real armour is a.armour
            const float drop = kLocalPedHealth - hp;
            if (drop > kDamageEpsilon) {
                // the game itself takes damage from armour first
                const float arAvail = a.armour > 0.0f ? a.armour : 0.0f;
                const float arDrop = drop < arAvail ? drop : arAvail;
                const float hpDrop = drop - arDrop;
                a.armour -= arDrop;
                a.health -= hpDrop;
                DamageOut d{id, hpDrop, arDrop};
                std::lock_guard<std::mutex> lock(m_outMutex);
                if (m_damageOut.size() < 256) m_damageOut.push_back(d);
            }
            if (drop != 0.0f) WritePedHealth(a.ped, kLocalPedHealth, 0.0f);
        }
        // the server's word on this player's death
        if (a.healthNet <= 0.0f) {
            WritePedHealth(a.ped, 0.0f, 0.0f);
            a.pedDead = true;
            a.moveState = 0;
        }
    }

    if (a.vehicle) {
        RenderVehicle(id, a, p, dtMs);
        // If the local game took the driver out (explosion, script...),
        // seat it again with the next network update.
        if (a.ped && a.pedInVehicle && a.vehicle && !PedIsInThisVehicle(a.ped, a.vehicle)) {
            a.pedInVehicle = false;
        }
        if (a.ped && a.pedInVehicle) {
            WritePedArea(a.ped, m_localArea);
            return; // the driver ped is carried by the vehicle itself
        }
        if (!a.ped) return;
    }

    if (!a.ped) return;
    WritePedArea(a.ped, m_localArea);
    if (a.pedDead) return; // a corpse lies where it fell; it is not dragged around

    // ---- position ----------------------------------------------------------
    float cur[3];
    if (!ReadEntityPos(a.ped, cur)) {
        log::Error("RemotePedManager: stale ped pointer for player %u - will respawn", id);
        a.ped = nullptr;
        return;
    }
    const float ex = p.x - cur[0], ey = p.y - cur[1], ez = p.z - cur[2];
    const float err = std::sqrt(ex * ex + ey * ey + ez * ez);

    // 2026-12-23: while the game plays a physical reaction (hit by our car,
    // punched, knocked over, falling, getting up) the ped is left to the
    // game's own physics/animation - forcing its position every frame is
    // what made a knocked-down player slide along the ground "like a corpse".
    // Afterwards it is pulled back smoothly (not snapped)
    // over a few hundred ms. A big error (> 4 m) always snaps.
    const bool reacting = PedIsReacting(a.ped);
    if (!reacting) a.reactSince = 0;
    else if (a.reactSince == 0) a.reactSince = now;
    // (a reaction that never ends - should not happen - is overridden after 2.5 s)
    if (reacting && err < 4.0f && now - a.reactSince < 2500) {
        a.recoverUntil = now + 350;
        a.moveState = -1; // force a fresh walk task afterwards
        return;
    }
    bool ok;
    if (now < a.recoverUntil && err < 4.0f) {
        const float k = static_cast<float>(dtMs / 90.0);
        const float f = k > 1.0f ? 1.0f : k;
        ok = WritePedPose(a.ped, cur[0] + ex * f, cur[1] + ey * f, cur[2] + ez * f,
                          LerpAngle(a.lastHeading, p.h, f));
        a.lastHeading = LerpAngle(a.lastHeading, p.h, f);
    } else {
        ok = WritePedPose(a.ped, p.x, p.y, p.z, p.h);
        a.lastHeading = p.h;
    }
    if (!ok) {
        log::Error("RemotePedManager: stale ped pointer for player %u - will respawn", id);
        a.ped = nullptr;
        return;
    }
    if (a.waitingVehicle) return; // about to become a car: no running animation

    // ---- walking animation (main thread only) ----------------------------
    const float raw = std::sqrt(p.vx * p.vx + p.vy * p.vy);
    const float k = static_cast<float>(dtMs / 120.0);
    a.speedEma += (raw - a.speedEma) * (k > 1.0f ? 1.0f : k);
    const float sp = a.speedEma;
    const int curMove = a.moveState;
    const float stopT   = (curMove == 0) ? 0.6f : 0.3f;
    const float runT    = (curMove >= kPedMoveRun) ? 2.4f : 3.0f;
    const float sprintT = (curMove == kPedMoveSprint) ? 6.0f : 7.0f;
    int want;
    if (sp < stopT) want = 0;
    else if (sp < runT) want = kPedMoveWalk;
    else if (sp < sprintT) want = kPedMoveRun;
    else want = kPedMoveSprint;

    if (MainThreadDispatch::IsMainThread() &&
        (want != curMove || (want != 0 && now - a.lastTaskMs >= 300))) {
        float tx = p.x, ty = p.y;
        if (want != 0) {
            float dx, dy;
            if (raw > 0.3f) { dx = p.vx / raw; dy = p.vy / raw; }
            else { dx = -std::sin(p.h); dy = std::cos(p.h); }
            const float ahead = (sp * 1.2f > 4.0f) ? sp * 1.2f : 4.0f;
            tx += dx * ahead;
            ty += dy * ahead;
        }
        // Whether or not the task could be given, do not retry every frame.
        CallGoToPoint(a.ped, want != 0 ? want : kPedMoveWalk, tx, ty, p.z);
        a.moveState = want;
        a.lastTaskMs = now;
    }
}

// ---------------------------------------------------------------------------
// 2026-12-23: remote vehicles.
//
// Near us (< kPhysicsRadius) a remote car is driven by its VELOCITY: a PI
// controller steers the game's own physics towards the interpolated network
// pose (feed-forward = the remote car's real velocity and turn rate). The
// game then moves it - with suspension, tilt on slopes and real collisions:
// if we ram it, it is pushed and then smoothly pulled back to where its
// driver really is, instead of acting like an immovable wall (the old
// "teleport every frame" made the two cars sink into each other or bounce
// off violently).
// Far away (collision of the ground may not be loaded there) and for big
// errors / a flipped car, it is placed directly through CWorld::Remove/Add.
// A car the physics engine put to sleep is woken first - otherwise it stays
// drawn/solid at its old place, i.e. invisible where it really is.
// ---------------------------------------------------------------------------
void RemotePedManager::RenderVehicle(uint32_t id, RemoteAvatar& a, const Pose& p, double dtMs) {
    CVehicle* v = a.vehicle;
    float cur[3], fwd[2], upz, mv[3];
    if (!ReadVehicleState(v, cur, fwd, &upz, mv)) {
        log::Error("RemotePedManager: stale vehicle pointer for player %u - will respawn", id);
        a.vehicle = nullptr;
        a.vehicleModel = -1;
        a.pedInVehicle = false;
        return;
    }
    const float ex = p.x - cur[0], ey = p.y - cur[1], ez = p.z - cur[2];
    const float err = std::sqrt(ex * ex + ey * ey + ez * ez);
    const float spd = std::sqrt(p.vx * p.vx + p.vy * p.vy + p.vz * p.vz);
    const float lx = p.x - m_localX, ly = p.y - m_localY;
    const bool nearUs = (lx * lx + ly * ly) < kPhysicsRadius * kPhysicsRadius;
    const bool flipped = upz < 0.3f;
    const float snapDist = 4.0f + spd * 0.25f;

    if (!a.vehPlaced || err > snapDist || (flipped && err > 0.5f) || std::fabs(ez) > 3.0f) {
        HardPlaceVehicle(v, p.x, p.y, p.z, p.h, p.vx, p.vy, p.vz, m_localArea, false);
        a.vehPlaced = true;
        a.ix = a.iy = 0.0f;
        return;
    }

    const bool moving = spd > 0.2f || err > 0.3f || std::fabs(p.hr) > 0.05f;
    if (!InMovingList(v)) {
        if (!moving) {
            // standing where it should be: leave the physics asleep (and do
            // not touch the matrix - that would level a car parked on a slope)
            KeepLeftVehicle(v, m_localArea);
            return;
        }
        WakeVehicle(v);
    }

    // Aircraft and trains are not left to physics (a plane would just drop).
    if (!nearUs || IsKinematicOnlyModel(a.vehicleModel)) {
        WriteVehiclePose(v, p.x, p.y, p.z, p.h, p.vx, p.vy, p.vz, m_localArea);
        a.ix = a.iy = 0.0f;
        return;
    }

    double dts = dtMs / 1000.0;
    if (dts < 0.001) dts = 0.001;
    if (dts > 0.1) dts = 0.1;
    a.ix += static_cast<float>(ex * dts);
    a.iy += static_cast<float>(ey * dts);
    if (a.ix > kVehIntegralMax) a.ix = kVehIntegralMax;
    if (a.ix < -kVehIntegralMax) a.ix = -kVehIntegralMax;
    if (a.iy > kVehIntegralMax) a.iy = kVehIntegralMax;
    if (a.iy < -kVehIntegralMax) a.iy = -kVehIntegralMax;

    float cx = kVehKp * ex + kVehKi * a.ix;
    float cy = kVehKp * ey + kVehKi * a.iy;
    const float cl = std::sqrt(cx * cx + cy * cy);
    if (cl > kVehMaxCorrection) { cx *= kVehMaxCorrection / cl; cy *= kVehMaxCorrection / cl; }

    const bool fixZ = std::fabs(ez) > 1.5f;
    const float vz = p.vz + kVehKp * ez;

    float yaw = p.hr;
    if (!flipped) {
        const float curH = std::atan2(-fwd[0], fwd[1]);
        yaw += kVehKh * NormalizeAngleDelta(p.h - curH);
    }
    if (yaw > 4.0f) yaw = 4.0f;
    if (yaw < -4.0f) yaw = -4.0f;

    if (!DriveVehicle(v, p.vx + cx, p.vy + cy, vz, fixZ, yaw, m_localArea)) {
        a.vehicle = nullptr;
        a.vehicleModel = -1;
        a.pedInVehicle = false;
    }
}

// ---- spawning (unchanged behaviour) ----------------------------------------

CPed* RemotePedManager::SpawnPed(const proto::PlayerState& state) {
    PedJob job{ResolveRemotePedModel(state.pedModel), state.x, state.y, state.z, nullptr};
    if (MainThreadDispatch::IsMainThread()) {
        PedJobFn(&job);
    } else if (MainThreadDispatch::Active()) {
        if (!MainThreadDispatch::RunBlocking(PedJobFn, &job, kMainThreadTimeoutMs)) return nullptr;
    } else {
        AllThreadsSuspendGuard suspendGuard;
        PedJobFn(&job);
    }
    if (!job.result) {
        log::Error("RemotePedManager: AddPed returned null (or crashed and was caught) for player %u",
                   state.playerId);
        return nullptr;
    }
    log::Info("RemotePedManager: spawned ped for player %u at %.3f %.3f %.3f",
              state.playerId, state.x, state.y, state.z);
    return job.result;
}

CVehicle* RemotePedManager::SpawnVehicle(const proto::PlayerState& state) {
    CVehicle* veh = AcquireParkedVehicle(state.vehicleModel, state.x, state.y,
                                         /*anyModel=*/m_createdVehicles >= kMaxVehicles);
    if (veh) {
        log::Info("RemotePedManager: reusing a parked vehicle for player %u (model %d)",
                  state.playerId, state.vehicleModel);
        return veh;
    }
    if (m_createdVehicles >= kMaxVehicles) return nullptr;

    VehicleJob vjob{state.vehicleModel, state.x, state.y, state.z, 0u, state.vehicleModel, false, nullptr};
    if (MainThreadDispatch::IsMainThread()) {
        vjob.waitMs = 0; // never sleep on the game thread
        VehicleJobFn(&vjob);
    } else if (MainThreadDispatch::Active()) {
        vjob.waitMs = 0;
        if (!MainThreadDispatch::RunBlocking(VehicleJobFn, &vjob, kMainThreadTimeoutMs)) return nullptr;
    } else {
        vjob.waitMs = 150;
        VehicleJobFn(&vjob);
    }
    veh = vjob.result;
    if (vjob.substituted) {
        log::Info("RemotePedManager: model %d is not resident - spawning loaded model %d for player %u instead",
                  state.vehicleModel, vjob.model, state.playerId);
    }
    if (!veh) {
        log::Error("RemotePedManager: CreateCarForScript returned null for player %u (model %d)",
                   state.playerId, state.vehicleModel);
        return nullptr;
    }
    ++m_createdVehicles;
    log::Info("RemotePedManager: spawned vehicle (model %d) for player %u", vjob.model, state.playerId);
    return veh;
}

bool RemotePedManager::SpawnStandaloneVehicle(int32_t modelId, float x, float y, float z) {
    // Store delivery. Spread repeated purchases around a small circle so they
    // do not pile up on one spot (see git history for the full write-up).
    static int s_spawnIndex = 0;
    const int index = s_spawnIndex++;
    constexpr float kSpawnRadius = 4.0f;
    const float angle = static_cast<float>(index) * 2.39996323f;
    const float offsetX = kSpawnRadius * std::cos(angle);
    const float offsetY = kSpawnRadius * std::sin(angle);

    if (!RequestAndWaitForModel(modelId, 15000)) {
        log::Error("RemotePedManager: model %d did not report loaded in time before standalone "
                   "vehicle creation - continuing anyway, vehicle may be invisible", modelId);
    }
    CVehicle* veh = TryCreateCarForScript_RGL(modelId, CVector(x + offsetX, y + offsetY, z), 0);
    if (!veh) {
        log::Error("RemotePedManager: SpawnStandaloneVehicle failed (model %d at %.3f %.3f %.3f)",
                   modelId, x, y, z);
        return false;
    }
    log::Info("RemotePedManager: spawned standalone vehicle (model %d) at %.3f %.3f %.3f",
              modelId, x + offsetX, y + offsetY, z);
    return true;
}

// ---- budget / streaming ----------------------------------------------------

bool RemotePedManager::ShouldMaterialize(const proto::PlayerState& s, unsigned long long now) {
    if (!m_haveLocal || m_firstValidMs == 0 || now - m_firstValidMs < kSpawnGraceMs) return false;
    const float dx = s.x - m_localX;
    const float dy = s.y - m_localY;
    if (dx * dx + dy * dy > kStreamInRadius * kStreamInRadius) return false;
    if (now - m_lastSpawnMs < kMinSpawnGapMs) return false;

    int alive = 0;
    for (const auto& kv : m_avatars) {
        if (kv.second.ped || kv.second.vehicle) ++alive;
    }
    if (alive >= kMaxMaterialized) return false;

    m_lastSpawnMs = now;
    return true;
}

// 2026-12-23: a car someone just got out of STAYS where they left it (as it
// does on their own screen) instead of vanishing into the sky, for up to
// kLeftCarLingerMs and while we are near it. If the same player (or anyone)
// gets back into a car of that model, that very car is reused - so getting
// back in looks seamless. Only after that is it moved out of the way.
void RemotePedManager::ParkVehicle(CVehicle* v, int model) {
    if (!v) return;
    for (const ParkedVehicle& pv : m_freeVehicles) {
        if (pv.vehicle == v) return;
    }
    if (m_freeVehicles.size() >= static_cast<size_t>(kMaxVehicles)) return;
    ParkedVehicle p;
    p.vehicle = v;
    p.model = ReadModelIndex(v, model);
    p.since = NowMs();
    p.inPlace = true;
    m_freeVehicles.push_back(p);
}

bool RemotePedManager::HasParkedVehicle(int model) const {
    for (const ParkedVehicle& pv : m_freeVehicles) {
        if (pv.model == model && !VehicleHasDriver(pv.vehicle)) return true;
    }
    return false;
}

CVehicle* RemotePedManager::AcquireParkedVehicle(int model, float x, float y, bool anyModel) {
    if (m_freeVehicles.empty()) return nullptr;
    size_t pick = m_freeVehicles.size();
    float best = 1e30f;
    size_t other = m_freeVehicles.size();
    for (size_t i = 0; i < m_freeVehicles.size(); ++i) {
        CVehicle* v = m_freeVehicles[i].vehicle;
        if (VehicleHasDriver(v)) continue; // someone still inside
        if (m_freeVehicles[i].model != model) {
            if (other == m_freeVehicles.size()) other = i;
            continue;
        }
        float pos[3];
        float d = 1e29f;
        if (ReadEntityPos(v, pos)) d = (pos[0] - x) * (pos[0] - x) + (pos[1] - y) * (pos[1] - y);
        if (d < best) { best = d; pick = i; }
    }
    if (pick == m_freeVehicles.size()) {
        if (!anyModel) return nullptr; // better a new car of the right model
        pick = other;
    }
    if (pick == m_freeVehicles.size()) return nullptr;
    CVehicle* v = m_freeVehicles[pick].vehicle;
    m_freeVehicles.erase(m_freeVehicles.begin() + static_cast<std::ptrdiff_t>(pick));
    return v;
}

void RemotePedManager::MaintainParkedVehicles(unsigned long long now) {
    for (size_t i = 0; i < m_freeVehicles.size();) {
        ParkedVehicle& pv = m_freeVehicles[i];
        bool ok = true;
        if (pv.inPlace) {
            float pos[3];
            bool stay = now - pv.since < kLeftCarLingerMs && ReadEntityPos(pv.vehicle, pos);
            if (stay) {
                const float dx = pos[0] - m_localX, dy = pos[1] - m_localY;
                stay = dx * dx + dy * dy < kLeftCarLingerRadius * kLeftCarLingerRadius;
            }
            if (stay) {
                ok = KeepLeftVehicle(pv.vehicle, m_localArea);
            } else {
                pv.inPlace = false;
            }
        }
        if (ok && !pv.inPlace) ok = PlaceParkedVehicle(pv.vehicle, m_localX, m_localY);
        if (ok) {
            ++i;
        } else {
            m_freeVehicles.erase(m_freeVehicles.begin() + static_cast<std::ptrdiff_t>(i));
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
        if (a.snaps.empty()) continue;
        const Snap& s = a.snaps.back();
        const float dx = s.x - m_localX;
        const float dy = s.y - m_localY;
        if (dx * dx + dy * dy <= out2) continue;
        ReleaseEntities(a, /*playDeath=*/false);
    }
}

} // namespace ao
