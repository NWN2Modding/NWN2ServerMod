// AIUpdateThrottle, ported from xp_bugfix to the 64-bit NWN2:EE server.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// WHAT UPSTREAM DOES
//
// CServerAIMaster::UpdateState runs once per server frame and gives every object in its AI list an
// AIUpdate. Upstream records the time when it starts, and once `AIUpdateThrottle` milliseconds have
// gone by it vetoes the update for each remaining object - except players, player-controlled
// creatures and anything in a conversation. Objects that were skipped get a higher "sorting level",
// and the list is sorted on it before the next frame, so they go first next time.
//
// WHY THIS IS NOT A STRAIGHT PORT
//
// Upstream's sort depends on two other xp_bugfix patches that this server does not have:
//
//   - It qsorts the AI list as an array of CGameObject pointers. Stock, the list holds OBJECT_IDs;
//     upstream's XP_BUGFIX_SERVERAI_USES_POINTERS is what turns them into pointers.
//   - The sorting level lives in each engine object, in padding at a 32-bit offset
//     (BugFix_AISortingLevel). Nobody has established where spare space is in the 64-bit layout.
//
// And the cost is in a different place. On 32-bit, with upstream's 16M-bucket object table and
// pointers in the list, reaching an object is nearly free and the time goes in AIUpdate itself, so
// vetoing AIUpdate saves the time. Here, every iteration first looks the id up in the engine's
// 4,096-bucket table (a ~22-node chain walk on our world), casts it, looks its *area* up too, and
// only calls AIUpdate if that area is active. On srv2 the lookups are ~65% of the main thread, and
// most objects end up doing nothing because their area is empty. Vetoing AIUpdate would save almost
// none of that.
//
// So this version decides at the *top* of the loop, before the lookup, and keeps fairness with a
// round-robin cursor instead of a sort:
//
//   - Each frame resumes the list where the previous frame stopped. Indices before the cursor were
//     covered last frame and are skipped; the frame then processes forward until the budget runs
//     out or the list ends, and the next frame starts from there (or from 0 if it reached the end).
//     Every object is processed exactly once per full sweep, the same guarantee upstream's sort
//     gives, with no per-object state and no reordering of the engine's array.
//   - Players and conversations stay exempt, as upstream. The loop top only has an object id, so
//     exemption is learned at the AIUpdate call itself: a second patch classifies each object as it
//     is updated and keeps a small set of exempt ids, which the loop-top check consults. Exempt
//     objects are processed every frame. A newly arrived player or a newly started conversation is
//     picked up the first time the sweep reaches that object - at most one full sweep later.
//
// The budget is measured with QueryPerformanceCounter from the first object of the AI list, rather
// than with GetTickCount from the start of UpdateState. GetTickCount ticks every ~15.6 ms, so
// upstream's 32 ms really meant 32-47 ms; and timing only the AI list leaves the event queue, which
// is never throttled in either version, out of the budget it does not draw on.
//
// WHAT THIS DOES AND DOES NOT DO TO CPU
//
// It bounds frame time. It does not, by itself, lower CPU on this server: EE's outer loop runs
// frames back to back with only Sleep(0) between them (main.cpp, nwn2server64+0x107A64), so a
// shorter frame just means more frames per second. What it buys is responsiveness - the network,
// UpdateClients and every player's own AIUpdate run more often.
//
// With object_cache_bits set, the lookup described above is one cache read and one node read
// instead of a chain walk (ObjectCache.cpp patches the same loop, at +0x5A2114, between this file's
// two sites), so the throttle then has much less to do.
//
// THE CODE BEING PATCHED (nwn2server64.exe 1.0.23.2136, CServerAIMaster::UpdateState)
//
//   5A20D4  mov  esi, ebp                    ; index = 0               <- pattern anchor
//   5A20D6  cmp  dword ptr [r15+14h], 0      ; m_aGameAIList.m_nUsedSize
//   5A20DB  jle  <after the loop>
//   5A20E1  mov  r14, rbp                    ; byte offset = 0
//   5A20F0  mov  rax, [r15+8]                ; m_aGameAIList.m_pArray  <- patch A, 8 bytes
//   5A20F4  mov  r8d, [r14+rax]              ; id = m_pArray[index]
//   5A20F8  mov  rax, [rip+g_pAppManager]    ;                         <- patch A resumes here
//   ...                                      ; object table lookup, 4096 buckets
//   5A210E  je   5A2221                      ; OBJECT_INVALID -> continue
//   ...
//   5A215F  mov  rax, [rcx] ; call [rax+78h] ; AsNWSObject
//   5A2165  mov  rdi, rax                    ; rdi = the CNWSObject, live to the end of the body
//   ...                                      ; area lookup, area->vf1() says whether it is active
//   5A2215  mov  rax, [rdi]                  ;                         <- patch B, 6 bytes
//   5A2218  mov  rcx, rdi
//   5A221B  call [rax+1F8h]                  ; AIUpdate                <- patch B resumes here
//   5A2221  inc  esi                         ; continue
//   5A2223  add  r14, 4
//   5A2227  cmp  esi, [r15+14h]
//   5A222B  jl   5A20F0
//
// Every address after the anchor is derived from the loop's own branches and then checked byte for
// byte, so a different build fails to match rather than being patched wrongly. Nothing branches into
// the middle of either patched range.
//
// Registers at both sites: esi is the index, r14 the index times 4, r15 the CServerAIMaster, and rdi
// (at B) the CNWSObject. All volatile registers are dead at both points - each is written before it
// is next read - so a trampoline may call ordinary C++ code. The stack is UpdateState's own,
// 16-byte aligned, with its 32 bytes of outgoing shadow space free, exactly as at any of its calls.
//
// ONE SIDE EFFECT, HARMLESS
//
// The loop also counts creatures in inactive areas into a global (nwn2server64+0x1858750), and the
// inactive-area update (PROF_SERVERAIUPDATEINACTIVE) turns that into a per-frame quota of count/30+1.
// A throttled frame counts only the objects it reached, so its quota is smaller - but frames come
// correspondingly more often, so inactive work per second stays about the same.
#include "AIUpdateThrottle.h"
#include "CodePatch.h"
#include "ScriptsRun.h"
#include "ShutdownReport.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <array>
#include <cstring>
#include <format>
#include <string>

