// ObjectCache: upstream's replacement object table, ported to the 64-bit NWN2:EE server as a cache.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// THE PROBLEM
//
// The engine resolves an OBJECT_ID to its object through CGameObjectArray, a chained hash table
// with 4,096 buckets per half (index ((id >> 31) << 12) + (id & 0xFFF)). Our world has ~184,000
// live objects, so a chain is ~45 nodes long and a lookup walks ~22 of them, each one a cache miss.
// On srv2 that walk is 65% of the main thread, nearly all of it at four sites:
//
//   49.0%  CServerAIMaster::UpdateState, the AI list loop         inlined   +0x5A2114
//    7.0%  an area's object list, walked over an X range          inlined   +0x65D172
//    5.2%  GetAreaByGameObjectID, called for every AI list entry  function  +0x4FB6D0
//    4.1%  the same area list, scanned to the start of the range  inlined   +0x65D0DB
//
// The bucket count cannot be changed: the index math is inlined at hundreds of sites.
//
// WHAT UPSTREAM DOES
//
// Keeps a second table of its own with 16,777,216 buckets, maintained by hooking the table's add
// and delete functions, and points the hot lookups at it. On x64 that would be 128 MB of buckets
// plus a second copy of every node.
//
// WHAT THIS DOES INSTEAD
//
// A direct-mapped cache, 2^bits entries of 8 bytes (2 MB at the default 18 bits). An entry holds an
// id's object pointer in its low 48 bits and the id's bits above the index in its top 16:
//
//   Lookup(id): e = cache[id & mask]; if e's tag is id's, the answer is e's pointer.
//               Otherwise walk the engine's chain exactly as the engine does, and remember it.
//
// A hit is one read. Ids are issued densely from 0, so 2^18 entries hold every object our world
// has without two sharing an entry.
//
// WHY THE CACHE CANNOT GO STALE
//
// A node's object is set once, when the node is created (every CGameObjectArray::Add* writes it
// only into a fresh node). So an entry is right for as long as its node is in the table, and every
// way a node leaves the table - Delete, both DeleteAll variants, the inlined deletes elsewhere -
// ends with the node going back to one dedicated pool:
//
//   mov  rcx, [node pool]            ; nwn2server64+0x18573F8, used only for these nodes
//   call [NWN2_MemoryPool::Free]     ; NWN2_MemoryMgr64.dll, through the import table
//
// That import is swapped for a function that drops the freed node's id from the cache before
// passing the call on. It is installed before any lookup is redirected.
//
// Ids with bit 31 set use the other half of the engine's table and are never cached. A node with
// no object is not cached either. If the engine's bucket array is replaced, the cache is emptied.
//
// Until 0.5.0 an entry pointed at the engine's node instead, which cost a second memory wait on
// every hit: on srv2 that read was 8.7% of the main thread.
//
// WHERE IT APPLIES (nwn2server64.exe 1.0.23.2136)
//
//   AI list loop       5A2114  id in r8d; found -> rcx = object at 5A215F; absent -> continue.
//                              Also starts the memory reads for the entries a few places ahead:
//                              the list is walked in order and each object is a cache miss.
//   inactive AI pass   5A24FF  CServerAIMaster::UpdateStatePostProcess; id in edx. Upstream's
//                              UpdateStatePostProcessGetObj.
//   area range walk    65D172  CNWSCreature::UpdateVisibleList; id in ebx.
//   area X scan        65D0DB  the same function; id in ecx, result in rax at 65D118.
//   Get<X>ByGameObjectID       13 functions from 4FB5B0: edx = id -> lookup -> jmp [vtable+slot].
//
// Every other inlined lookup in the server still walks the stock chain. Every address is derived
// from a pattern and checked: each site's "absent" branches must land on one instruction, and
// every site must read the same g_pAppManager.
#include "ObjectCache.h"
#include "CodePatch.h"
#include "ScriptsRun.h"
#include "ShutdownReport.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <xmmintrin.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <string>
#include <vector>

namespace xpbugfix
{
    namespace
    {
        // ---- The engine's table -----------------------------------------------------------------

        struct Node
        {
            uint32_t id;        // stored with bit 31 clear
            uint32_t pad;
            uint8_t* object;    // CGameObject*
            Node* next;
        };
        static_assert(sizeof(Node) == 0x18, "CGameObjectArray node is {id, object, next}");

        constexpr uint32_t kObjectInvalid = 0x7F000000;

        // g_pAppManager -> +8 (CServerExoApp) -> +0x10 (CGameObjectArray, whose first member is the
        // bucket array). Both offsets are literal in every lookup pattern below.
        constexpr size_t kAppServer = 0x08;
        constexpr size_t kServerObjectArray = 0x10;

        // ---- Patterns -------------------------------------------------------------------------

        // CServerAIMaster::UpdateState, from the table load after OBJECT_INVALID is ruled out,
        // through AsNWSObject and up to the call to GetAreaByGameObjectID.
        constexpr const char* kAiLoopPattern =
            "48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 49 10 41 81 F8 00 00 00 7F 0F 84 ?? ?? ?? ?? "
            "41 8B D0 0F BA F2 1F 41 8B C0 C1 E8 1F C1 E0 0C 41 81 E0 FF 0F 00 00 41 03 C0 "
            "48 8B 0C C1 48 85 C9 0F 84 ?? ?? ?? ?? 0F 1F 44 00 00 39 11 74 0E 48 8B 49 10 "
            "48 85 C9 75 F3 E9 ?? ?? ?? ?? 48 8B 49 08 48 85 C9 0F 84 ?? ?? ?? ?? "
            "48 8B 01 FF 50 78 48 8B F8 48 85 C0 0F 84 ?? ?? ?? ?? 8B 90 68 01 00 00 "
            "81 FA 00 00 00 7F 0F 84 ?? ?? ?? ?? E8";
        constexpr size_t kAiLoopAppManager = 0x00;               // mov rax,[rip+disp]
        constexpr size_t kAiLoopSite = 0x1C;                     // mov edx,r8d ; btr edx,1Fh
        constexpr size_t kAiLoopSiteLength = 7;
        constexpr size_t kAiLoopAbsent[] = { 0x16, 0x3D, 0x55, 0x61 };  // je, je, jmp, je
        constexpr size_t kAiLoopFound = 0x67;                    // mov rax,[rcx] ; call [rax+78h]
        constexpr size_t kAiLoopAreaCall = 0x8B;                 // call GetAreaByGameObjectID

