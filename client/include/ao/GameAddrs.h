// Client-only (Windows). This deliberately lives under client/include, not
// shared/include: it uses SEH (__try/__except) and reads live process
// memory, neither of which belongs in the cross-platform client/server
// shared headers.
#pragma once
#include <cstdint>
#include <cstring>
#include <windows.h>

// ---------------------------------------------------------------------------
// Raw game addresses for the Rockstar Games Launcher (RGL) build of
// gta_sa.exe, found 2026-11-26 by static analysis (Ghidra) of the exact
// binary the user has installed, because that build is NOT one of the
// versions plugin-sdk (PLUGIN_SGV_10US / PLUGIN_SGV_STEAM) recognises.
//
// How we know it is the RGL build, not 1.0 US / old Steam:
//   - The exe contains the strings "RLAUNCHER" and "RLAUNCHER_HS", which only
//     exist in builds with Rockstar Games Launcher integration.
//   - Every address plugin-sdk's shared/Events.h and PlayerInfoSA.cpp (from
//     SilentPatch, see below) expect for 1.0 US either falls strictly inside
//     an unrelated instruction, or inside a completely unrelated function,
//     in this binary.
//
// How FindPlayerPed was found (verifiable independently in Ghidra):
//   1. plugin-sdk's own 1.0 US address for FindPlayerPed (0x56E210) and
//      CookiePLMonster/SilentPatch's open-source, multi-version-verified
//      PlayerInfoSA.cpp both point at the same conceptual function/region.
//   2. We listed functions in this exe by cross-reference count
//      (find_functions, sort_by=xref_count) and inspected the ones in the
//      same functional neighbourhood as the 1.0 address. FUN_0056e6b0
//      (517 xrefs) disassembles to exactly the textbook FindPlayerPed body:
//
//        MOV  EAX, [ESP+4]            ; playerID argument
//        TEST EAX, EAX
//        JGE  +7                      ; if (playerID >= 0) skip
//        MOVZX EAX, byte [0xB7F3F4]   ; EAX = PlayerInFocus
//        IMUL EAX, EAX, 0x190         ; EAX *= sizeof(CPlayerInfo)
//        MOV  EAX, [EAX + 0xB7F418]   ; EAX = Players[idx].m_pPed
//        RET
//
//      The 0x190 multiplier is not a guess: it is exactly sizeof(CPlayerInfo)
//      as independently asserted by plugin-sdk's VALIDATE_OFFSET machinery
//      AND by SilentPatch's `static_assert(sizeof(CPlayerInfo) == 0x190, ...)`
//      -- i.e. two independent open-source projects agree this struct size
//      is unchanged across every PC build of GTA SA, which is why this
//      70%-confidence-by-region candidate became a ~100%-confidence match.
//   3. Two separate, unrelated callers in this exe call this function with
//      `PUSH -1` immediately before `CALL 0x0056E6B0`, matching the universal
//      `FindPlayerPed(-1)` ("local player") calling pattern used everywhere
//      in the original game code.
//
// IMPORTANT - what is still NOT verified for this build:
//   - CGame::currArea (interior index). plugin-sdk hardcodes this as a
//     single, version-gated global that resolves to address 0 (a null
//     pointer dereference -> crash) for any version it doesn't recognise,
//     RGL included. We have NOT found the real address yet, so interior
//     tracking is disabled in LocalPlayer.cpp rather than risk a crash.
//     Finding it is a good next step if you want that feature back: it is a
//     single, very frequently read `int` global, so the same
//     "disassemble neighbouring functions / look for a short, hot accessor"
//     technique used above should work, or a byte-pattern (AOB) scan against
//     SilentPatch's source (which already supports RGL) if you enable
//     Ghidra script execution (GHIDRA_MCP_ALLOW_SCRIPTS=1) for a proper
//     wildcard memory search instead of manual disassembly.
//   - The four plugin-sdk Events (gameProcessEvent, drawingEvent,
//     initGameEvent, shutdownRwEvent). These patch a specific CALL
//     instruction inside specific, unrelated game functions, and finding
//     them reliably needs the same kind of binary-specific investigation.
//     Main.cpp below replaces them with a plain polling thread instead of
//     hooking the game's own per-frame tick, which avoids needing these
//     addresses at all, at the cost of the on-screen F9 overlay (that part
//     specifically needs a safe "once per rendered frame, on the game's own
//     thread" hook, which a polling thread on its own thread cannot safely
//     provide -- CFont/RenderWare calls from the wrong thread are a crash
//     risk, not a cosmetic issue).
//
// Re-verify before trusting any of this after a game update: Rockstar
// updates the RGL build occasionally, and these addresses are only valid for
// the exact gta_sa.exe you had loaded in Ghidra on 2026-11-26. AoVerifyGameAddresses()
// below does a byte-for-byte check at runtime and disables the plugin
// instead of reading wrong memory if the binary has changed.
// ---------------------------------------------------------------------------