namespace xpbugfix
{
    namespace
    {
        // ---- The loop, located and checked ----------------------------------------------------

        // From `mov esi, ebp` to the `je` that skips OBJECT_INVALID. Unique in 1.0.23.2136.
        constexpr const char* kLoopTopPattern =
            "8B F5 41 83 7F 14 00 0F 8E ?? ?? ?? ?? 4C 8B F5 0F 1F 40 00 0F 1F 84 00 00 00 00 00 "
            "49 8B 47 08 45 8B 04 06 48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 49 10 "
            "41 81 F8 00 00 00 7F 0F 84";

        constexpr size_t kSiteAOffset = 0x1C;        // anchor -> mov rax,[r15+8]
        constexpr size_t kJeContinueOffset = 0x3A;   // anchor -> je <continue>

        // mov rax,[r15+8] ; mov r8d,[r14+rax]
        constexpr uint8_t kSiteABytes[] = { 0x49, 0x8B, 0x47, 0x08, 0x45, 0x8B, 0x04, 0x06 };

        // inc esi ; add r14,4 ; cmp esi,[r15+14h] ; jl (rel32 follows)
        constexpr uint8_t kContinueBytes[] = { 0xFF, 0xC6, 0x49, 0x83, 0xC6, 0x04,
                                               0x41, 0x3B, 0x77, 0x14, 0x0F, 0x8C };
        constexpr size_t kJlOffset = 0x0A;           // continue -> jl

        // mov rax,[rdi] ; mov rcx,rdi ; call [rax+1F8h] - the AIUpdate call, ending at continue.
        constexpr uint8_t kSiteBBytes[] = { 0x48, 0x8B, 0x07, 0x48, 0x8B, 0xCF,
                                            0xFF, 0x90, 0xF8, 0x01, 0x00, 0x00 };
        constexpr size_t kSiteBPatchLength = 6;      // the two movs; the call is left in place

        // mov rax,[rcx] ; call [rax+78h] ; mov rdi,rax - proves rdi at B is AsNWSObject's result.
        constexpr uint8_t kAsNWSObjectIntoRdi[] = { 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x78,
                                                    0x48, 0x8B, 0xF8 };

        // CServerAIMaster::m_aGameAIList, a CExoArrayList<OBJECT_ID>. Both offsets are literal in
        // kSiteABytes and kContinueBytes, so the byte checks above verify them.
        constexpr size_t kListArray = 0x08;
        constexpr size_t kListCount = 0x14;

        // ---- Where the exemption fields are, read from the engine's own script commands --------