        // The loop the pattern above sits in keeps the index in esi and the master in r15. Checked,
        // because the AI site's trampoline reads the list through them.
        constexpr uint8_t kAiLoopLoadId[] = { 0x49, 0x8B, 0x47, 0x08, 0x45, 0x8B, 0x04, 0x06 };
                                                     // mov rax,[r15+8] ; mov r8d,[r14+rax]
        constexpr uint8_t kAiLoopContinue[] = { 0xFF, 0xC6, 0x49, 0x83, 0xC6, 0x04,
                                                0x41, 0x3B, 0x77, 0x14 };
                                                     // inc esi ; add r14,4 ; cmp esi,[r15+14h]
        constexpr size_t kListArray = 0x08;          // CServerAIMaster::m_aGameAIList
        constexpr size_t kListCount = 0x14;

        // CServerAIMaster::UpdateStatePostProcess: the next list entry, then the same walk.
        constexpr const char* kPostProcessPattern =
            "FF C0 99 F7 7E 14 89 56 70 48 8B 46 08 48 63 CA 8B 14 88 81 FA 00 00 00 7F "
            "0F 84 ?? ?? ?? ?? 8B C2 44 8B C2 C1 E8 1F 81 E2 FF 0F 00 00 C1 E0 0C 41 0F BA F0 1F "
            "03 D0 48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 41 10 48 8B 04 D0 48 85 C0 74 ?? 90 "
            "44 39 00 74 0B 48 8B 40 10 48 85 C0 75 F2 EB ?? 48 8B 48 08 48 85 C9 74 ?? "
            "48 8B 01 FF 50 78";
        constexpr size_t kPostProcessAppManager = 0x37;          // mov rax,[rip+disp]
        constexpr size_t kPostProcessSite = 0x1F;                // mov eax,edx ; mov r8d,edx ; shr
        constexpr size_t kPostProcessSiteLength = 8;
        constexpr size_t kPostProcessAbsentJe = 0x19;            // je rel32
        constexpr size_t kPostProcessAbsentShort[] = { 0x4D, 0x5E, 0x67 };  // je, jmp, je (rel8)
        constexpr size_t kPostProcessFound = 0x69;               // mov rax,[rcx] ; call [rax+78h]

        // The area's X-sorted object list, scanned for the first object inside the range.
        constexpr const char* kXScanPattern =
            "48 8B 3D ?? ?? ?? ?? 45 33 D2 4D 8B 8F 20 0C 00 00 0F 1F 84 00 00 00 00 00 "
            "41 8B 09 81 F9 00 00 00 7F 75 30 33 C0 EB 69 48 8B 49 08 48 85 C9 74 99 "
            "48 8B 01 FF 90 D0 00 00 00 48 85 C0 74 8B 4C 8D 4C 24 20 45 33 C0 48 8B D0 "
            "48 8B CE E8 ?? ?? ?? ?? EB 80 "
            "48 8B 47 08 8B D1 C1 EA 1F 44 8B C1 C1 E2 0C 81 E1 FF 0F 00 00 03 D1 "
            "41 0F BA F0 1F 48 8B 48 10 48 8B 04 D1 48 85 C0 74 14 44 39 00 74 0B "
            "48 8B 40 10 48 85 C0 75 F2 EB 04 48 8B 40 08 F3 0F 10 40 5C 0F 2F C1";
        constexpr size_t kXScanAppManager = 0x00;                // mov rdi,[rip+disp]
        constexpr size_t kXScanSite = 0x54;                      // mov rax,[rdi+8] ; mov edx,ecx
        constexpr size_t kXScanSiteLength = 6;
        constexpr size_t kXScanResume = 0x91;                    // movss xmm0,[rax+5Ch]
        // The literal branches in the pattern (jne +30h onto the site, the four ways to the
        // resume point) are what make kXScanSite and kXScanResume correct.

        // The same area list, walked object by object across the range.
        constexpr const char* kRangeWalkPattern =
            "49 8B 87 20 0C 00 00 8B 1C 07 3B 9E 98 00 00 00 0F 84 ?? ?? ?? ?? "
            "81 FB 00 00 00 7F 0F 84 ?? ?? ?? ?? 8B D3 8B C3 C1 EA 1F 25 FF 0F 00 00 "
            "C1 E2 0C 44 8B C3 03 D0 41 0F BA F0 1F 48 8B 05 ?? ?? ?? ?? 48 8B 48 08 "
            "48 8B 41 10 48 8B 0C D0 48 85 C9 0F 84 ?? ?? ?? ?? 44 39 01 74 0E 48 8B 49 10 "
            "48 85 C9 75 F2 E9 ?? ?? ?? ?? 48 8B 49 08 48 85 C9 0F 84 ?? ?? ?? ?? "
            "48 8B 01 FF 90 D0 00 00 00 4C 8B D0";
        constexpr size_t kRangeWalkAppManager = 0x3B;            // mov rax,[rip+disp]
        constexpr size_t kRangeWalkSite = 0x22;                  // mov edx,ebx ; mov eax,ebx ; shr
        constexpr size_t kRangeWalkSiteLength = 7;
        constexpr size_t kRangeWalkAbsent[] = { 0x10, 0x1C, 0x51, 0x65, 0x71 };
        constexpr size_t kRangeWalkFound = 0x77;                 // mov rax,[rcx]

