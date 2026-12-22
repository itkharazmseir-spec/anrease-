#pragma once

// Runs small jobs (AddPed / CreateCarForScript) on the game's OWN main thread.
//
// Why (2026-12-11): the plugin used to create peds/vehicles from its background
// polling thread and "protect" the call by suspending every other thread
// (AllThreadsSuspendGuard). That can still freeze or corrupt the game if the
// main thread is suspended in the middle of touching a pool or holding the
// heap lock - the intermittent crash seen when several players join at once.
//
// This header hooks the host executable's import of user32!PeekMessageA, which
// the game's main loop calls once per iteration on the main thread, between
// frames. After calling the real PeekMessageA the hook runs at most ONE queued
// job. No game address, no code patching: only the exe's own import table slot
// is replaced (the same technique every IAT hook uses).
//
// If installation fails, or the main thread stops calling PeekMessageA
// (loading screen, minimised window), Active() returns false and the caller
// falls back to the old suspend-all-threads path.

#include <cstdint>
#include <cstring>
#include <windows.h>

namespace ao {

class MainThreadDispatch {
public:
    // Idempotent. Returns true when the import slot was hooked.
    static bool Install() {
        State& s = St();
        if (s.installed) return true;

        HMODULE user32 = GetModuleHandleA("user32.dll");
        if (!user32) return false;
        FARPROC target = GetProcAddress(user32, "PeekMessageA");
        if (!target) return false;

        InitializeCriticalSection(&s.cs);

        BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));
        if (!base) return false;
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return false;

        const int patched = PatchImports(base, dir.VirtualAddress, reinterpret_cast<std::uintptr_t>(target));
        if (patched > 0) s.installed = true;
        return s.installed;
    }

    // True while the hook is installed AND the main thread called it recently.
    static bool Active() {
        State& s = St();
        return s.installed && s.mainTid != 0 &&
               (GetTickCount() - s.lastHookTick) < 1500u;
    }

    // Runs fn(ctx) on the main thread and waits for it. Returns true if it ran
    // (and did not fault). Returns false on timeout/not installed; in that case
    // fn is guaranteed NOT to be running or to run later.
    static bool RunBlocking(void (*fn)(void*), void* ctx, DWORD timeoutMs) {
        State& s = St();
        if (!s.installed) return false;
        if (GetCurrentThreadId() == s.mainTid) {
            fn(ctx);
            return true;
        }

        Job job;
        job.fn = fn;
        job.ctx = ctx;
        job.state = 0;
        job.failed = 0;
        job.done = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (!job.done) return false;

        EnterCriticalSection(&s.cs);
        if (s.count >= kQueueSize) {
            LeaveCriticalSection(&s.cs);
            CloseHandle(job.done);
            return false;
        }
        s.queue[s.count++] = &job;
        LeaveCriticalSection(&s.cs);

        if (WaitForSingleObject(job.done, timeoutMs) != WAIT_OBJECT_0) {
            bool removed = false;
            EnterCriticalSection(&s.cs);
            for (int i = 0; i < s.count; ++i) {
                if (s.queue[i] == &job) {
                    for (int k = i; k + 1 < s.count; ++k) s.queue[k] = s.queue[k + 1];
                    --s.count;
                    removed = true;
                    break;
                }
            }
            LeaveCriticalSection(&s.cs);
            if (removed) {
                CloseHandle(job.done);
                return false;
            }
            // The main thread already took it: wait for it to finish.
            WaitForSingleObject(job.done, 15000);
        }
        CloseHandle(job.done);
        return job.state == 2 && job.failed == 0;
    }

    // 2026-12-22: per-frame callback. Runs on the game's main thread every
    // time the main loop calls PeekMessageA (once per frame, right before the
    // game processes and renders that frame). Remote players are moved from
    // here, so their rendered position is updated every frame instead of
    // every 50 ms from the background thread (that was the visible stutter).
    static void SetFrameCallback(void (*fn)()) { St().frameFn = fn; }

    static bool IsMainThread() {
        State& s = St();
        return s.installed && s.mainTid != 0 && GetCurrentThreadId() == s.mainTid;
    }