        // CNWVirtualMachineCommands::ExecuteCommandGetIsPC: AsNWSCreature, then
        // `cmp dword ptr [creature+disp32], 0FFFFFFFEh` (PLAYERID_INVALIDID) - GetIsPC is "has a
        // controlling player", the same test upstream uses to exempt players.
        constexpr const char* kGetIsPcPattern =
            "FF 90 ?? ?? ?? ?? 33 F6 48 85 C0 74 ?? 83 B8 ?? ?? ?? ?? FE 40 0F 95 C6";
        constexpr size_t kGetIsPcSlot = 2;           // call [rax+slot] - AsNWSCreature
        constexpr size_t kGetIsPcOffset = 15;        // the controlling-player field

        // CNWVirtualMachineCommands::ExecuteCommandIsInConversation: AsNWSObject, then
        // `mov edi, [object+disp32]` compared with OBJECT_INVALID - m_oidDialogOwner.
        constexpr const char* kInConversationPattern =
            "48 8B 03 48 8B CB FF 50 78 48 85 C0 74 ?? "
            "48 8B 03 48 8B CB FF 50 78 8B B8 ?? ?? ?? ?? 81 FF 00 00 00 7F";
        constexpr size_t kDialogOwnerOffset = 25;

        constexpr uint32_t kPlayerIdInvalid = 0xFFFFFFFE;
        constexpr uint32_t kObjectInvalid = 0x7F000000;

        struct Sites
        {
            uint8_t* siteA = nullptr;
            uint8_t* loopContinue = nullptr;
            uint8_t* siteB = nullptr;
            uint32_t asCreatureSlot = 0;
            uint32_t controllingPlayerOffset = 0;
            uint32_t dialogOwnerOffset = 0;
        };

        template <typename T>
        T Read(const uint8_t* base, size_t offset)
        {
            T value;
            std::memcpy(&value, base + offset, sizeof(value));
            return value;
        }

        /// Searches [from, to) for `needle`. Used to tie a check to this particular loop body.
        const uint8_t* FindIn(const uint8_t* from, const uint8_t* to,
                              std::span<const uint8_t> needle)
        {
            for (const uint8_t* p = from; p + needle.size() <= to; ++p)
            {
                if (BytesEqual(p, needle))
                {
                    return p;
                }
            }
            return nullptr;
        }

        // ---- The throttle itself ---------------------------------------------------------------

        class Throttle
        {
        public:
            void Configure(Logger& logger, uint32_t budgetMs, uint32_t statsSeconds,
                           uint32_t longFrameMs, Sites sites)
            {
                LARGE_INTEGER frequency;
                ::QueryPerformanceFrequency(&frequency);

                _logger = &logger;
                _frequency = frequency.QuadPart;
                _budgetTicks = frequency.QuadPart * budgetMs / 1000;
                _statsTicks = frequency.QuadPart * statsSeconds;
                _longFrameTicks = frequency.QuadPart * longFrameMs / 1000;
                _settleTicks = frequency.QuadPart * kSettleSeconds;
                _sites = sites;

                // GetTickCount64 is a memory read but lags real time by up to one tick (under
                // 16 ms). While it shows less than this, the budget cannot have run out.
                _clockFreeMs = budgetMs > kTickMs ? budgetMs - kTickMs : 0;
            }

            /// Patch A: called at the top of every iteration, before the engine looks the object
            /// up. 1 to let the engine process this index, 0 to skip straight to the next one.
            int Visit(uint32_t index, const uint8_t* master) noexcept
            {
                if (index == 0)
                {
                    BeginFrame(master);
                }

                if (_exemptCount != 0 && IsExempt(IdAt(master, index)))
                {
                    ++_window.exempt;
                    return 1;
                }

                if (_throttled || index < _cursor)
                {
                    ++_window.deferred;
                    return 0;
                }

                // Always process at least one object per frame, or a budget smaller than one
                // object's cost would stop the sweep for good. The precise clock is only read
                // once the cheap one says the budget could have run out: reading it for every
                // object was most of this function's cost.
                _lastVisitMs = ::GetTickCount64();
                if (_processedThisFrame != 0 && _lastVisitMs - _frameStartMs >= _clockFreeMs)
                {
                    LARGE_INTEGER now;
                    ::QueryPerformanceCounter(&now);

                    if (now.QuadPart - _frameStart >= _budgetTicks)
                    {
                        _throttled = true;
                        _stoppedAt = index;
                        ++_window.throttledFrames;
                        ++_window.deferred;
                        return 0;
                    }
                }

                ++_processedThisFrame;
                ++_window.processed;
                return 1;
            }