        // GetAreaByGameObjectID and its siblings: the whole function, 0x5C bytes.
        //   cmp edx,7F000000h ; je absent ; the walk ; mov rcx,[node+8] ; test ; je absent ;
        //   mov rax,[rcx] ; jmp [rax+slot]          absent: xor eax,eax ; ret
        constexpr uint8_t kFamilyBody[] = {
            0x81, 0xFA, 0x00, 0x00, 0x00, 0x7F, 0x74, 0x3E, 0x8B, 0xC2, 0x44, 0x8B, 0xC2, 0xC1,
            0xE8, 0x1F, 0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00, 0xC1, 0xE0, 0x0C, 0x41, 0x0F, 0xBA,
            0xF0, 0x1F, 0x03, 0xD0, 0x48, 0x8B, 0x05, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x48,
            0x08, 0x48, 0x8B, 0x41, 0x10, 0x48, 0x8B, 0x04, 0xD0, 0x48, 0x85, 0xC0, 0x74, 0x0E,
            0x44, 0x39, 0x00, 0x74, 0x0C, 0x48, 0x8B, 0x40, 0x10, 0x48, 0x85, 0xC0, 0x75, 0xF2,
            0x33, 0xC0, 0xC3, 0x48, 0x8B, 0x48, 0x08, 0x48, 0x85, 0xC9, 0x74, 0xF4, 0x48, 0x8B,
            0x01, 0x48, 0xFF, 0xA0, 0x00, 0x00, 0x00, 0x00 };
        constexpr size_t kFamilyAppManager = 0x20;               // mov rax,[rip+disp]
        constexpr size_t kFamilyDispFirst = 0x23, kFamilyDispLast = 0x26;
        constexpr size_t kFamilyTail = 0x55;                     // jmp [rax+slot], 7 bytes
        constexpr size_t kFamilySlotFirst = 0x58, kFamilySlotLast = 0x5B;
        constexpr size_t kFamilyPatchLength = 6;                 // cmp edx,7F000000h
        constexpr size_t kFamilyStride = 0x60;                   // 0x5C of code, 4 of int3

        // CGameObjectArray::Delete, which frees the node back to the pool through the import.
        constexpr const char* kDeletePattern =
            "48 83 EC 28 4D 8B D8 44 8B CA 41 0F BA F1 1F 8B C2 25 FF 0F 00 00 C1 EA 1F C1 E2 0C "
            "03 D0 4C 8D 14 D1 49 8B 12 48 85 D2 74 17 45 33 C0 0F 1F 00 44 39 0A 74 13 "
            "4C 8B C2 48 8B 52 10 48 85 D2 75 EF 32 C0 48 83 C4 28 C3 48 8B 42 08 49 89 03 "
            "48 8B 42 10 4D 85 C0 75 05 49 89 02 EB 04 49 89 40 10 "
            "48 8B 0D ?? ?? ?? ?? FF 15 ?? ?? ?? ?? 90 B0 01 48 83 C4 28 C3";
        constexpr size_t kDeletePool = 0x61;                     // mov rcx,[rip+node pool]
        constexpr size_t kDeleteFree = 0x68;                     // call [rip+import]

        constexpr const char* kMemoryDll = "NWN2_MemoryMgr64.dll";
        constexpr const char* kPoolFree = "?Free@NWN2_MemoryPool@@QEAAXPEAX@Z";

        const uint8_t* RipTarget(const uint8_t* insn, size_t dispOffset, size_t insnLength)
        {
            return Rel32Target(insn, dispOffset, insnLength);
        }

        // ---- The cache ------------------------------------------------------------------------

        using PoolFreeFunc = void (*)(void* pool, void* block);

        // Redirected sites, for the per-site counts: the inlined sites, then the family.
        enum : uint32_t { kSiteAiLoop, kSiteRangeWalk, kSiteXScan, kSitePostProcess, kSiteFamily };
        constexpr uint32_t kMaxSites = kSiteFamily + 32;

        struct Stats
        {
            uint64_t lookups = 0;
            uint64_t hits = 0;
            uint64_t walked = 0;      // missed the cache, found by the engine's walk, now cached
            uint64_t absent = 0;      // not in the table at all
            uint64_t invalid = 0;     // OBJECT_INVALID
            uint64_t uncacheable = 0; // bit 31 set
            uint64_t evicted = 0;     // dropped because the node was freed
            uint64_t siteAbsent[kMaxSites] = {};
        };

        // Ids not in the table, and who asked for them, sampled per stats window.
        struct Sample
        {
            uint32_t key;
            uint32_t count;
        };

        template <size_t N>
        struct Sampler
        {
            Sample entries[N];
            uint64_t dropped;         // table full

            void Add(uint32_t key) noexcept
            {
                for (size_t probe = 0, i = (key * 2654435761u) % N; probe < 8; ++probe, i = (i + 1) % N)
                {
                    if (entries[i].count == 0) { entries[i] = { key, 1 }; return; }
                    if (entries[i].key == key) { ++entries[i].count; return; }
                }
                ++dropped;
            }
        };

        // Plain globals, all trivially destructible: the engine can still free nodes while the
        // process exits, after this DLL's static destructors would have run.
        uint8_t* const* g_appManager = nullptr;   // &g_pAppManager
        void* const* g_nodePool = nullptr;        // &the node pool pointer
        PoolFreeFunc g_realFree = nullptr;
        uint64_t* g_cache = nullptr;
        uint32_t g_mask = 0;
        uint32_t g_bits = 0;
        Node* const* g_buckets = nullptr;         // the bucket array the cache was filled from

        Stats g_stats{};
        Stats g_total{};
        Sampler<256> g_absentIds{};
        Sampler<64> g_absentCallers{};    // family sites only; key is the caller's RVA

        // The script that had started most recently when a Get*ByGameObjectID lookup missed.
        struct ScriptCount
        {
            char name[33];
            uint32_t count;
        };
        ScriptCount g_absentScripts[16]{};

