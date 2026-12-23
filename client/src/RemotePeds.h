#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "ao/Protocol.h"

class CPed;
class CVehicle;
struct CVector;

// Remote players as real game entities (CPed, plus a CVehicle while driving).
//
// 2026-12-22 rewrite - "remote players lag/stutter" and "driver invisible":
//
//  * Threading. The network (polling) thread only QUEUES what arrives
//    (OnNetworkUpdate / MarkDisconnected / SetLocalPosition). Everything that
//    touches game objects runs in FrameUpdate(), which the PeekMessageA hook
//    (MainThreadDispatch) calls on the game's own main thread once per frame.
//    Before, positions were written from the background thread every 50 ms,
//    so at 60 fps a remote player moved in visible 50 ms steps (stutter) and
//    raced with the game's own thread.
//  * Interpolation. Every PlayerState carries the sender's own millisecond
//    clock (tickMs). Snapshots are put on a timeline built from that clock
//    (offset = smallest observed "arrival - tickMs"), so network jitter and
//    packets arriving in bursts no longer make the motion speed up/slow down.
//    The avatar is rendered a short, adaptive delay in the past (about 1.5
//    send intervals + measured jitter, 60..300 ms) between the two snapshots
//    around that time; if the next packet is late it extrapolates for at most
//    150 ms and then holds - no snapping back. Old bots that send a sequence
//    number instead of milliseconds are detected and handled by cadence
//    smoothing of arrival times.
//  * Walking animation. While on foot the ped gets the game's own
//    CTaskComplexGoToPointAndStandStill towards a point just ahead of it, with
//    walk/run/sprint chosen from its real speed, so the legs animate. The
//    position itself is still set every frame from the interpolation, so the
//    task only supplies the animation.
//  * Driver visible. The ped is no longer killed/hidden when its player gets
//    into a car: it is put into the driver seat with the game's own
//    CCarEnterExit::SetPedInCarDirect (sitting animation, inside the car), and
//    taken out again with CTaskSimpleCarSetPedOut when they get out. The same
//    ped is reused on foot and in cars.
//
// All new game addresses are in GameAddrs.h with Ghidra evidence and byte
// fingerprints; if any fingerprint does not match, the old behaviour is used.
namespace ao {

class RemotePedManager {
public:
    RemotePedManager();

    // --- network/polling thread -------------------------------------------
    void OnNetworkUpdate(const proto::PlayerState& state);
    void MarkDisconnected(uint32_t playerId);
    void SetLocalPosition(float x, float y, bool valid, int area = 0);
    // Call every poll-loop iteration: reports detected damage through the
    // callback (on this thread, so the network layer is only used from here)
    // and, only if the main-thread hook is not running, does the frame work.
    void Tick();
    void SetDamageDetectedCallback(std::function<void(uint32_t playerId, float healthDelta, float armourDelta)> cb);
    bool SpawnStandaloneVehicle(int32_t modelId, float x, float y, float z);

    // --- game main thread (MainThreadDispatch frame callback) -------------
    void FrameUpdate();

private:
    struct Snap {
        double t;              // local milliseconds on the interpolation timeline
        float  x, y, z, h;
        int    veh;
    };

    struct Pose {
        float x, y, z, h;
        float vx, vy, vz;
        float hr; // heading rate, rad/s
    };

    struct ParkedVehicle {
        CVehicle* vehicle = nullptr;
        int       model   = -1;
        unsigned long long since = 0;  // when it was left
        bool      inPlace = true;      // still standing where its driver left it
    };

    struct RemoteAvatar {
        CPed*     ped          = nullptr;
        CVehicle* vehicle      = nullptr;
        int       vehicleModel = -1;
        bool      pedInVehicle = false;

        std::deque<Snap> snaps;

        // timeline / clock sync
        bool     haveTick     = false;
        uint32_t lastTick     = 0;
        double   tickUnwrapped = 0.0;
        unsigned long long lastArrival = 0;
        double   sumArrival = 0.0, sumTick = 0.0;
        int      tickMode = 0;      // 0 = undecided, 1 = real ms, 2 = not ms
        bool     haveOffset = false;
        double   offset = 0.0;
        double   lastT = 0.0;
        double   gapEma = 50.0;
        double   jitterEma = 10.0;
        double   delayCur = -1.0;         // smoothed interpolation delay
        double   lastRenderT = 0.0;       // render time never goes backwards