            /// Patch B: called just before the engine calls AIUpdate on an object in an active
            /// area. Records whether that object is exempt from throttling.
            void Classify(const uint8_t* object, uint32_t index, const uint8_t* master) noexcept
            {
                ++_updatesThisFrame;
                const uint32_t id = IdAt(master, index);

                if (InConversation(object) || PlayerControlled(object))
                {
                    MarkExempt(id);
                }
                else if (_exemptCount != 0)
                {
                    ClearExempt(id);
                }
            }

        private:
            static uint32_t IdAt(const uint8_t* master, uint32_t index)
            {
                const uint8_t* array = Read<const uint8_t*>(master, kListArray);
                return Read<uint32_t>(array, static_cast<size_t>(index) * sizeof(uint32_t));
            }

            bool InConversation(const uint8_t* object) const
            {
                return Read<uint32_t>(object, _sites.dialogOwnerOffset) != kObjectInvalid;
            }

            /// AsNWSCreature through the object's own vtable - the same call the loop body makes on
            /// this pointer - then the controlling-player test from GetIsPC.
            bool PlayerControlled(const uint8_t* object) const
            {
                using AsCreatureFunc = const uint8_t*(*)(const uint8_t*);

                auto vtable = Read<void* const*>(object, 0);
                auto asCreature = reinterpret_cast<AsCreatureFunc>(
                    vtable[_sites.asCreatureSlot / sizeof(void*)]);

                const uint8_t* creature = asCreature(object);
                return creature &&
                       Read<uint32_t>(creature, _sites.controllingPlayerOffset) != kPlayerIdInvalid;
            }

            void BeginFrame(const uint8_t* master) noexcept
            {
                LARGE_INTEGER now;
                ::QueryPerformanceCounter(&now);

                FILETIME created, exited, kernel, user;
                ::GetThreadTimes(::GetCurrentThread(), &created, &exited, &kernel, &user);
                const int64_t kernelNow = FileTime(kernel);
                const int64_t cpuNow = kernelNow + FileTime(user);

                if (_frameStart != 0)
                {
                    const int64_t apart = now.QuadPart - _frameStart;
                    _window.apartTicks += apart;
                    ++_window.gaps;
                    if (apart > _window.apartMaxTicks)
                    {
                        _window.apartMaxTicks = apart;
                    }

                    // The peak leaves out the load, whose long frames are not news.
                    if (now.QuadPart - _installed >= _settleTicks && apart > _peakTicks)
                    {
                        _peakTicks = apart;
                        ::GetLocalTime(&_peakAt);
                    }
                    if (_longFrameTicks != 0 && apart >= _longFrameTicks)
                    {
                        ++_longFrames;
                        LogLongFrame(apart, cpuNow - _cpuAtFrameStart, kernelNow - _kernelAtFrameStart);
                    }
                }
                else
                {
                    _installed = now.QuadPart;
                }

                TakeScriptActivity();   // reset, so each frame's script counts are its own
                _cpuAtFrameStart = cpuNow;
                _kernelAtFrameStart = kernelNow;
                _frameStartMs = ::GetTickCount64();
                _lastVisitMs = _frameStartMs;
                _updatesThisFrame = 0;

                const int32_t count = Read<int32_t>(master, kListCount);

                // Resume where the last frame stopped. The list can shrink between frames, so a
                // cursor past the end restarts the sweep rather than skipping everything.
                _cursor = (_stoppedAt >= 0 && _stoppedAt < count)
                    ? static_cast<uint32_t>(_stoppedAt) : 0;
                _stoppedAt = -1;
                _throttled = false;
                _processedThisFrame = 0;
                _frameStart = now.QuadPart;
                ++_frame;

                ++_window.frames;
                _window.listSize = count;
                _window.exemptNow = _exemptCount;

                if ((_frame & 63) == 0)
                {
                    PruneExempt();
                }

                if (_window.startTicks == 0)
                {
                    _window.startTicks = now.QuadPart;
                }
                else if (_statsTicks != 0 && now.QuadPart - _window.startTicks >= _statsTicks)
                {
                    LogWindow(now.QuadPart);
                }
            }