        // An entry: tag in the top 16 bits, object pointer in the low 48. 0 is empty.
        constexpr unsigned kTagShift = 48;
        constexpr uint64_t kPointerMask = (uint64_t(1) << kTagShift) - 1;

        uint64_t Tag(uint32_t id)
        {
            return static_cast<uint64_t>(id >> g_bits) << kTagShift;
        }

        // How far ahead of the AI list's current entry to start reading.
        constexpr uint32_t kEntryAhead = 8;
        constexpr uint32_t kObjectAhead = 4;
        uint32_t g_siteRva[kMaxSites] = {};
        uint32_t g_siteCount = 0;
        const uint8_t* g_image = nullptr;
        Logger* g_logger = nullptr;
        int64_t g_frequency = 1;
        int64_t g_statsTicks = 0;
        int64_t g_windowStart = 0;

        Node* const* CurrentBuckets()
        {
            const uint8_t* app = *g_appManager;
            if (!app) { return nullptr; }
            const uint8_t* server = *reinterpret_cast<uint8_t* const*>(app + kAppServer);
            if (!server) { return nullptr; }
            return *reinterpret_cast<Node* const* const*>(server + kServerObjectArray);
        }

        void Accumulate(Stats& into, const Stats& s)
        {
            into.lookups += s.lookups;
            into.hits += s.hits;
            into.walked += s.walked;
            into.absent += s.absent;
            into.invalid += s.invalid;
            into.uncacheable += s.uncacheable;
            into.evicted += s.evicted;
            for (uint32_t i = 0; i < kMaxSites; ++i) { into.siteAbsent[i] += s.siteAbsent[i]; }
        }

        std::string SiteName(uint32_t site)
        {
            switch (site)
            {
            case kSiteAiLoop: return "AI loop";
            case kSiteRangeWalk: return "area range walk";
            case kSiteXScan: return "area X scan";
            case kSitePostProcess: return "inactive AI pass";
            default: return std::format("Get*ByGameObjectID +0x{:X}", g_siteRva[site]);
            }
        }

        /// "a x3, b x2, ..." for the `top` most frequent samples.
        template <size_t N>
        std::string Top(const Sampler<N>& sampler, size_t top, const char* format)
        {
            std::array<Sample, N> sorted;
            std::copy(std::begin(sampler.entries), std::end(sampler.entries), sorted.begin());
            const size_t shown = (std::min)(top, sorted.size());
            std::partial_sort(sorted.begin(), sorted.begin() + shown, sorted.end(),
                              [](const Sample& a, const Sample& b) { return a.count > b.count; });

            std::string out;
            for (size_t i = 0; i < shown && sorted[i].count != 0; ++i)
            {
                if (!out.empty()) { out += ", "; }
                out += std::vformat(format, std::make_format_args(sorted[i].key));
                out += std::format(" x{}", sorted[i].count);
            }
            return out.empty() ? "none" : out;
        }

        template <size_t N>
        size_t Distinct(const Sampler<N>& sampler)
        {
            size_t n = 0;
            for (const Sample& e : sampler.entries) { n += e.count != 0 ? 1 : 0; }
            return n;
        }

        void LogStats(const char* label, const Stats& s)
        {
            const uint64_t existing = s.hits + s.walked;
            (*g_logger)("object cache, {}: {} lookups; {:.2f}% of existing ids from the cache, {} "
                        "walked and cached; {} not in the table, {} OBJECT_INVALID, {} uncacheable "
                        "(bit 31); {} evicted by the engine freeing the node",
                        label, s.lookups, existing ? 100.0 * s.hits / existing : 0.0, s.walked,
                        s.absent, s.invalid, s.uncacheable, s.evicted);

            std::string bySite;
            for (uint32_t i = 0; i < g_siteCount; ++i)
            {
                if (s.siteAbsent[i] != 0)
                {
                    bySite += std::format("{}{} {}", bySite.empty() ? "" : ", ", SiteName(i),
                                          s.siteAbsent[i]);
                }
            }
            if (!bySite.empty())
            {
                (*g_logger)("object cache, {}, not in the table by site: {}", label, bySite);
            }
        }

        void LogWindow(int64_t now) noexcept
        {
            const Stats s = g_stats;
            g_stats = Stats{};
            Accumulate(g_total, s);
            const double seconds = static_cast<double>(now - g_windowStart) / g_frequency;
            g_windowStart = now;

            try
            {
                if (s.lookups != 0)
                {
                    LogStats(std::format("last {:.0f} s", seconds).c_str(), s);
                }
                if (s.absent != 0)
                {
                    (*g_logger)("object cache, last {:.0f} s, ids not in the table: {}{} distinct; "
                                "most often {}; Get*ByGameObjectID callers {}",
                                seconds, Distinct(g_absentIds),
                                g_absentIds.dropped ? " or more" : "",
                                Top(g_absentIds, 8, "0x{:08X}"),
                                Top(g_absentCallers, 4, "+0x{:X}"));

                    std::string scripts;
                    for (const ScriptCount& script : g_absentScripts)
                    {
                        if (script.count != 0)
                        {
                            scripts += std::format("{}{} x{}", scripts.empty() ? "" : ", ",
                                                   script.name, script.count);
                        }
                    }
                    if (!scripts.empty())
                    {
                        (*g_logger)("object cache, last {:.0f} s, last script started before each "
                                    "of those lookups: {}", seconds, scripts);
                    }
                }
            }
            catch (...)
            {
            }

            g_absentIds = {};
            g_absentCallers = {};
            std::memset(g_absentScripts, 0, sizeof(g_absentScripts));
        }

        void LogTotals() noexcept
        {
            Stats s = g_total;
            Accumulate(s, g_stats);
            try
            {
                LogStats("since start", s);
            }
            catch (...)
            {
            }
        }

        void MaybeLogWindow() noexcept
        {
            LARGE_INTEGER now;
            ::QueryPerformanceCounter(&now);

            if (now.QuadPart - g_windowStart >= g_statsTicks)
            {
                LogWindow(now.QuadPart);
            }
        }