namespace ao {

constexpr std::uintptr_t kAddr_FindPlayerPed_RGL = 0x0056E6B0;

// ---------------------------------------------------------------------------
// CPopulation::AddPed, found 2026-11-26. This was previously suspended as
// "likely infeasible" (see docs/MEMORY.md, 2026-11-26 entry) under the theory
// that profile-guided optimisation (PGO) had split this function across many
// small, disconnected pieces that Ghidra's auto-analysis would never
// recombine into one function, the way 0x612b40-0x6137b0 looked at first
// glance. That theory was WRONG: the real cause was simply that an earlier
// pass probed the wrong sub-address inside that gap region, which does in
// fact contain several small, previously-unanalysed functions -- AddPed
// itself is one single, contiguous, ordinary function, just like
// FindPlayerPed above.
//
// How it was found and cross-verified (all independently checked, nothing
// guessed):
//   1. gta-reversed (github.com/gta-reversed/gta-reversed,
//      source/game_sa/Population.cpp) gives the exact 1.0 US address,
//      0x612710, for CPopulation::AddPed -- right before the gap region
//      above, which is the first clue this build's copy lives nearby.
//   2. Ghidra's create_function on 0x612f36 (the first real instruction
//      after a small preceding stub + NOP padding at 0x612f24-0x612f35)
//      produced a clean, 1380-byte function with a single entry and a
//      single set of exits -- not the scattered mess PGO-splitting would
//      produce.
//   3. The decompiled body matches the 1.0 US source
//      (CPopulation::AddPed in Population.cpp) point for point:
//        - thunk_FUN_014f0e20(0x79c)  -> operator new(sizeof(CPed)=0x79C),
//          the same CPed size already independently verified in
//          docs/MEMORY.md.
//        - the literal constant 0x61a9 (=25001 decimal) appears exactly
//          where the 1.0 source calls
//          GiveAndSetPedWeapon(ped, wtype, /*ammo=*/25001).
//        - a call to FUN_0056e6b0(0xffffffff) is a call to the
//          FindPlayerPed address above with playerId=-1, matching the 1.0
//          source's CHEAT_SLUT_MAGNET branch, which calls FindPlayerPed().
//        - FUN_00439b00(0,0,0) matches SetOrientation(0,0,0).
//        - FUN_005636c0(iVar5) matches CWorld::Add(ped).
//        - a final `if ((char)param_4 != '\0') { ... }` matches the 1.0
//          source's `if (!makeWander) return ped;` (same check, inverted).
//   4. plugin-sdk's own pattern for calling AddPed on 1.0 US
//      (plugin_sa/game_sa/CPopulation.cpp:238-241) confirms the exact
//      calling convention this project relies on:
//        __cdecl, 4 args: (ePedType pedType, unsigned int modelIndex,
//        CVector const& posn, bool makeWander), returns CPed*.
//      Only the address differs between 1.0 US (0x612710) and this RGL
//      build (0x612f36) -- the ABI is identical, which is why it is safe to
//      call through a raw function pointer the same way FindPlayerPed is
//      called above, without needing plugin-sdk's own (wrong-for-this-exe)
//      wrapper.
//
// IMPORTANT - why this is riskier than FindPlayerPed above:
//   FindPlayerPed only *reads* an existing pointer. AddPed *allocates and
//   inserts* a brand-new CPed into the game's own global ped pool
//   (CPools::ms_pPedPool) and world-sector lists (CWorld::Add). There is no
//   verified-safe "call once per frame, on the game's own main thread" hook
//   for this build (see the Events note below), so this is called from our
//   background polling thread instead. That is a materially bigger risk
//   than reading memory from a background thread (already done elsewhere in
//   this project): if the game's own main thread is concurrently iterating
//   the same pool/world-sector lists while we insert into them, that is a
//   genuine data race, not just a "stale read" risk, and a crash under some
//   timings is possible. This is disclosed to the user, not hidden, and
//   RemotePeds.cpp keeps the window as short as possible (SEH-guarded,
//   single call per spawn, no retries on failure).
constexpr std::uintptr_t kAddr_AddPed_RGL = 0x00612F36;

// The first 29 bytes of the verified AddPed entry point (the SEH-frame
// prologue + the start of the pedType switch), used the same way as
// VerifyFindPlayerPedFingerprint above: refuse to call into this address if
// a future game update has changed what is there.
inline bool VerifyAddPedFingerprint() {
    static const unsigned char kExpected[29] = {
        0x6A, 0xFF,                               // PUSH -1 (SEH prev-record sentinel)
        0x68, 0xF8, 0xF6, 0x83, 0x00,              // PUSH 0x0083F6F8 (SEH __except filter)
        0x50,                                     // PUSH EAX
        0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00,  // MOV FS:[0],ESP (install SEH frame)
        0x83, 0xEC, 0x30,                          // SUB ESP,0x30
        0x53,                                     // PUSH EBX
        0x8B, 0x5C, 0x24, 0x44,                    // MOV EBX,[ESP+0x44]  (pedType arg)
        0x8D, 0x43, 0xFC,                          // LEA EAX,[EBX-4]
        0x83, 0xF8, 0x1B                           // CMP EAX,0x1B (switch range check)
    };

    __try {
        return std::memcmp(
            reinterpret_cast<const void*>(kAddr_AddPed_RGL),
            kExpected, sizeof(kExpected)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// CCarCtrl::CreateCarForScript, found 2026-11-26 (same session as AddPed
// above) for step 3's "vehicle sync" - needed so a remote player who is
// driving shows up as an actual moving vehicle, not a ped floating at the
// car's position. Found with the same xref-based technique the AddPed
// writeup above recommends for next time: FindFunctions/get_functions on the
// already-verified RGL `CWorld::Add` address (kept internally as
// FUN_005636c0, decompiled address 0x5636C0) returned every caller that adds
// an entity to the world; CreateCarForScript was one of 49 (every entity
// type - objects, peds, vehicles - funnels through CWorld::Add, so most of
// the 49 are unrelated). It stood out immediately both by being close to the
// 1.0 US address (1.0: 0x431F80, RGL: 0x432000 - the small 0x80 delta is the
// biggest clue this build's copy sits almost exactly in the same place) and
// by its decompiled body.
//
// How it was cross-verified, all independently checked, nothing guessed:
//   1. gta-reversed (source/game_sa/CarCtrl.cpp,
//      `CVehicle* CCarCtrl::CreateCarForScript(int32 modelId, CVector posn,
//      bool doMissionCleanup)`) gives the full 1.0 US source to compare
//      against.
//   2. The decompiled body matches it point for point:
//        - a call to a `CModelInfo::IsBoatModel`-shaped function decides
//          between two parallel branches (boat vs normal vehicle), exactly
//          like the 1.0 source's `if (CModelInfo::IsBoatModel(modelid))`.
//        - the literal float bit-pattern 0x41500000 (=13.0f) is written into
//          the autopilot-speed field in the non-boat branch, and the literal
//          byte 0xD (=13 decimal) right after it - matching the 1.0 source's
//          `vehicle->m_autoPilot.m_speed = 13.0F;
//          vehicle->m_autoPilot.SetCruiseSpeed(13);` exactly.
//        - the boat branch instead writes 0x41a00000 (=20.0f) and the byte
//          0x14 (=20 decimal), matching `boat->m_autoPilot.m_speed = 20.0F;
//          ...SetCruiseSpeed(20);` exactly - two independent float+byte
//          constant pairs, in two different branches, both exact matches.
//        - both branches call FUN_005636c0 (the already-verified CWorld::Add
//          address) on the freshly built vehicle, matching `CWorld::Add(...)`
//          in both the 1.0 source's boat and non-boat paths.
//   3. plugin-sdk's own 1.0 US declaration
//      (plugin_sa/game_sa/CCarCtrl.h:49) confirms the exact signature this
//      project relies on: __cdecl, 5 stack slots -
//      (int modelid, CVector posn /* BY VALUE, i.e. 3 separate float stack
//      args - not a reference like AddPed's CVector const& */,
//      unsigned char MissionCleanUpFlag), returns CVehicle*. The decompiled
//      RGL function takes exactly 5 parameters in exactly this shape
//      (int, float, float, float, char), confirming the by-value CVector
//      passing convention carried over unchanged from 1.0 US.
//
// Same risk profile as AddPed above: this allocates into and mutates the
// game's own global vehicle pool / world-sector lists from our background
// polling thread, with no verified-safe main-thread hook to do it on
// instead. See client/src/RemotePeds.h for how this project handles that.
constexpr std::uintptr_t kAddr_CreateCarForScript_RGL = 0x00432000;

// The first 40 bytes of the verified CreateCarForScript entry point (the
// SEH-frame prologue + the start of the IsBoatModel check), used the same
// way as the fingerprints above: refuse to call into this address if a
// future game update has changed what is there.
inline bool VerifyCreateCarForScriptFingerprint() {
    static const unsigned char kExpected[40] = {
        0x6A, 0xFF,                               // PUSH -1 (SEH prev-record sentinel)
        0x68, 0xAB, 0x7D, 0x83, 0x00,              // PUSH 0x00837DAB (SEH __except filter)
        0x64, 0xA1, 0x00, 0x00, 0x00, 0x00,        // MOV EAX,FS:[0]
        0x50,                                     // PUSH EAX
        0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00,  // MOV FS:[0],ESP (install SEH frame)
        0x51,                                     // PUSH ECX
        0x53,                                     // PUSH EBX
        0x56,                                     // PUSH ESI
        0x8B, 0x74, 0x24, 0x1C,                    // MOV ESI,[ESP+0x1C] (modelid arg)
        0x57,                                     // PUSH EDI
        0x56,                                     // PUSH ESI
        0xE8, 0xCD, 0x3A, 0x09, 0x00,              // CALL <IsBoatModel-shaped function>
        0x83, 0xC4, 0x04,                          // ADD ESP,0x4
        0x84, 0xC0                                 // TEST AL,AL
    };

    __try {
        return std::memcmp(
            reinterpret_cast<const void*>(kAddr_CreateCarForScript_RGL),
            kExpected, sizeof(kExpected)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// CPlaceable::SetHeading, found 2026-11-27 for item 2 ("real orientation"):
// writing CPed::m_fHeadingCurrent directly (what RemotePeds.cpp did before
// this) only feeds the ped's own AI heading-blend logic - it does NOT touch
// the actual rotation matrix the game renders, so a remote ped/vehicle was
// positioned correctly but never visibly turned to face the right way. This
// is the real fix: CPlaceable::SetHeading rewrites the entity's rotation
// matrix directly (via CMatrix::SetRotateZOnly), which IS what gets drawn.
//
// How it was found - starting from a clue already in hand, not a blind
// search: the AddPed writeup above (see its "point for point" match list)
// already noted a call `FUN_00439b00(0,0,0)` matching `SetOrientation(0,0,0)`
// in the 1.0 US source. That alone made 0x439b00 a strong candidate for
// CPlaceable::SetOrientation, confirmed here by decompiling it in full and
// comparing point for point against gta-reversed
// (source/game_sa/Entity/Placeable.cpp):
//   - reads an int at object-offset 0x14 and branches on whether it is zero
//     -- exactly m_matrix's offset, independently confirmed by plugin-sdk's
//     own `VALIDATE_OFFSET(CPlaceable, m_matrix, 0x14)`.
//   - the zero branch writes the third argument (z) to offset 0x10 and
//     returns, matching `m_placement.m_fHeading = z; return;` exactly (the
//     1.0 source's early-out for an entity with no allocated matrix).
//   - the non-zero branch saves the three floats at matrix-offset
//     0x30/0x34/0x38 (the matrix's position row), calls a helper, then adds
//     those saved floats back - matching `CVector vecPos =
//     m_matrix->GetPosition(); m_matrix->SetRotate(x,y,z);
//     m_matrix->GetPosition() += vecPos;` exactly (save position, rotate
//     resets it, restore position).
//
// gta-reversed's 1.0 US address for SetOrientation is 0x439A80 - an 0x80
// delta from this RGL build's 0x439b00, the SAME delta already seen between
// 1.0 US and RGL for CreateCarForScript above. That shared delta was the tip
// that `0x80` might be a reliable offset for this whole neighbourhood of the
// binary, which is exactly how SetHeading below was found next.
//
// CPlaceable::SetHeading (1.0 US: 0x43E0C0, source: `if (m_matrix)
// m_matrix->SetRotateZOnly(heading); else m_placement.m_fHeading =
// heading;`) was checked at the same +0x80 delta - 0x43E140 - and decompiled
// to EXACTLY that shape: reads the same offset-0x14 field, the zero branch
// writes to the same offset-0x10 field, and the non-zero branch is a single
// tail call (`JMP`, not `CALL` - the compiler turned it into a jump because
// nothing runs after it) into another small function. That callee was
// decompiled too and is an exact textbook `CMatrix::SetRotateZOnly`: it
// computes a single cos/sin pair and writes a pure Z-axis rotation (right =
// (cos,sin,0), up = (-sin,cos,0), at untouched/identity-ish), zeroing the
// cross terms - precisely the "rotate around up/Z only, ignore pitch/roll"
// math SetRotateZOnly is named for, and distinct from SetOrientation's
// general 3-axis SetRotate above.
//
// Why SetHeading, not SetOrientation, is used in RemotePeds.cpp: this
// project only ever tracks a single `headingRad` float per remote player
// (see PlayerState in shared/include/ao/Protocol.h) - there is no pitch/roll
// to send over the network in the first place, so SetHeading's simpler,
// cheaper single-angle rotation is the correct function to call, not a
// mismatch-covering workaround.
//
// Why this works for BOTH remote peds and vehicles with the same function
// pointer: plugin-sdk's class hierarchy (CPed : CPhysical : CEntity :
// CPlaceable, and CVehicle : CPhysical : CEntity : CPlaceable) is single,
// non-virtual-base inheritance the whole way down for both - no multiple
// inheritance, so the CPlaceable sub-object sits at object offset 0 in
// every derived class, same as it does for CPed. A CPed* and a CVehicle*
// are therefore both valid "this" pointers for this __thiscall function
// without any pointer adjustment, which is also why this single address
// removes the vehicle-heading limitation noted in RGL_COMPAT_NOTES.md at
// the same time as the ped one, instead of needing a second address.
constexpr std::uintptr_t kAddr_SetHeading_RGL = 0x0043E140;

// The full 24 bytes of this function (it really is this short - see the
// evidence chain above), used the same way as the other fingerprints: if a
// future game update changes what is at this address, refuse to call it.
inline bool VerifySetHeadingFingerprint() {
    static const unsigned char kExpected[24] = {
        0x8B, 0xC1,                                // MOV EAX,ECX
        0x8B, 0x48, 0x14,                          // MOV ECX,[EAX+0x14] (m_matrix)
        0x85, 0xC9,                                // TEST ECX,ECX
        0x74, 0x05,                                // JZ +5
        0xE9, 0xA2, 0xD6, 0x15, 0x00,              // JMP CMatrix::SetRotateZOnly (tail call)
        0x8B, 0x4C, 0x24, 0x04,                    // MOV ECX,[ESP+4] (heading arg)
        0x89, 0x48, 0x10,                          // MOV [EAX+0x10],ECX (m_placement.m_fHeading)
        0xC2, 0x04, 0x00                           // RET 4
    };

    __try {
        return std::memcmp(
            reinterpret_cast<const void*>(kAddr_SetHeading_RGL),
            kExpected, sizeof(kExpected)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The exact 28 bytes of FUN_0056E6B0 in the analysed binary, used as a
// runtime fingerprint so a future game update can't make us read/call into
// whatever ends up at this address after a patch.
inline bool VerifyFindPlayerPedFingerprint() {
    static const unsigned char kExpected[28] = {
        0x8B, 0x44, 0x24, 0x04,                   // MOV EAX,[ESP+4]
        0x85, 0xC0,                               // TEST EAX,EAX
        0x7D, 0x07,                               // JGE +7
        0x0F, 0xB6, 0x05, 0xF4, 0xF3, 0xB7, 0x00,  // MOVZX EAX,byte [0xB7F3F4]
        0x69, 0xC0, 0x90, 0x01, 0x00, 0x00,        // IMUL EAX,EAX,0x190
        0x8B, 0x80, 0x18, 0xF4, 0xB7, 0x00,        // MOV EAX,[EAX+0xB7F418]
        0xC3                                       // RET
    };

    __try {
        return std::memcmp(
            reinterpret_cast<const void*>(kAddr_FindPlayerPed_RGL),
            kExpected, sizeof(kExpected)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Unmapped/changed memory (e.g. a different exe entirely) - treat as
        // "not verified" rather than letting a structured exception escape.
        return false;
    }
}

// ---------------------------------------------------------------------------
// THE INVISIBLE VEHICLE/WEAPON FIX (found 2026-11-28, same session as the
// deep-dive documented in docs/MEMORY.md's "deep-dive results on invisible
// vehicle/weapon" entry).
//
// Root cause, now fully confirmed: CreateCarForScript_RGL (0x432000, above)
// itself calls a HasModelLoaded-shaped check (see below) and, when the model
// ISN'T loaded, takes a documented fallback branch that still returns a
// vehicle pointer -- but one whose render data was never streamed in, which
// is exactly "invisible". Normal game scripts/opcodes never hit this branch
// because the SCM interpreter's own CREATE_CAR handler always does
// `request_model` + poll `has_model_loaded` first. This project's direct
// memory-write spawn path (SpawnVehicle/SpawnStandaloneVehicle/GiveWeapon)
// never did that, which is the bug. Weapons have the identical problem for a
// different reason: GiveWeapon() below never calls any native "give weapon"
// function at all (see LocalPlayer.cpp), so nothing ever requests the
// weapon's hold/pickup model either.
//
// CStreaming::HasModelLoaded-equivalent, found by chasing the ONE verified
// call CreateCarForScript_RGL makes into the "virtualized" indirect-jump
// layer (see docs/MEMORY.md): the call site `CALL gta_sa.exe+C5AF0` inside
// CreateCarForScript_RGL's decompile (`cVar2 = FUN_004c5af0(param_1); if
// (cVar2 == '\0') { /* fallback/placeholder path */ } else { /* real
// CPool::New + constructor path */ }`) is that fallback-vs-real switch,
// confirmed with a live Cheat Engine session on the user's own machine (not
// guessed): the function is an 11-byte stub (`PUSH ESI; MOV ESI,[ESP+8]; JMP
// dword ptr [indirect pointer]`) whose live-resolved target was read back
// and decompiled, revealing a clean, ordinary function: reads the model-info
// pointer for model id ESI from the game's model-info-pointer array, calls a
// virtual method on it, and checks a state field (offset 0x3c on that
// pointed-to object) against the value that means "fully loaded" -- the
// EXACT semantics HasModelLoaded needs, independent of knowing that field's
// real C++ name.
constexpr std::uintptr_t kAddr_HasModelLoaded_RGL = 0x004C5AF0;

// The full 11 bytes of this function (it really is this short - a thin
// indirect-jump stub, see above), used the same way as every other
// fingerprint here: refuse to call into this address if a future game update
// has changed what is there.
inline bool VerifyHasModelLoadedFingerprint() {
    static const unsigned char kExpected[11] = {
        0x56,                                      // PUSH ESI
        0x8B, 0x74, 0x24, 0x08,                    // MOV ESI,[ESP+8] (modelId arg)
        0xFF, 0x25, 0x24, 0x9B, 0x4B, 0x01          // JMP dword ptr [0x014B9B24] (indirect)
    };

    __try {
        return std::memcmp(
            reinterpret_cast<const void*>(kAddr_HasModelLoaded_RGL),
            kExpected, sizeof(kExpected)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// CStreaming::RequestModel(int32 modelId, int32 streamingFlags), found via
// gta-reversed (github.com/gta-reversed/gta-reversed-modern,
// source/game_sa/Streaming.cpp: `RH_ScopedInstall(RequestModel, 0x4087E0);`,
// 1.0 US address). That 1.0 US address itself is NOT directly callable here
// (same "jump-threaded"/junk-prologue obfuscation as everywhere else in this
// RGL build - 0x4087E0 in our binary disassembles to an unrelated
// loop-counter tail, not a function entry), so the real entry was located the
// same way CreateCarForScript_RGL's exact boundary was found earlier
// (disassemble forward past the junk/RET/NOP padding to the next clean
// prologue) and confirmed independently by argument-marshalling, not by
// trusting the 1.0 US number:
//   PUSH EBX; MOV EBX,[ESP+0xC]   -> EBX = arg2 (streamingFlags)
//   PUSH EBP; MOV EBP,[ESP+0xC]   -> EBP = arg1 (modelId)         (after both
//                                      pushes, [ESP+0xC] is the original
//                                      [ESP+4], i.e. the FIRST stack arg)
//   PUSH ESI; PUSH EDI
//   LEA EDI,[EBP+EBP*4]; SHL EDI,2  -> EDI = modelId * 20
//   JMP dword ptr [indirect pointer]  (continues into the same
//                                      virtualized-dispatch layer as
//                                      everything else in this build)
// The "* 20" is the tell: gta-reversed's CStreaming::ms_aInfoForModel is
// `std::array<CStreamingInfo, 26316>` and CStreamingInfo is a 20-byte struct
// (StreamingInfo.h) - i.e. this is unmistakably "index the per-model
// streaming-info array by modelId", exactly RequestModel's job, with the two
// arguments landing in exactly the (modelId, flags) order gta-reversed's
// signature says they should.
//
// Cross-checked against real, working game code, not just structural
// inference: gta-reversed's own Cheat.cpp uses the EXACT pattern this project
// now uses too -
//   CStreaming::RequestModel(MODEL_KATANA, STREAMING_GAME_REQUIRED);
//   CStreaming::LoadAllRequestedModels(false);
//   player->GiveWeapon(WEAPON_KATANA, 0, true);
// - for the katana/parachute cheats, i.e. this is the game's own, intended
// recipe for "make a model usable right now," not a workaround invented for
// this project. RequestAndWaitForModel() below reimplements the same intent
// (request, then block until ready) as a poll loop against
// HasModelLoaded_RGL instead of calling LoadAllRequestedModels directly,
// because LoadAllRequestedModels's own real-entry address was NOT
// independently re-derived/fingerprinted the way this one was (the 1.0 US
// address landed on a suspicious `MOV ES,...` segment-register instruction in
// this binary, a strong sign of the same junk-prologue shift seen elsewhere,
// but time ran out verifying exactly where the real entry is) - polling the
// already-fully-verified HasModelLoaded_RGL is the safe subset of the same
// idea.
constexpr std::uintptr_t kAddr_RequestModel_RGL = 0x00408810;

// The first 25 bytes of the verified RequestModel entry point (the
// argument-marshalling prologue + indirect dispatch jump), used the same way
// as every other fingerprint here.
inline bool VerifyRequestModelFingerprint() {
    static const unsigned char kExpected[25] = {
        0x53,                                      // PUSH EBX
        0x8B, 0x5C, 0x24, 0x0C,                    // MOV EBX,[ESP+0xC] (flags arg)
        0x55,                                      // PUSH EBP
        0x8B, 0x6C, 0x24, 0x0C,                    // MOV EBP,[ESP+0xC] (modelId arg)
        0x56,                                      // PUSH ESI
        0x57,                                      // PUSH EDI
        0x8D, 0x7C, 0xAD, 0x00,                    // LEA EDI,[EBP+EBP*4]
        0xC1, 0xE7, 0x02,                          // SHL EDI,2 (EDI = modelId*20)
        0xFF, 0x25, 0x10, 0x9B, 0x4B, 0x01          // JMP dword ptr [0x014B9B10] (indirect)
    };

    __try {
        return std::memcmp(
            reinterpret_cast<const void*>(kAddr_RequestModel_RGL),
            kExpected, sizeof(kExpected)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// STREAMING_GAME_REQUIRED (gta-reversed StreamingInfo.h eStreamingFlags).
// Public, stable game-content flag value (not a reverse-engineered address),
// same category as the weapon model IDs in LocalPlayer.cpp. Chosen (rather
// than STREAMING_DEFAULT = 0) to match the real game's own cheat-code idiom
// exactly (see the long comment above) - it marks the request as "needed by
// the game/session", which keeps the model from being evicted again the
// instant it's used, the same guarantee a script's own 0247 request gets.
constexpr int kStreamingGameRequired = 0x2;

// Request a model and block (polling HasModelLoaded_RGL, NOT suspending any
// other thread - see RemotePeds.cpp's SpawnVehicle for why suspending threads
// around anything that needs CStreaming to keep running is a deadlock, not a
// safety improvement) until it reports loaded, or until timeoutMs elapses.
// Returns true if the model was confirmed loaded before giving up.
//
// This is deliberately called BEFORE CreateCarForScript_RGL / the direct
// weapon-slot write, never instead of them - it only makes sure the asset is
// actually resident first, exactly as a normal game script's
// 0247/0248 opcode pair would, so the native creation path takes its real
// (not fallback/placeholder) branch.
inline bool RequestAndWaitForModel(int modelId, unsigned timeoutMs = 2000) {
    if (!VerifyRequestModelFingerprint() || !VerifyHasModelLoadedFingerprint()) {
        return false;
    }

    using RequestModelFn   = void(__cdecl*)(int, int);
    using HasModelLoadedFn = unsigned char(__cdecl*)(int);

    auto requestFn    = reinterpret_cast<RequestModelFn>(kAddr_RequestModel_RGL);
    auto hasLoadedFn   = reinterpret_cast<HasModelLoadedFn>(kAddr_HasModelLoaded_RGL);

    __try {
        requestFn(modelId, kStreamingGameRequired);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    const DWORD start = GetTickCount();
    for (;;) {
        bool loaded = false;
        __try {
            loaded = hasLoadedFn(modelId) != 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        if (loaded) return true;

        if (GetTickCount() - start >= timeoutMs) {
            return false; // Gave up - caller decides whether to proceed anyway.
        }
        Sleep(5); // Let the game's own streaming thread make progress.
    }
}

// ---------------------------------------------------------------------------
// 2026-12-22: REMOTE DRIVER VISIBLE IN THE CAR + NATURAL WALKING.
//
// Found with Ghidra in this exact RGL gta_sa.exe (sha256 cd885d84...). The
// method: CTask::GetTaskType() of every task is a 6-byte "mov eax,<type>; ret"
// whose address sits in that task's vtable, so the vtable of a known task type
// can be found by value, and from the vtable its constructor/destructor/
// ProcessPed. Then the callers of those were checked against gta-reversed.
//
//  * CCarEnterExit::SetPedInCarDirect(CPed*, CVehicle*, int seat, bool driver)
//    __cdecl, 0x00650AA0 (1.0 US: 0x650280). Evidence: its body constructs the
//    task whose GetTaskType returns 812 (CTaskSimpleCarSetPedInAsDriver, ctor
//    0x647900, layout +0x10 vehicle/+0x14 utility/+0x18..0x1A flags exactly as
//    gta-reversed), sets m_bWarpingInToCar (+0x18) = 1, calls that task's own
//    ProcessPed (vtable slot 7 = 0x64C170) on arg1, then
//    "new(0x24) CTaskComplexCarDrive" and CTaskManager::SetTask(task, 3) on
//    [arg1+0x47C]+4 (CPed::m_pIntelligence -> task manager), and finally the
//    task dtor 0x647990. That is gta-reversed's SetPedInCarDirect line for line.
//    The first 6 bytes are this build's obfuscation stub (jmp [0x14B9D78]).
//
//  * CTaskSimpleCarSetPedOut (GetTaskType 816, vtable 0x0086FEF0):
//      ctor  __thiscall(CVehicle*, int targetDoor, bool switchOffEngine) 0x006480D0
//            (ret 0Ch; fields +8 vehicle, +0xC door, +0x10..+0x15 flags)
//      ProcessPed __thiscall(CPed*)  0x00648530  (vtable slot 7)
//      dtor  __thiscall()            0x00648170
//    Used exactly like the game's own "warp char from car" script handler
//    (0x47A9xx): ctor -> ProcessPed(ped) -> dtor, then set the ped position.
//
//  * CTaskComplexGoToPointAndStandStill (GetTaskType 903, vtable 0x00870DE0)
//      ctor __thiscall(int moveState, const CVector& target, float radius,
//                      float moveStateRadius, bool overshoot, bool stopExactly)
//      0x00668940, ret 18h, size 0x28 (the derived "Timed" task's ctor at
//      0x668E00 calls it with exactly these six arguments and then writes its
//      own fields from +0x28 on).
//  * CTask::operator new(size)  __cdecl 0x0061ADC0 (task pool allocator - the
//    one SetPedInCarDirect above uses for its 0x24-byte task).
//  * CTaskManager::SetTask(CTask*, int slot, bool) __thiscall 0x00682310.
//
// Every one of these is fingerprinted below; a mismatch disables the feature
// (the old behaviour is used instead), it never calls into unknown code.
// ---------------------------------------------------------------------------
constexpr std::uintptr_t kAddr_SetPedInCarDirect_RGL = 0x00650AA0;
constexpr std::uintptr_t kAddr_SetPedOutCtor_RGL     = 0x006480D0;
constexpr std::uintptr_t kAddr_SetPedOutProcess_RGL  = 0x00648530;
constexpr std::uintptr_t kAddr_SetPedOutDtor_RGL     = 0x00648170;
constexpr std::uintptr_t kAddr_GoToPointCtor_RGL     = 0x00668940;
constexpr std::uintptr_t kAddr_TaskNew_RGL           = 0x0061ADC0;
constexpr std::uintptr_t kAddr_TaskManagerSetTask_RGL= 0x00682310;

constexpr int kOffPedIntelligence   = 0x47C; // CPed::m_pIntelligence (confirmed in 0x650AA0)
constexpr int kTaskSlotPrimary      = 3;     // TASK_PRIMARY_PRIMARY (as SetPedInCarDirect uses)
constexpr int kTargetDoorDriver     = 10;    // TARGET_DOOR_FRONT_LEFT
constexpr int kPedMoveWalk          = 4;     // PEDMOVE_WALK
constexpr int kPedMoveRun           = 6;     // PEDMOVE_RUN
constexpr int kPedMoveSprint        = 7;     // PEDMOVE_SPRINT
constexpr unsigned kGoToTaskSize    = 0x28;

inline bool MatchCodeBytes(std::uintptr_t addr, const unsigned char* expected, std::size_t n) {
    __try {
        return std::memcmp(reinterpret_cast<const void*>(addr), expected, n) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool VerifyCarSeatFingerprints() {
    static int cached = -1;
    if (cached >= 0) return cached == 1;
    static const unsigned char kInCar[] = {0xFF,0x25,0x78,0x9D,0x4B,0x01, 0x6A,0xFF, 0x68,0x26,0x3B,0x84,0x00, 0x50, 0x8A,0x44,0x24,0x1C};
    static const unsigned char kOutCtor[] = {0x6A,0xFF, 0xE9,0xAF,0x13,0xE6,0xFF, 0x64,0xA1,0x00,0x00,0x00,0x00};
    static const unsigned char kOutProc[] = {0xFF,0x25,0x7C,0x9D,0x4B,0x01, 0x6A,0xFF, 0x68,0xE6,0x30,0x84,0x00, 0x50};
    static const unsigned char kOutDtor[] = {0x6A,0xFF, 0x68,0xB8,0x30,0x84,0x00, 0x64,0xA1,0x00,0x00,0x00,0x00};
    const bool ok = MatchCodeBytes(kAddr_SetPedInCarDirect_RGL, kInCar, sizeof(kInCar)) &&
                    MatchCodeBytes(kAddr_SetPedOutCtor_RGL, kOutCtor, sizeof(kOutCtor)) &&
                    MatchCodeBytes(kAddr_SetPedOutProcess_RGL, kOutProc, sizeof(kOutProc)) &&
                    MatchCodeBytes(kAddr_SetPedOutDtor_RGL, kOutDtor, sizeof(kOutDtor));
    cached = ok ? 1 : 0;
    return ok;
}

inline bool VerifyWalkTaskFingerprints() {
    static int cached = -1;
    if (cached >= 0) return cached == 1;
    static const unsigned char kGoTo[] = {0x53,0x55,0x56,0x57, 0x8B,0xF1, 0xE8,0x85,0x22,0xFB,0xFF};
    static const unsigned char kNew[]  = {0x8B,0x0D,0x28,0x6B,0xB7,0x00, 0xE9,0x55,0xFF,0xFF,0xFF};
    static const unsigned char kSet[]  = {0x53, 0x8B,0x5C,0x24,0x08, 0x85,0xDB, 0x56, 0x57, 0x8B,0x7C,0x24,0x14, 0x8B,0xF1};
    const bool ok = MatchCodeBytes(kAddr_GoToPointCtor_RGL, kGoTo, sizeof(kGoTo)) &&
                    MatchCodeBytes(kAddr_TaskNew_RGL, kNew, sizeof(kNew)) &&
                    MatchCodeBytes(kAddr_TaskManagerSetTask_RGL, kSet, sizeof(kSet));
    cached = ok ? 1 : 0;
    return ok;
}

} // namespace ao