        public:
            /// Frames, throttled frames, objects processed and deferred since start.
            void LogTotals() noexcept
            {
                try
                {
                    (*_logger)("AI update throttle, since start: {} frames, budget hit in {}; {} objects "
                               "processed, {} deferred",
                               _total.frames + _window.frames,
                               _total.throttledFrames + _window.throttledFrames,
                               _total.processed + _window.processed,
                               _total.deferred + _window.deferred);
                    if (_peakTicks == 0)
                    {
                        return;
                    }
                    (*_logger)("frames, since start: longest gap after the first {} s {:.1f} ms, at "
                               "{:04}-{:02}-{:02} {:02}:{:02}:{:02}; {} gaps of {} ms or more in all",
                               kSettleSeconds, _peakTicks * 1000.0 / static_cast<double>(_frequency),
                               _peakAt.wYear, _peakAt.wMonth, _peakAt.wDay,
                               _peakAt.wHour, _peakAt.wMinute, _peakAt.wSecond, _longFrames,
                               _longFrameTicks * 1000 / _frequency);
                }
                catch (...)
                {
                }
            }

        private:
            static int64_t FileTime(const FILETIME& t)
            {
                return (static_cast<int64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
            }

            /// One line for a frame gap over long_frame_ms: where the time went, as far as this
            /// plugin can see. `cpu` and `kernel` are the thread's own run time, in 100 ns units.
            /// The frame being described is the one that just ended, so its counters are the
            /// "this frame" ones, not yet reset.
            void LogLongFrame(int64_t apart, int64_t cpu, int64_t kernel) noexcept
            {
                const ScriptActivity scripts = TakeScriptActivity();
                try
                {
                    const double ms = apart * 1000.0 / static_cast<double>(_frequency);
                    const std::string ran = scripts.started == 0 ? std::string() : std::format(
                        " {} scripts started; the longest stretch without one starting was {} ms, "
                        "after '{}'.", scripts.started, scripts.longestGapMs, scripts.after);
                    (*_logger)("long frame: {:.1f} ms between AI list starts. The thread ran for "
                               "{:.1f} ms of it ({:.1f} in the kernel). The AI list walk took about "
                               "{} ms ({} objects, {} AIUpdates).{}",
                               ms, cpu / 10000.0, kernel / 10000.0, _lastVisitMs - _frameStartMs,
                               _processedThisFrame, _updatesThisFrame, ran);
                }
                catch (...)
                {
                }
            }

        private:
            void LogWindow(int64_t now) noexcept
            {
                const Window w = _window;
                _window = Window{};
                _window.startTicks = now;
                _total.frames += w.frames;
                _total.throttledFrames += w.throttledFrames;
                _total.processed += w.processed;
                _total.deferred += w.deferred;

                if (w.frames == 0 || w.gaps == 0)
                {
                    return;
                }

                const double toMs = 1000.0 / static_cast<double>(_frequency);
                const double seconds = static_cast<double>(now - w.startTicks)
                                     / static_cast<double>(_frequency);
                const double perFrame = static_cast<double>(w.processed) / w.frames;

                // Logging formats and allocates; nothing is allowed out of a function the engine
                // reached through a trampoline, which has no unwind information.
                try
                {
                    (*_logger)("last {:.0f} s: {} frames, {:.1f} ms apart on average, {:.1f} ms at "
                               "most; budget hit in {} | AI list {} objects; per frame {:.0f} "
                               "processed, {:.0f} deferred, {} exempt | full sweep every {:.1f} "
                               "frames",
                               seconds, w.frames,
                               w.apartTicks * toMs / w.gaps, w.apartMaxTicks * toMs,
                               w.throttledFrames, w.listSize, perFrame,
                               static_cast<double>(w.deferred) / w.frames, w.exemptNow,
                               // Exempt objects run every frame, so they are not part of the sweep.
                               perFrame > 0 ? (w.listSize - static_cast<double>(w.exemptNow)) / perFrame
                                            : 0.0);
                }
                catch (...)
                {
                }
            }

            // A handful of players and the NPCs they are talking to - kept flat and searched
            // linearly, which costs a few nanoseconds per object and never allocates.
            bool IsExempt(uint32_t id) const
            {
                for (uint32_t i = 0; i < _exemptCount; ++i)
                {
                    if (_exempt[i].id == id)
                    {
                        return true;
                    }
                }
                return false;
            }

            void MarkExempt(uint32_t id)
            {
                for (uint32_t i = 0; i < _exemptCount; ++i)
                {
                    if (_exempt[i].id == id)
                    {
                        _exempt[i].seenFrame = _frame;
                        return;
                    }
                }

                if (_exemptCount < _exempt.size())
                {
                    _exempt[_exemptCount++] = { id, _frame };
                }
                // Full: the object is simply throttled like any other. 256 simultaneous players
                // and conversations is far beyond any server this runs on.
            }

            void ClearExempt(uint32_t id)
            {
                for (uint32_t i = 0; i < _exemptCount; ++i)
                {
                    if (_exempt[i].id == id)
                    {
                        _exempt[i] = _exempt[--_exemptCount];
                        return;
                    }
                }
            }

            /// Drops ids not confirmed for a while - an object that was destroyed, or that left
            /// for an inactive area, never reaches Classify again to be cleared.
            void PruneExempt()
            {
                constexpr uint64_t kStaleFrames = 512;

                for (uint32_t i = 0; i < _exemptCount;)
                {
                    if (_frame - _exempt[i].seenFrame > kStaleFrames)
                    {
                        _exempt[i] = _exempt[--_exemptCount];
                    }
                    else
                    {
                        ++i;
                    }
                }
            }

            struct ExemptEntry
            {
                uint32_t id;
                uint64_t seenFrame;
            };

            struct Window
            {
                int64_t startTicks = 0;
                uint64_t frames = 0;
                uint64_t throttledFrames = 0;
                uint64_t processed = 0;
                uint64_t deferred = 0;
                uint64_t exempt = 0;
                int64_t apartTicks = 0;
                int64_t apartMaxTicks = 0;
                uint64_t gaps = 0;
                int32_t listSize = 0;
                uint32_t exemptNow = 0;
            };

            Logger* _logger = nullptr;
            Sites _sites{};
            int64_t _frequency = 1;
            int64_t _budgetTicks = 0;
            int64_t _statsTicks = 0;

            uint64_t _frame = 0;
            int64_t _frameStart = 0;
            uint32_t _cursor = 0;
            int64_t _stoppedAt = -1;
            bool _throttled = false;
            uint32_t _processedThisFrame = 0;

            std::array<ExemptEntry, 256> _exempt{};
            uint32_t _exemptCount = 0;

            Window _window{};
            Window _total{};

            // Clock gating and the long-frame line.
            static constexpr uint32_t kTickMs = 16;
            static constexpr int64_t kSettleSeconds = 300;
            uint64_t _clockFreeMs = 0;
            uint64_t _frameStartMs = 0;
            uint64_t _lastVisitMs = 0;
            int64_t _longFrameTicks = 0;
            int64_t _settleTicks = 0;
            int64_t _installed = 0;
            int64_t _cpuAtFrameStart = 0;
            int64_t _kernelAtFrameStart = 0;
            uint32_t _updatesThisFrame = 0;
            int64_t _peakTicks = 0;
            SYSTEMTIME _peakAt{};
            uint64_t _longFrames = 0;
        };