        void CountAbsent(uint32_t id, uint32_t site, const uint8_t* caller) noexcept
        {
            ++g_stats.absent;
            ++g_stats.siteAbsent[site < kMaxSites ? site : 0];
            g_absentIds.Add(id);
            if (!caller)
            {
                return;
            }

            g_absentCallers.Add(static_cast<uint32_t>(caller - g_image));

            const char* script = LastScriptName();
            if (script[0] == '\0')
            {
                return;
            }
            for (ScriptCount& entry : g_absentScripts)
            {
                if (entry.count == 0)
                {
                    const size_t length = (std::min)(std::strlen(script), sizeof(entry.name) - 1);
                    std::memcpy(entry.name, script, length);
                    entry.name[length] = '\0';
                    entry.count = 1;
                    return;
                }
                if (std::strcmp(entry.name, script) == 0)
                {
                    ++entry.count;
                    return;
                }
            }
        }

        /// What every redirected site calls. Returns the CGameObject for `id`, or null - exactly
        /// what the engine's own walk would have produced. `site` is the caller's index for the
        /// stats; `caller` is the return address of a Get*ByGameObjectID call, else null.
        uint8_t* Lookup(uint32_t id, uint32_t site, const uint8_t* caller) noexcept
        {
            if ((++g_stats.lookups & 0xFFFF) == 0 && g_statsTicks != 0)
            {
                MaybeLogWindow();
            }

            if (id == kObjectInvalid)
            {
                ++g_stats.invalid;
                return nullptr;
            }

            Node* const* buckets = CurrentBuckets();
            if (!buckets)
            {
                CountAbsent(id, site, caller);
                return nullptr;
            }

            if (buckets != g_buckets)
            {
                std::memset(g_cache, 0, (static_cast<size_t>(g_mask) + 1) * sizeof(uint64_t));
                g_buckets = buckets;
            }

            const bool cacheable = (id & 0x80000000u) == 0;
            if (cacheable)
            {
                // Equal tags leave only the pointer; an empty entry leaves 0, which wraps.
                const uint64_t pointer = g_cache[id & g_mask] ^ Tag(id);
                if (pointer - 1 < kPointerMask)
                {
                    ++g_stats.hits;
                    return reinterpret_cast<uint8_t*>(pointer);
                }
            }
            else
            {
                ++g_stats.uncacheable;
            }

            // The engine's walk, unchanged.
            const uint32_t key = id & 0x7FFFFFFFu;
            Node* node = buckets[((id >> 31) << 12) + (id & 0xFFFu)];
            while (node && node->id != key)
            {
                node = node->next;
            }

            if (!node)
            {
                CountAbsent(id, site, caller);
                return nullptr;
            }

            ++g_stats.walked;
            const auto pointer = reinterpret_cast<uint64_t>(node->object);
            if (cacheable && pointer - 1 < kPointerMask)
            {
                g_cache[id & g_mask] = Tag(id) | pointer;
            }
            return node->object;
        }

        /// The AI list loop's lookup. The loop visits the list in order, so the cache entry of
        /// the id a few places on, and the object of one nearer, are requested now and are in
        /// the processor's cache by the time the loop reaches them. Changes no result.
        uint8_t* LookupAi(uint32_t id, const uint8_t* master, uint32_t index) noexcept
        {
            const auto* list = *reinterpret_cast<const uint32_t* const*>(master + kListArray);
            const int32_t count = *reinterpret_cast<const int32_t*>(master + kListCount);
            const auto last = static_cast<int64_t>(index) + kEntryAhead;

            if (last < count)
            {
                _mm_prefetch(reinterpret_cast<const char*>(&g_cache[list[index + kEntryAhead] & g_mask]),
                             _MM_HINT_T0);
                const uint64_t entry = g_cache[list[index + kObjectAhead] & g_mask];
                _mm_prefetch(reinterpret_cast<const char*>(entry & kPointerMask), _MM_HINT_T0);
            }

            return Lookup(id, kSiteAiLoop, nullptr);
        }

        /// Replaces NWN2_MemoryPool::Free in the server's import table.
        void PoolFreeHook(void* pool, void* block) noexcept
        {
            if (block && pool && pool == *g_nodePool)
            {
                // By tag, not pointer: nothing here depends on what the node still holds.
                const auto* node = static_cast<const Node*>(block);
                uint64_t& entry = g_cache[node->id & g_mask];
                if (entry != 0 && (entry >> kTagShift) == (node->id >> g_bits))
                {
                    entry = 0;
                    ++g_stats.evicted;
                }
            }

            g_realFree(pool, block);
        }

        // ---- Locating everything ---------------------------------------------------------------

        struct BranchSite
        {
            uint8_t* site = nullptr;
            size_t length = 0;
            const uint8_t* found = nullptr;
            const uint8_t* absent = nullptr;
        };

        struct FamilyMember
        {
            uint8_t* entry = nullptr;
            uint32_t slot = 0;
        };

        struct Sites
        {
            const uint8_t* appManager = nullptr;
            BranchSite aiLoop;
            bool aiLoopIndexed = false;       // esi is the list index and r15 the master
            BranchSite postProcess;           // site is null if it was not found
            BranchSite rangeWalk;
            uint8_t* xScanSite = nullptr;
            const uint8_t* xScanResume = nullptr;
            std::vector<FamilyMember> family;
            void* const* nodePool = nullptr;
            void** freeSlot = nullptr;
        };

        uint8_t* Find(NWN2AddressService* addresses, Logger& logger, const char* pattern,
                      const char* what)
        {
            NWN2Result error{};
            auto* hit = static_cast<uint8_t*>(addresses->FindUnique(addresses->self, pattern, &error));
            if (!hit)
            {
                logger(Logger::Level::Error, "could not find {}: {}", what,
                       error.message ? error.message : "no match");
            }
            return hit;
        }