        // authoritative values from the newest packet (health/armour are
        // reduced locally by damage we report, until the server answers)
        float health = 100.0f, armour = 0.0f;
        float healthNet = 100.0f;         // exactly what the server last said
        float lastKnownHealth = 100.0f, lastKnownArmour = 0.0f;
        bool  pedDead = false;            // ped killed because the server said so

        // ped physical reactions (2026-12-23)
        unsigned long long recoverUntil = 0;
        unsigned long long reactSince = 0;
        float lastHeading = 0.0f;

        // vehicle (2026-12-23)
        int   pendingModel = -1;          // waiting for this model to stream in
        unsigned long long pendingSince = 0;
        unsigned long long lastRequestMs = 0;
        bool  waitingVehicle = false;
        bool  vehPlaced = false;
        float ix = 0.0f, iy = 0.0f;       // PI controller integral

        // walking animation
        int      moveState = 0;           // 0 still, else kPedMove*
        float    speedEma = 0.0f;
        unsigned long long lastTaskMs = 0;
        unsigned long long lastFrameMs = 0;
    };

    struct Inbound {
        proto::PlayerState state;
        unsigned long long arrivalMs;
        bool               leave;
    };

    struct DamageOut {
        uint32_t id;
        float hp, ar;
    };

    void   ApplyState(const proto::PlayerState& st, unsigned long long arrivalMs, unsigned long long now);
    double TimelineTime(RemoteAvatar& a, uint32_t tickMs, unsigned long long arrivalMs);
    void   EnsureRepresentation(uint32_t id, RemoteAvatar& a, const proto::PlayerState& st,
                                unsigned long long now);
    void   Render(uint32_t id, RemoteAvatar& a, unsigned long long now);
    void   RenderVehicle(uint32_t id, RemoteAvatar& a, const Pose& p, double dtMs);
    void   Disconnect(uint32_t id);
    void   ReleaseEntities(RemoteAvatar& a, bool playDeath);

    CPed*     SpawnPed(const proto::PlayerState& state);
    CVehicle* SpawnVehicle(const proto::PlayerState& state);
    bool      PutPedInVehicle(RemoteAvatar& a);
    void      TakePedOutOfVehicle(RemoteAvatar& a);

    bool      ShouldMaterialize(const proto::PlayerState& s, unsigned long long now);
    void      ParkVehicle(CVehicle* v, int model);
    CVehicle* AcquireParkedVehicle(int model, float x, float y, bool anyModel);
    bool      HasParkedVehicle(int model) const;
    void      MaintainParkedVehicles(unsigned long long now);
    void      Rebalance(unsigned long long now);

    // queues shared with the polling thread
    std::mutex             m_inMutex;
    std::vector<Inbound>   m_inbox;
    float                  m_inLocalX = 0.0f, m_inLocalY = 0.0f;
    bool                   m_inLocalValid = false;
    int                    m_inLocalArea = 0;
    std::mutex             m_outMutex;
    std::vector<DamageOut> m_damageOut;
    std::mutex             m_frameMutex;   // one FrameUpdate at a time

    // owned by whichever thread holds m_frameMutex
    std::vector<ParkedVehicle> m_freeVehicles;
    int                        m_createdVehicles = 0;
    float                      m_localX = 0.0f, m_localY = 0.0f;
    bool                       m_haveLocal = false;
    int                        m_localArea = 0;   // local player's interior (CEntity::m_nAreaCode)
    unsigned long long         m_firstValidMs = 0;
    unsigned long long         m_lastSpawnMs = 0;
    unsigned long long         m_lastRebalanceMs = 0;
    unsigned long long         m_lastParkedMs = 0;
    std::unordered_map<uint32_t, RemoteAvatar> m_avatars;

    std::function<void(uint32_t, float, float)> m_damageDetectedCallback;
};

} // namespace ao