        Throttle g_throttle;

        void LogThrottleTotals() noexcept
        {
            g_throttle.LogTotals();
        }

        // What the trampolines call. Plain x64 functions: arguments in rcx, rdx, r8.
        int VisitThunk(uint32_t index, const uint8_t* master) noexcept
        {
            return g_throttle.Visit(index, master);
        }

        void ClassifyThunk(const uint8_t* object, uint32_t index, const uint8_t* master) noexcept
        {
            g_throttle.Classify(object, index, master);
        }

        // ---- Locating everything ---------------------------------------------------------------

        bool LocateSites(NWN2AddressService* addresses, Logger& logger, Sites& sites)
        {
            NWN2Result error{};

            auto* anchor = static_cast<uint8_t*>(
                addresses->FindUnique(addresses->self, kLoopTopPattern, &error));
            if (!anchor)
            {
                logger(Logger::Level::Error,
                       "could not find the AI list loop in CServerAIMaster::UpdateState: {}",
                       error.message ? error.message : "no match");
                return false;
            }

            uint8_t* siteA = anchor + kSiteAOffset;
            if (!BytesEqual(siteA, kSiteABytes))
            {
                logger(Logger::Level::Error, "patch site A holds {}, not the expected loads",
                       HexBytes(siteA, sizeof(kSiteABytes)));
                return false;
            }

            const uint8_t* je = anchor + kJeContinueOffset;
            auto* loopContinue = const_cast<uint8_t*>(Rel32Target(je, 2, 6));
            if (loopContinue <= siteA || loopContinue - siteA > 0x400)
            {
                logger(Logger::Level::Error, "the loop's continue target is implausible (+0x{:X})",
                       loopContinue - siteA);
                return false;
            }

            if (!BytesEqual(loopContinue, kContinueBytes))
            {
                logger(Logger::Level::Error, "the loop tail holds {}, not inc/add/cmp/jl",
                       HexBytes(loopContinue, sizeof(kContinueBytes)));
                return false;
            }

            if (Rel32Target(loopContinue + kJlOffset, 2, 6) != siteA)
            {
                logger(Logger::Level::Error, "the loop's back edge does not return to site A");
                return false;
            }

            uint8_t* siteB = loopContinue - sizeof(kSiteBBytes);
            if (!BytesEqual(siteB, kSiteBBytes))
            {
                logger(Logger::Level::Error,
                       "the instructions before the loop tail are {}, not the AIUpdate call",
                       HexBytes(siteB, sizeof(kSiteBBytes)));
                return false;
            }

            if (!FindIn(siteA, siteB, kAsNWSObjectIntoRdi))
            {
                logger(Logger::Level::Error,
                       "the loop body does not load AsNWSObject's result into rdi");
                return false;
            }

            auto* isPc = static_cast<const uint8_t*>(
                addresses->FindUnique(addresses->self, kGetIsPcPattern, &error));
            if (!isPc)
            {
                logger(Logger::Level::Error, "could not find ExecuteCommandGetIsPC: {}",
                       error.message ? error.message : "no match");
                return false;
            }

            auto* inConversation = static_cast<const uint8_t*>(
                addresses->FindUnique(addresses->self, kInConversationPattern, &error));
            if (!inConversation)
            {
                logger(Logger::Level::Error, "could not find ExecuteCommandIsInConversation: {}",
                       error.message ? error.message : "no match");
                return false;
            }

            sites.siteA = siteA;
            sites.loopContinue = loopContinue;
            sites.siteB = siteB;
            sites.asCreatureSlot = ReadU32(isPc + kGetIsPcSlot);
            sites.controllingPlayerOffset = ReadU32(isPc + kGetIsPcOffset);
            sites.dialogOwnerOffset = ReadU32(inConversation + kDialogOwnerOffset);

            if (sites.asCreatureSlot % sizeof(void*) != 0 || sites.asCreatureSlot >= 0x800 ||
                sites.controllingPlayerOffset == 0 || sites.controllingPlayerOffset >= 0x4000 ||
                sites.dialogOwnerOffset == 0 || sites.dialogOwnerOffset >= 0x4000)
            {
                logger(Logger::Level::Error,
                       "implausible exemption offsets: AsNWSCreature slot 0x{:X}, controlling "
                       "player +0x{:X}, dialog owner +0x{:X}", sites.asCreatureSlot,
                       sites.controllingPlayerOffset, sites.dialogOwnerOffset);
                return false;
            }

            // The loop calls AsNWSCreature on rdi itself (mov rax,[rdi] ; mov rcx,rdi ;
            // call [rax+slot]), which is what makes calling it on the same pointer from Classify
            // safe. Require it, with the slot GetIsPC uses.
            uint8_t asCreatureOnRdi[] = { 0x48, 0x8B, 0x07, 0x48, 0x8B, 0xCF, 0xFF, 0x90, 0, 0, 0, 0 };
            std::memcpy(asCreatureOnRdi + 8, &sites.asCreatureSlot, sizeof(uint32_t));
            if (!FindIn(siteA, siteB, asCreatureOnRdi))
            {
                logger(Logger::Level::Error,
                       "the loop body does not call vtable slot 0x{:X} on rdi; GetIsPC's "
                       "AsNWSCreature slot cannot be trusted here", sites.asCreatureSlot);
                return false;
            }

            return true;
        }