        /// The target of the rel32 branch at `insn`: E9 (5 bytes) or 0F 8x (6 bytes).
        const uint8_t* BranchTarget(const uint8_t* insn)
        {
            return insn[0] == 0xE9 ? Rel32Target(insn, 1, 5) : Rel32Target(insn, 2, 6);
        }

        bool SameAppManager(Logger& logger, const Sites& sites, const uint8_t* insn, const char* what)
        {
            const uint8_t* target = RipTarget(insn, 3, 7);
            if (target != sites.appManager)
            {
                logger(Logger::Level::Error, "{} reads 0x{:016X}, not g_pAppManager at 0x{:016X}",
                       what, reinterpret_cast<uintptr_t>(target),
                       reinterpret_cast<uintptr_t>(sites.appManager));
                return false;
            }
            return true;
        }

        template <size_t N>
        bool AllBranchesLand(Logger& logger, const uint8_t* anchor, const size_t (&branches)[N],
                             const uint8_t*& target, const char* what)
        {
            target = BranchTarget(anchor + branches[0]);
            for (size_t offset : branches)
            {
                if (BranchTarget(anchor + offset) != target)
                {
                    logger(Logger::Level::Error,
                           "{}: the 'not found' branches do not all land in one place", what);
                    return false;
                }
            }
            return true;
        }

        bool IsFamilyMember(const uint8_t* entry, const uint8_t* appManager, uint32_t& slot)
        {
            for (size_t i = 0; i < sizeof(kFamilyBody); ++i)
            {
                const bool wildcard = (i >= kFamilyDispFirst && i <= kFamilyDispLast) ||
                                      (i >= kFamilySlotFirst && i <= kFamilySlotLast);
                if (!wildcard && entry[i] != kFamilyBody[i])
                {
                    return false;
                }
            }

            slot = ReadU32(entry + kFamilySlotFirst);
            return RipTarget(entry + kFamilyAppManager, 3, 7) == appManager &&
                   slot % sizeof(void*) == 0 && slot < 0x800;
        }

        bool LocateSites(NWN2AddressService* addresses, Logger& logger, Sites& sites)
        {
            // The AI list loop, which also names g_pAppManager and GetAreaByGameObjectID.
            uint8_t* ai = Find(addresses, logger, kAiLoopPattern,
                               "the object lookup in CServerAIMaster::UpdateState");
            if (!ai) { return false; }

            sites.appManager = RipTarget(ai + kAiLoopAppManager, 3, 7);
            sites.aiLoop.site = ai + kAiLoopSite;
            sites.aiLoop.length = kAiLoopSiteLength;
            sites.aiLoop.found = ai + kAiLoopFound;
            if (!AllBranchesLand(logger, ai, kAiLoopAbsent, sites.aiLoop.absent, "AI list loop"))
            {
                return false;
            }

            sites.aiLoopIndexed = BytesEqual(ai - sizeof(kAiLoopLoadId), kAiLoopLoadId) &&
                                  BytesEqual(sites.aiLoop.absent, kAiLoopContinue);

            // The inactive AI pass. Optional: without it that one lookup stays stock.
            NWN2Result ignored{};
            auto* post = static_cast<uint8_t*>(
                addresses->FindUnique(addresses->self, kPostProcessPattern, &ignored));
            if (post && RipTarget(post + kPostProcessAppManager, 3, 7) == sites.appManager)
            {
                const uint8_t* absent = Rel32Target(post + kPostProcessAbsentJe, 2, 6);
                bool same = true;
                for (size_t offset : kPostProcessAbsentShort)
                {
                    same = same && post + offset + 2 + static_cast<int8_t>(post[offset + 1]) == absent;
                }
                if (same)
                {
                    sites.postProcess = { post + kPostProcessSite, kPostProcessSiteLength,
                                          post + kPostProcessFound, absent };
                }
            }
            if (!sites.postProcess.site)
            {
                logger(Logger::Level::Warning, "the lookup in CServerAIMaster::UpdateStatePostProcess "
                       "was not found as expected; that one lookup stays stock.");
            }

            // The area range walk.
            uint8_t* range = Find(addresses, logger, kRangeWalkPattern, "the area object range walk");
            if (!range || !SameAppManager(logger, sites, range + kRangeWalkAppManager, "the range walk"))
            {
                return false;
            }
            sites.rangeWalk.site = range + kRangeWalkSite;
            sites.rangeWalk.length = kRangeWalkSiteLength;
            sites.rangeWalk.found = range + kRangeWalkFound;
            if (!AllBranchesLand(logger, range, kRangeWalkAbsent, sites.rangeWalk.absent,
                                 "area range walk"))
            {
                return false;
            }

            // The area X scan.
            uint8_t* xscan = Find(addresses, logger, kXScanPattern, "the area object X scan");
            if (!xscan || !SameAppManager(logger, sites, xscan + kXScanAppManager, "the X scan"))
            {
                return false;
            }
            sites.xScanSite = xscan + kXScanSite;
            sites.xScanResume = xscan + kXScanResume;

            // GetAreaByGameObjectID, from the AI loop's own call, then its neighbours.
            auto* area = const_cast<uint8_t*>(Rel32Target(ai + kAiLoopAreaCall, 1, 5));
            uint32_t slot = 0;
            if (!IsFamilyMember(area, sites.appManager, slot))
            {
                logger(Logger::Level::Error,
                       "the AI loop's area lookup at 0x{:016X} is not the expected function",
                       reinterpret_cast<uintptr_t>(area));
                return false;
            }

            uint8_t* first = area;
            constexpr ptrdiff_t kFamilyReach = 32 * static_cast<ptrdiff_t>(kFamilyStride);
            while (area - first < kFamilyReach &&
                   IsFamilyMember(first - kFamilyStride, sites.appManager, slot))
            {
                first -= kFamilyStride;
            }
            for (uint8_t* p = first; p - first < 2 * kFamilyReach &&
                                     IsFamilyMember(p, sites.appManager, slot);
                 p += kFamilyStride)
            {
                sites.family.push_back({ p, slot });
            }

            // The node pool and the free import, both from CGameObjectArray::Delete.
            uint8_t* del = Find(addresses, logger, kDeletePattern, "CGameObjectArray::Delete");
            if (!del) { return false; }

            sites.nodePool = reinterpret_cast<void* const*>(RipTarget(del + kDeletePool, 3, 7));
            auto** deleteFree = reinterpret_cast<void**>(
                const_cast<uint8_t*>(RipTarget(del + kDeleteFree, 2, 6)));

            HMODULE server = nullptr;
            ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(del), &server);
            sites.freeSlot = server ? FindImportSlot(server, kMemoryDll, kPoolFree) : nullptr;
            if (!sites.freeSlot || sites.freeSlot != deleteFree)
            {
                logger(Logger::Level::Error,
                       "CGameObjectArray::Delete does not free through {}!{}; the cache could "
                       "not be kept in step with the table", kMemoryDll, kPoolFree);
                return false;
            }