private:
    static constexpr int kQueueSize = 64;

    struct Job {
        void (*fn)(void*);
        void* ctx;
        HANDLE done;
        volatile LONG state;   // 0 queued, 1 running, 2 finished
        volatile LONG failed;  // 1 if the job raised an exception
    };

    typedef BOOL(WINAPI* PeekFn)(LPMSG, HWND, UINT, UINT, UINT);

    struct State {
        CRITICAL_SECTION cs;
        Job* queue[kQueueSize];
        int count = 0;
        DWORD mainTid = 0;
        DWORD lastHookTick = 0;
        DWORD hookCalls = 0;
        DWORD firstCaller = 0;
        PeekFn orig = nullptr;
        void (*frameFn)() = nullptr;
        bool inFrame = false;
        bool installed = false;
    };

    static State& St() {
        static State s;
        return s;
    }

    static int PatchImports(BYTE* base, DWORD importRva, std::uintptr_t target) {
        State& s = St();
        int patched = 0;
        __try {
            auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importRva);
            for (; imp->Name; ++imp) {
                auto* thunk = reinterpret_cast<std::uintptr_t*>(base + imp->FirstThunk);
                for (; *thunk; ++thunk) {
                    if (*thunk != target) continue;
                    DWORD oldProt = 0;
                    if (!VirtualProtect(thunk, sizeof(*thunk), PAGE_READWRITE, &oldProt)) continue;
                    if (!s.orig) s.orig = reinterpret_cast<PeekFn>(*thunk);
                    *thunk = reinterpret_cast<std::uintptr_t>(&HookedPeekMessageA);
                    DWORD ignored = 0;
                    VirtualProtect(thunk, sizeof(*thunk), oldProt, &ignored);
                    ++patched;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return patched;
    }

    static void RunJobSafe(Job* j) {
        __try {
            j->fn(j->ctx);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            j->failed = 1;
        }
    }

    static void RunFrameSafe(void (*fn)()) {
        __try {
            fn();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static void FindMainThread(State& s) {
        // The game's window is created by (and pumped on) the main thread.
        HWND w = FindWindowA("Grand theft auto San Andreas", nullptr);
        if (!w) w = FindWindowA(nullptr, "GTA: San Andreas");
        if (w) {
            DWORD pid = 0;
            const DWORD tid = GetWindowThreadProcessId(w, &pid);
            if (pid == GetCurrentProcessId() && tid != 0) {
                s.mainTid = tid;
                return;
            }
        }
        // Fallback: after many calls, trust the thread that called first.
        if (s.hookCalls > 300 && s.firstCaller != 0) s.mainTid = s.firstCaller;
    }

    static BOOL WINAPI HookedPeekMessageA(LPMSG m, HWND h, UINT a, UINT b, UINT c) {
        State& s = St();
        const BOOL r = s.orig(m, h, a, b, c);

        const DWORD tid = GetCurrentThreadId();
        ++s.hookCalls;
        if (s.firstCaller == 0) s.firstCaller = tid;
        if (s.mainTid == 0 && (s.hookCalls % 20) == 1) FindMainThread(s);

        if (tid == s.mainTid) {
            s.lastHookTick = GetTickCount();
            Job* j = nullptr;
            EnterCriticalSection(&s.cs);
            if (s.count > 0) {
                j = s.queue[0];
                for (int k = 0; k + 1 < s.count; ++k) s.queue[k] = s.queue[k + 1];
                --s.count;
                j->state = 1;
            }
            LeaveCriticalSection(&s.cs);
            if (j) {
                RunJobSafe(j);
                j->state = 2;
                SetEvent(j->done);
            }
            if (s.frameFn && !s.inFrame) {
                s.inFrame = true;
                RunFrameSafe(s.frameFn);
                s.inFrame = false;
            }
        }
        return r;
    }
};

} // namespace ao