        // ---- Building the trampolines ----------------------------------------------------------

        /// Patch A's target. Asks Visit whether to process this index; replays the two loads it
        /// displaced and rejoins, or jumps straight to the loop's continue.
        Emitter BuildVisitTrampoline(const Sites& sites)
        {
            Emitter e;
            e.Bytes({ 0x8B, 0xCE });                    // mov  ecx, esi          ; index
            e.Bytes({ 0x49, 0x8B, 0xD7 });              // mov  rdx, r15          ; CServerAIMaster
            e.CallAbs(reinterpret_cast<const void*>(&VisitThunk));
            e.Bytes({ 0x85, 0xC0 });                    // test eax, eax
            e.Bytes({ 0x74, 0x16 });                    // jz   skip              ; over the next 22
            e.Bytes(kSiteABytes);                       // mov  rax,[r15+8] ; mov r8d,[r14+rax]
            e.JmpAbs(sites.siteA + sizeof(kSiteABytes)); // jmp  back into the body
            // skip:
            e.JmpAbs(sites.loopContinue);               // jmp  continue
            return e;
        }

        /// Patch B's target. Lets Classify see the object, replays the two movs it displaced, and
        /// rejoins at the AIUpdate call itself.
        Emitter BuildClassifyTrampoline(const Sites& sites)
        {
            Emitter e;
            e.Bytes({ 0x48, 0x8B, 0xCF });              // mov  rcx, rdi          ; CNWSObject
            e.Bytes({ 0x8B, 0xD6 });                    // mov  edx, esi          ; index
            e.Bytes({ 0x4D, 0x8B, 0xC7 });              // mov  r8, r15           ; CServerAIMaster
            e.CallAbs(reinterpret_cast<const void*>(&ClassifyThunk));
            e.Bytes(std::span<const uint8_t>(kSiteBBytes, kSiteBPatchLength));
                                                        // mov  rax,[rdi] ; mov rcx,rdi
            e.JmpAbs(sites.siteB + kSiteBPatchLength);  // jmp  call [rax+1F8h]
            return e;
        }
    }