            return true;
        }

        // ---- Building the trampolines ----------------------------------------------------------

        /// For a site where the id is in a register and the code wants the object in rcx (found)
        /// or to skip ahead (absent). `idToEcx` is the one instruction that moves the id into ecx.
        Emitter BuildBranchTrampoline(std::initializer_list<uint8_t> idToEcx, const BranchSite& site,
                                      uint32_t index)
        {
            Emitter e;
            e.Bytes(idToEcx);                           // mov  ecx, <id>
            e.Bytes({ 0xBA }); e.U32(index);            // mov  edx, index
            e.Bytes({ 0x45, 0x33, 0xC0 });              // xor  r8d, r8d          ; no caller
            e.CallAbs(reinterpret_cast<const void*>(&Lookup));
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax
            e.Bytes({ 0x74, 0x11 });                    // jz   absent            ; over the next 17
            e.Bytes({ 0x48, 0x8B, 0xC8 });              // mov  rcx, rax          ; the object
            e.JmpAbs(site.found);                       // jmp  found
            // absent:
            e.JmpAbs(site.absent);                      // jmp  absent
            return e;
        }

        /// The AI list loop's site, where esi is the list index and r15 the CServerAIMaster.
        Emitter BuildAiLoopTrampoline(const BranchSite& site)
        {
            Emitter e;
            e.Bytes({ 0x41, 0x8B, 0xC8 });              // mov  ecx, r8d          ; id
            e.Bytes({ 0x49, 0x8B, 0xD7 });              // mov  rdx, r15          ; master
            e.Bytes({ 0x44, 0x8B, 0xC6 });              // mov  r8d, esi          ; index
            e.CallAbs(reinterpret_cast<const void*>(&LookupAi));
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax
            e.Bytes({ 0x74, 0x11 });                    // jz   absent            ; over the next 17
            e.Bytes({ 0x48, 0x8B, 0xC8 });              // mov  rcx, rax          ; the object
            e.JmpAbs(site.found);                       // jmp  found
            // absent:
            e.JmpAbs(site.absent);                      // jmp  absent
            return e;
        }

        /// The X scan keeps its loop state in r9, r10 and xmm1, all volatile, so they are saved
        /// around the call. The id is already in ecx; the result goes back in rax.
        Emitter BuildXScanTrampoline(const uint8_t* resume)
        {
            Emitter e;
            e.Bytes({ 0x41, 0x51 });                    // push   r9              ; list cursor
            e.Bytes({ 0x41, 0x52 });                    // push   r10             ; index
            e.Bytes({ 0x48, 0x83, 0xEC, 0x30 });        // sub    rsp, 30h        ; shadow + xmm1
            e.Bytes({ 0x0F, 0x29, 0x4C, 0x24, 0x20 });  // movaps [rsp+20h], xmm1 ; range start
            e.Bytes({ 0xBA }); e.U32(kSiteXScan);       // mov    edx, kSiteXScan
            e.Bytes({ 0x45, 0x33, 0xC0 });              // xor    r8d, r8d        ; no caller
            e.CallAbs(reinterpret_cast<const void*>(&Lookup));
            e.Bytes({ 0x0F, 0x28, 0x4C, 0x24, 0x20 });  // movaps xmm1, [rsp+20h]
            e.Bytes({ 0x48, 0x83, 0xC4, 0x30 });        // add    rsp, 30h
            e.Bytes({ 0x41, 0x5A });                    // pop    r10
            e.Bytes({ 0x41, 0x59 });                    // pop    r9
            e.JmpAbs(resume);                           // jmp    movss xmm0,[rax+5Ch]
            return e;
        }

        /// Replaces a whole Get<X>ByGameObjectID. Entered by call, so the stack is 8 off
        /// alignment and the trampoline makes its own shadow space.
        Emitter BuildFamilyTrampoline(const FamilyMember& member, uint32_t index)
        {
            Emitter e;
            e.Bytes({ 0x8B, 0xCA });                    // mov  ecx, edx          ; id
            e.Bytes({ 0xBA }); e.U32(index);            // mov  edx, index
            e.Bytes({ 0x4C, 0x8B, 0x04, 0x24 });        // mov  r8, [rsp]         ; the caller
            e.Bytes({ 0x48, 0x83, 0xEC, 0x28 });        // sub  rsp, 28h
            e.CallAbs(reinterpret_cast<const void*>(&Lookup));
            e.Bytes({ 0x48, 0x83, 0xC4, 0x28 });        // add  rsp, 28h
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax
            e.Bytes({ 0x74, 0x0D });                    // jz   done              ; rax is 0
            e.Bytes({ 0x48, 0x8B, 0xC8 });              // mov  rcx, rax
            e.Bytes({ 0x48, 0x8B, 0x01 });              // mov  rax, [rcx]
            e.Bytes(std::span<const uint8_t>(member.entry + kFamilyTail, 7));
                                                        // jmp  [rax+slot]        ; As<Class>
            // done:
            e.Bytes({ 0xC3 });                          // ret
            return e;
        }
    }

    bool InstallObjectCache(nwn2::PluginHost host, Logger& logger, uint32_t bits,
                            uint32_t statsSeconds)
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
            logger(Logger::Level::Error, "the object cache is NOT installed; the server is stock.");
            return false;
        }

        logger("object lookups: AI loop 0x{:016X}{}, inactive AI pass 0x{:016X}, area range walk "
               "0x{:016X}, area X scan 0x{:016X}, {} Get*ByGameObjectID functions from 0x{:016X}",
               reinterpret_cast<uintptr_t>(sites.aiLoop.site),
               sites.aiLoopIndexed ? " (reading ahead)" : "",
               reinterpret_cast<uintptr_t>(sites.postProcess.site),
               reinterpret_cast<uintptr_t>(sites.rangeWalk.site),
               reinterpret_cast<uintptr_t>(sites.xScanSite), sites.family.size(),
               reinterpret_cast<uintptr_t>(sites.family.front().entry));

        const size_t entries = size_t(1) << bits;
        auto* cache = static_cast<uint64_t*>(::VirtualAlloc(nullptr, entries * sizeof(uint64_t),
                                                            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!cache)
        {
            logger(Logger::Level::Error, "the object cache is NOT installed: could not allocate "
                   "{} KB: {}", entries * sizeof(uint64_t) / 1024, ::GetLastError());
            return false;
        }

        static NearRegion region;
        std::string error;
        if (!region.Allocate(sites.aiLoop.site, 4096, error))
        {
            logger(Logger::Level::Error, "the object cache is NOT installed: {}", error);
            return false;
        }

        struct Patch
        {
            uint8_t* site;
            size_t length;
            uint8_t* code;
        };
        std::vector<Patch> patches;

        auto place = [&](uint8_t* site, size_t length, const Emitter& code) {
            uint8_t* at = region.Take(code.Size());
            if (!at) { return false; }
            code.CopyTo(at);
            patches.push_back({ site, length, at });
            return InJumpRange(site, at);
        };

        if (sites.family.size() > kMaxSites - kSiteFamily)
        {
            logger(Logger::Level::Error, "the object cache is NOT installed: {} Get*ByGameObjectID "
                   "functions found, more than expected", sites.family.size());
            return false;
        }

        bool placed =
            place(sites.aiLoop.site, sites.aiLoop.length,
                  sites.aiLoopIndexed
                      ? BuildAiLoopTrampoline(sites.aiLoop)
                      : BuildBranchTrampoline({ 0x41, 0x8B, 0xC8 }, sites.aiLoop, kSiteAiLoop)) &&
            (!sites.postProcess.site ||
             place(sites.postProcess.site, sites.postProcess.length,
                   BuildBranchTrampoline({ 0x8B, 0xCA }, sites.postProcess, kSitePostProcess))) &&
            place(sites.rangeWalk.site, sites.rangeWalk.length,
                  BuildBranchTrampoline({ 0x8B, 0xCB }, sites.rangeWalk, kSiteRangeWalk)) &&
            place(sites.xScanSite, kXScanSiteLength, BuildXScanTrampoline(sites.xScanResume));
        for (uint32_t i = 0; i < sites.family.size(); ++i)
        {
            placed = placed && place(sites.family[i].entry, kFamilyPatchLength,
                                     BuildFamilyTrampoline(sites.family[i], kSiteFamily + i));
        }

        if (!placed)
        {
            logger(Logger::Level::Error,
                   "the object cache is NOT installed: trampolines at 0x{:016X} do not fit or are "
                   "out of reach", reinterpret_cast<uintptr_t>(region.Base()));
            return false;
        }

        if (!region.Seal(error))
        {
            logger(Logger::Level::Error, "the object cache is NOT installed: {}", error);
            return false;
        }

        LARGE_INTEGER frequency, now;
        ::QueryPerformanceFrequency(&frequency);
        ::QueryPerformanceCounter(&now);
        g_windowStart = now.QuadPart;
        g_appManager = reinterpret_cast<uint8_t* const*>(sites.appManager);
        g_nodePool = sites.nodePool;
        g_cache = cache;
        g_mask = static_cast<uint32_t>(entries - 1);
        g_bits = bits;
        g_logger = &logger;
        g_frequency = frequency.QuadPart;
        g_statsTicks = frequency.QuadPart * statsSeconds;

        HMODULE server = nullptr;
        ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(sites.appManager), &server);
        g_image = reinterpret_cast<const uint8_t*>(server);
        g_siteCount = kSiteFamily + static_cast<uint32_t>(sites.family.size());
        for (uint32_t i = 0; i < sites.family.size(); ++i)
        {
            g_siteRva[kSiteFamily + i] = static_cast<uint32_t>(sites.family[i].entry - g_image);
        }

        // The free hook goes in before any lookup is redirected, so no node can be cached without
        // its removal being seen.
        void* previous = nullptr;
        g_realFree = nullptr;
        if (!SwapPointer(sites.freeSlot, reinterpret_cast<void*>(&PoolFreeHook), previous, error))
        {
            logger(Logger::Level::Error, "the object cache is NOT installed: {}", error);
            return false;
        }
        g_realFree = reinterpret_cast<PoolFreeFunc>(previous);

        for (const Patch& patch : patches)
        {
            if (!WriteJump(patch.site, patch.length, patch.code, error))
            {
                // Sites already redirected keep working; each one is independent and correct.
                logger(Logger::Level::Error, "the object cache is only partly installed: {}", error);
                return false;
            }
        }

        AddShutdownTotals(&LogTotals);
        logger("object cache installed: {} entries ({} KB), {} sites redirected, trampolines at "
               "0x{:016X}.", entries, entries * sizeof(uint64_t) / 1024, patches.size(),
               reinterpret_cast<uintptr_t>(region.Base()));
        return true;
    }
}