    bool InstallAIUpdateThrottle(nwn2::PluginHost host, Logger& logger, uint32_t budgetMs,
                                 uint32_t statsSeconds, uint32_t longFrameMs)
    {
        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return false;
        }

        Sites sites;
        if (!LocateSites(addresses, logger, sites))
        {
            logger(Logger::Level::Error, "AIUpdateThrottle is NOT installed; the server is stock.");
            return false;
        }

        logger("AI list loop: site A 0x{:016X}, site B 0x{:016X}, continue 0x{:016X}",
               reinterpret_cast<uintptr_t>(sites.siteA), reinterpret_cast<uintptr_t>(sites.siteB),
               reinterpret_cast<uintptr_t>(sites.loopContinue));
        logger("exemptions: AsNWSCreature vtable +0x{:X}, controlling player +0x{:X}, dialog "
               "owner +0x{:X}", sites.asCreatureSlot, sites.controllingPlayerOffset,
               sites.dialogOwnerOffset);

        Emitter visit = BuildVisitTrampoline(sites);
        Emitter classify = BuildClassifyTrampoline(sites);

        static NearRegion region;
        std::string error;
        if (!region.Allocate(sites.siteA, 4096, error))
        {
            logger(Logger::Level::Error, "AIUpdateThrottle is NOT installed: {}", error);
            return false;
        }

        uint8_t* visitCode = region.Take(visit.Size());
        uint8_t* classifyCode = region.Take(classify.Size());
        visit.CopyTo(visitCode);
        classify.CopyTo(classifyCode);

        if (!InJumpRange(sites.siteA, visitCode) || !InJumpRange(sites.siteB, classifyCode))
        {
            logger(Logger::Level::Error,
                   "AIUpdateThrottle is NOT installed: trampolines at 0x{:016X} are out of reach",
                   reinterpret_cast<uintptr_t>(region.Base()));
            return false;
        }

        if (!region.Seal(error))
        {
            logger(Logger::Level::Error, "AIUpdateThrottle is NOT installed: {}", error);
            return false;
        }

        g_throttle.Configure(logger, budgetMs, statsSeconds, longFrameMs, sites);

        // B first: on its own it only classifies, so a failure installing A leaves the server
        // behaving exactly as stock.
        if (!WriteJump(sites.siteB, kSiteBPatchLength, classifyCode, error))
        {
            logger(Logger::Level::Error, "AIUpdateThrottle is NOT installed: {}", error);
            return false;
        }

        if (!WriteJump(sites.siteA, sizeof(kSiteABytes), visitCode, error))
        {
            logger(Logger::Level::Error,
                   "AIUpdateThrottle is NOT installed: {}. Site B is patched but only classifies, "
                   "so the server behaves as stock.", error);
            return false;
        }

        AddShutdownTotals(&LogThrottleTotals);
        logger("AIUpdateThrottle installed: {} ms per frame for the AI list, trampolines at "
               "0x{:016X}.", budgetMs, reinterpret_cast<uintptr_t>(region.Base()));
        return true;
    }
}
