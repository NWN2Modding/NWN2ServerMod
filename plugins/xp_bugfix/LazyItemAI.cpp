// LazyItemAI, ported from xp_bugfix to the 64-bit NWN2:EE server.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// WHAT UPSTREAM DOES
//
// Stock, CNWSItem::CNWSItem adds every item to CServerAIMaster's list, so every item in the world
// costs an object lookup in the AI loop every frame. An item's AIUpdate does exactly one thing:
// if m_bShouldUpdateEffects is set, it runs UpdateEffectListEx (nwn2server64+0x68EC10 tests the
// flag and returns otherwise). The flag is set by ApplyEffect and refreshed by UpdateEffectListEx.
// Our module places 13,222 items statically before any loot is generated, and nearly none of them
// ever carries an effect.
//
// Upstream removes the registration from the constructor and adds the item the first time the flag
// is set. It also never sets the flag for effects that need no updating: an item property or
// damage resistance effect whose duration is not temporary - "safe" effects, which never expire.
// srv1 has run exactly this for years.
//
// THIS PORT
//
//   CNWSItem::CNWSItem      the call to CServerAIMaster::AddObject becomes a call that only counts
//                           the item, for the stats line (upstream NOPs it).
//   ApplyEffect, entry      if the object is an item, note whether the effect is safe.
//   ApplyEffect, the end    where stock sets m_bShouldUpdateEffects = 1 for an item: skip it for a
//                           safe effect; otherwise set it, adding the item to the AI list if the
//                           flag was clear.
//   UpdateEffectListEx      where stock stores the new flag: store it, and add the item to the AI
//                           list if the flag goes from clear to set. Items are never removed again,
//                           as upstream: it is rare, and removing from the list mid-sweep is
//                           exactly what the AI loop is not built for.
//
// The safe/unsafe decision is made on entry because on the rejection path ApplyEffect frees the
// effect before reaching the end. It is carried to the end on a small per-thread stack keyed by
// the effect pointer, which is never dereferenced there. ApplyEffect has a single exit on x64, so
// every entry for an item meets its end; a mismatched entry, should one ever appear, is discarded
// and the effect treated as unsafe, which is stock behaviour.
//
// UpdateEffectListEx exists twice: the copy the item AIUpdate tail-calls (+0x621D20), and an
// identical one nothing in the image references (+0x58FDF0). Both are patched, so an unseen caller
// cannot leave an item with the flag set and no place in the list.
//
// THE CODE BEING PATCHED (nwn2server64.exe 1.0.23.2136)
//
//   68D25C  call CServerAIMaster::AddObject      ; CNWSItem::CNWSItem, rdx = item+748h
//   58EF80  mov  [rsp+10h], rbx                  ; ApplyEffect entry: rcx object, rdx effect
//   58F2BE  mov  dword ptr [rax+0BDCh], 1        ; rax = AsNWSItem(rdi), rbx = effect
//   621E94  mov  [rax+0BDCh], r12d               ; rax = AsNWSItem(r14), r12d = new flag
//   58FF6E  mov  [rax+0BDCh], r12d               ; the unreferenced copy
//
// At the three mid-function sites every volatile register is dead - each is followed only by its
// function's epilogue - and the stack is the function's own, 16-byte aligned with shadow space
// free. Each trampoline returns the item in rax, as the stock instruction left it.
#include "LazyItemAI.h"
#include "CodePatch.h"
#include "ShutdownReport.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstring>
#include <string>

namespace xpbugfix
{
    namespace
    {
        // ---- Patterns -------------------------------------------------------------------------

        // CNWSItem::CNWSItem: the end of the base-object setup, then AddObject(master, this+748h, 0).
        constexpr const char* kCtorPattern =
            "C7 40 08 02 00 00 80 0F 28 05 ?? ?? ?? ?? 0F 11 80 90 03 00 00 89 AF ?? ?? ?? ?? "
            "48 89 AF ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 41 08 45 33 C0 "
            "48 8D 97 48 07 00 00 48 8B 88 ?? ?? ?? ?? E8 ?? ?? ?? ?? 66 44 89 B7";
        constexpr size_t kCtorAppManager = 0x22;     // mov rax,[rip+g_pAppManager]
        constexpr size_t kCtorMaster = 0x3B;         // mov rcx,[rax+disp32] - the AI master
        constexpr size_t kCtorCall = 0x42;           // call CServerAIMaster::AddObject

        // CServerAIMaster::AddObject(object, level): AILevel, then an add-unique into the list.
        constexpr const char* kAddObjectPattern =
            "48 89 5C 24 08 57 48 83 EC 20 8B BA ?? ?? ?? ?? 48 8D 59 08 33 C9 44 89 82 ?? ?? ?? ?? "
            "8B 53 0C 85 D2 7E 11 48 8B 03 39 38 74 32";

        // CNWSObject::ApplyEffect's prologue, which keeps the object in rdi and the effect in rbx.
        constexpr const char* kApplyEntryPattern =
            "48 89 5C 24 10 48 89 6C 24 18 56 57 41 54 41 56 41 57 48 83 EC 20 41 8B E9 45 8B E0 "
            "48 8B DA 48 8B F9 48 8B 0D";
        constexpr size_t kApplyEntryLength = 5;      // mov [rsp+10h], rbx

        // ApplyEffect's single exit: AsNWSItem(rdi), and for an item, m_bShouldUpdateEffects = 1.
        constexpr const char* kApplyEndPattern =
            "48 8B 07 48 8B CF FF 90 E0 00 00 00 48 85 C0 74 16 "
            "48 8B 07 48 8B CF FF 90 E0 00 00 00 C7 80 DC 0B 00 00 01 00 00 00 48 8B 5C 24 58";
        constexpr size_t kApplyEndSite = 0x1D;       // mov dword ptr [rax+0BDCh], 1
        constexpr size_t kApplyEndLength = 10;

        // The two UpdateEffectListEx copies: AsNWSItem(r14) and m_bShouldUpdateEffects = (n > 0).
        constexpr const char* kUpdateEffectsPatternA =
            "48 85 C0 74 19 49 8B 06 85 ED 49 8B CE 41 0F 9F C4 FF 90 E0 00 00 00 "
            "44 89 A0 DC 0B 00 00 48 8B 6C 24 58";
        constexpr const char* kUpdateEffectsPatternB =
            "48 85 C0 74 19 49 8B 06 85 ED 49 8B CE 41 0F 9F C4 FF 90 E0 00 00 00 "
            "44 89 A0 DC 0B 00 00 48 83 C4 60";
        constexpr size_t kUpdateEffectsSite = 0x17;  // mov [rax+0BDCh], r12d
        constexpr size_t kUpdateEffectsLength = 7;

        // Both literal in the patterns above.
        constexpr size_t kShouldUpdateEffects = 0xBDC;    // CNWSItem::m_bShouldUpdateEffects
        constexpr size_t kAsNWSItemSlot = 0xE0;           // CGameObject vtable

        // CGameEffect. m_nType follows a 64-bit id, so both are where they were on 32-bit;
        // ApplyEffect itself reads them at these offsets (checked at install).
        constexpr size_t kEffectType = 0x08;
        constexpr size_t kEffectSubType = 0x0C;
        constexpr uint8_t kReadsType[] = { 0x8B, 0x4B, 0x08 };                    // mov ecx,[rbx+8]
        constexpr uint8_t kReadsDuration[] = { 0x0F, 0xB6, 0x43, 0x0C, 0x24, 0x07 }; // movzx/and 7

        constexpr int kEffectItemProperty = 0x5B;
        constexpr int kEffectDamageResistance = 0x02;
        constexpr int kDurationMask = 0x07;
        constexpr int kDurationTemporary = 0x01;

        // ---- State ----------------------------------------------------------------------------

        using AddObjectFunc = void (*)(uint8_t* master, uint8_t* object, int aiLevel);
        using AsItemFunc = uint8_t* (*)(uint8_t* object);

        uint8_t* const* g_appManager = nullptr;
        uint32_t g_masterOffset = 0;
        AddObjectFunc g_addObject = nullptr;

        struct Pending
        {
            const void* effect;
            bool safe;
        };

        // ApplyEffect can nest (an effect that applies another). Never allocates.
        struct SafetyStack
        {
            Pending entries[32];
            uint32_t depth;
        };
        thread_local SafetyStack t_safety{};

        struct Stats
        {
            uint64_t deferred = 0;     // items created without joining the AI list
            uint64_t registered = 0;   // items added to the AI list on their first effect
            uint64_t safeSkipped = 0;  // effects on items that needed no updating
            uint64_t unsafe = 0;       // effects on items that did
        };
        Stats g_stats{};
        Logger* g_logger = nullptr;
        int64_t g_frequency = 1;
        int64_t g_statsTicks = 0;
        int64_t g_lastLog = 0;

        constexpr size_t kListCount = 0x14;   // CServerAIMaster::m_aGameAIList's used size

        template <typename T>
        T& Field(uint8_t* base, size_t offset)
        {
            return *reinterpret_cast<T*>(base + offset);
        }

        uint8_t* Master()
        {
            uint8_t* app = *g_appManager;
            if (!app) { return nullptr; }
            uint8_t* server = Field<uint8_t*>(app, 0x08);
            if (!server) { return nullptr; }
            uint8_t* internal = Field<uint8_t*>(server, 0x08);
            if (!internal) { return nullptr; }
            return Field<uint8_t*>(internal, g_masterOffset);
        }

        uint8_t* AsItem(uint8_t* object)
        {
            auto vtable = *reinterpret_cast<void* const* const*>(object);
            return reinterpret_cast<AsItemFunc>(vtable[kAsNWSItemSlot / sizeof(void*)])(object);
        }

        bool IsSafe(const uint8_t* effect)
        {
            const int type = *reinterpret_cast<const int32_t*>(effect + kEffectType);
            const int duration = *reinterpret_cast<const uint16_t*>(effect + kEffectSubType)
                               & kDurationMask;
            return (type == kEffectItemProperty || type == kEffectDamageResistance) &&
                   duration != kDurationTemporary;
        }

        void LogLine() noexcept
        {
            try
            {
                uint8_t* master = Master();
                (*g_logger)("lazy item AI, since start: {} items created off the AI list, {} "
                            "joined it on their first effect; AI list {} objects | {} effects on "
                            "items needed updates, {} did not",
                            g_stats.deferred, g_stats.registered,
                            master ? Field<int32_t>(master, kListCount) : 0,
                            g_stats.unsafe, g_stats.safeSkipped);
            }
            catch (...)
            {
            }
        }

        /// Logs when the counts change, at most once every stats_seconds.
        void MaybeLog() noexcept
        {
            if (g_statsTicks == 0)
            {
                return;
            }

            LARGE_INTEGER now;
            ::QueryPerformanceCounter(&now);
            if (now.QuadPart - g_lastLog < g_statsTicks)
            {
                return;
            }
            g_lastLog = now.QuadPart;
            LogLine();
        }

        /// Does what the constructor used to: CServerAIMaster::AddObject(object, 0).
        void Register(uint8_t* object)
        {
            uint8_t* master = Master();
            if (!master) { return; }

            g_addObject(master, object, 0);
            ++g_stats.registered;
            MaybeLog();
        }

        // ---- What the trampolines call ---------------------------------------------------------

        /// In place of the constructor's AddObject call.
        void DeferredThunk() noexcept
        {
            ++g_stats.deferred;
            MaybeLog();
        }

        void ApplyEntryThunk(uint8_t* object, const uint8_t* effect) noexcept
        {
            if (!object || !effect || !AsItem(object))
            {
                return;
            }

            SafetyStack& s = t_safety;
            if (s.depth < std::size(s.entries))
            {
                s.entries[s.depth++] = { effect, IsSafe(effect) };
            }
            // Full: nothing is pushed, so the end finds no match and treats it as unsafe.
        }

        uint8_t* ApplyEndThunk(uint8_t* item, uint8_t* object, const void* effect) noexcept
        {
            bool safe = false;
            SafetyStack& s = t_safety;
            while (s.depth != 0)
            {
                const Pending top = s.entries[--s.depth];
                if (top.effect == effect)
                {
                    safe = top.safe;
                    break;
                }
            }

            if (safe)
            {
                ++g_stats.safeSkipped;
                return item;
            }

            ++g_stats.unsafe;
            uint32_t& flag = Field<uint32_t>(item, kShouldUpdateEffects);
            if (flag == 0)
            {
                Register(object);
            }
            flag = 1;
            return item;
        }

        uint8_t* UpdateEffectsThunk(uint8_t* item, uint32_t shouldUpdate, uint8_t* object) noexcept
        {
            uint32_t& flag = Field<uint32_t>(item, kShouldUpdateEffects);
            const uint32_t was = flag;
            flag = shouldUpdate;
            if (was == 0 && shouldUpdate != 0)
            {
                Register(object);
            }
            return item;
        }

        // ---- Locating everything ---------------------------------------------------------------

        struct Sites
        {
            uint8_t* ctorCall = nullptr;
            uint8_t* applyEntry = nullptr;
            uint8_t* applyEnd = nullptr;
            uint8_t* updateEffectsA = nullptr;
            uint8_t* updateEffectsB = nullptr;
            const uint8_t* appManager = nullptr;
            uint32_t masterOffset = 0;
            AddObjectFunc addObject = nullptr;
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

        const uint8_t* FindIn(const uint8_t* from, const uint8_t* to, std::span<const uint8_t> needle)
        {
            for (const uint8_t* p = from; p + needle.size() <= to; ++p)
            {
                if (BytesEqual(p, needle)) { return p; }
            }
            return nullptr;
        }

        bool LocateSites(NWN2AddressService* addresses, Logger& logger, Sites& sites)
        {
            uint8_t* ctor = Find(addresses, logger, kCtorPattern, "CNWSItem::CNWSItem");
            uint8_t* addObject = Find(addresses, logger, kAddObjectPattern, "CServerAIMaster::AddObject");
            uint8_t* entry = Find(addresses, logger, kApplyEntryPattern, "CNWSObject::ApplyEffect");
            uint8_t* end = Find(addresses, logger, kApplyEndPattern, "the end of ApplyEffect");
            uint8_t* uelA = Find(addresses, logger, kUpdateEffectsPatternA, "UpdateEffectListEx");
            uint8_t* uelB = Find(addresses, logger, kUpdateEffectsPatternB,
                                 "the second copy of UpdateEffectListEx");
            if (!ctor || !addObject || !entry || !end || !uelA || !uelB)
            {
                return false;
            }

            sites.ctorCall = ctor + kCtorCall;
            if (Rel32Target(sites.ctorCall, 1, 5) != addObject)
            {
                logger(Logger::Level::Error,
                       "CNWSItem::CNWSItem's call goes to 0x{:016X}, not CServerAIMaster::AddObject",
                       reinterpret_cast<uintptr_t>(Rel32Target(sites.ctorCall, 1, 5)));
                return false;
            }

            if (end <= entry || end - entry > 0x400 ||
                !FindIn(entry, end, kReadsType) || !FindIn(entry, end, kReadsDuration))
            {
                logger(Logger::Level::Error,
                       "the end of ApplyEffect is not inside the function found, or the function "
                       "does not read CGameEffect's type and duration where expected");
                return false;
            }

            sites.applyEntry = entry;
            sites.applyEnd = end + kApplyEndSite;
            sites.updateEffectsA = uelA + kUpdateEffectsSite;
            sites.updateEffectsB = uelB + kUpdateEffectsSite;
            sites.appManager = Rel32Target(ctor + kCtorAppManager, 3, 7);
            sites.masterOffset = ReadU32(ctor + kCtorMaster + 3);
            sites.addObject = reinterpret_cast<AddObjectFunc>(addObject);

            if (sites.masterOffset == 0 || sites.masterOffset >= 0x20000)
            {
                logger(Logger::Level::Error, "implausible CServerAIMaster offset 0x{:X}",
                       sites.masterOffset);
                return false;
            }
            return true;
        }

        // ---- Building the trampolines ----------------------------------------------------------

        /// At ApplyEffect's entry: arguments are live, the stack is 8 off alignment.
        Emitter BuildEntryTrampoline(const uint8_t* entry)
        {
            Emitter e;
            e.Bytes({ 0x51 });                          // push rcx               ; object
            e.Bytes({ 0x52 });                          // push rdx               ; effect
            e.Bytes({ 0x41, 0x50 });                    // push r8
            e.Bytes({ 0x41, 0x51 });                    // push r9
            e.Bytes({ 0x48, 0x83, 0xEC, 0x28 });        // sub  rsp, 28h          ; now aligned
            e.CallAbs(reinterpret_cast<const void*>(&ApplyEntryThunk));
            e.Bytes({ 0x48, 0x83, 0xC4, 0x28 });        // add  rsp, 28h
            e.Bytes({ 0x41, 0x59 });                    // pop  r9
            e.Bytes({ 0x41, 0x58 });                    // pop  r8
            e.Bytes({ 0x5A });                          // pop  rdx
            e.Bytes({ 0x59 });                          // pop  rcx
            e.Bytes(std::span<const uint8_t>(entry, kApplyEntryLength));
                                                        // mov  [rsp+10h], rbx    ; replayed
            e.JmpAbs(entry + kApplyEntryLength);        // jmp  the rest of the prologue
            return e;
        }

        Emitter BuildApplyEndTrampoline(const uint8_t* site)
        {
            Emitter e;
            e.Bytes({ 0x48, 0x8B, 0xC8 });              // mov  rcx, rax          ; CNWSItem
            e.Bytes({ 0x48, 0x8B, 0xD7 });              // mov  rdx, rdi          ; the object
            e.Bytes({ 0x4C, 0x8B, 0xC3 });              // mov  r8, rbx           ; the effect
            e.CallAbs(reinterpret_cast<const void*>(&ApplyEndThunk));   // rax = the item again
            e.JmpAbs(site + kApplyEndLength);           // jmp  the epilogue
            return e;
        }

        /// Called from the constructor; volatile registers are dead after a call.
        Emitter BuildDeferredTrampoline()
        {
            Emitter e;
            e.Bytes({ 0x48, 0x83, 0xEC, 0x28 });        // sub  rsp, 28h          ; aligned
            e.CallAbs(reinterpret_cast<const void*>(&DeferredThunk));
            e.Bytes({ 0x48, 0x83, 0xC4, 0x28 });        // add  rsp, 28h
            e.Bytes({ 0xC3 });                          // ret
            return e;
        }

        Emitter BuildUpdateEffectsTrampoline(const uint8_t* site)
        {
            Emitter e;
            e.Bytes({ 0x48, 0x8B, 0xC8 });              // mov  rcx, rax          ; CNWSItem
            e.Bytes({ 0x41, 0x8B, 0xD4 });              // mov  edx, r12d         ; the new flag
            e.Bytes({ 0x4D, 0x8B, 0xC6 });              // mov  r8, r14           ; the object
            e.CallAbs(reinterpret_cast<const void*>(&UpdateEffectsThunk));  // rax = the item
            e.JmpAbs(site + kUpdateEffectsLength);      // jmp  the epilogue
            return e;
        }
    }

    bool InstallLazyItemAI(nwn2::PluginHost host, Logger& logger, uint32_t statsSeconds)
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
            logger(Logger::Level::Error, "lazy item AI is NOT installed; the server is stock.");
            return false;
        }

        logger("item AI: constructor call 0x{:016X}, ApplyEffect 0x{:016X} / 0x{:016X}, "
               "UpdateEffectListEx 0x{:016X} and 0x{:016X}, AI master at +0x{:X}",
               reinterpret_cast<uintptr_t>(sites.ctorCall),
               reinterpret_cast<uintptr_t>(sites.applyEntry),
               reinterpret_cast<uintptr_t>(sites.applyEnd),
               reinterpret_cast<uintptr_t>(sites.updateEffectsA),
               reinterpret_cast<uintptr_t>(sites.updateEffectsB), sites.masterOffset);

        static NearRegion region;
        std::string error;
        if (!region.Allocate(sites.applyEntry, 4096, error))
        {
            logger(Logger::Level::Error, "lazy item AI is NOT installed: {}", error);
            return false;
        }

        struct Patch
        {
            uint8_t* site;
            size_t length;
            uint8_t* code;
        };
        Patch patches[4]{};
        size_t count = 0;
        bool placed = true;

        auto place = [&](uint8_t* site, size_t length, const Emitter& code) {
            uint8_t* at = region.Take(code.Size());
            if (!at || !InJumpRange(site, at)) { placed = false; return; }
            code.CopyTo(at);
            patches[count++] = { site, length, at };
        };

        // Order matters: the end and UpdateEffectListEx sites register items, so they go in
        // before the constructor stops doing it. The entry only records safety.
        place(sites.applyEntry, kApplyEntryLength, BuildEntryTrampoline(sites.applyEntry));
        place(sites.applyEnd, kApplyEndLength, BuildApplyEndTrampoline(sites.applyEnd));
        place(sites.updateEffectsA, kUpdateEffectsLength,
              BuildUpdateEffectsTrampoline(sites.updateEffectsA));
        place(sites.updateEffectsB, kUpdateEffectsLength,
              BuildUpdateEffectsTrampoline(sites.updateEffectsB));

        const Emitter deferred = BuildDeferredTrampoline();
        uint8_t* deferredCode = region.Take(deferred.Size());
        if (deferredCode && InJumpRange(sites.ctorCall, deferredCode))
        {
            deferred.CopyTo(deferredCode);
        }
        else
        {
            placed = false;
        }

        if (!placed || !region.Seal(error))
        {
            logger(Logger::Level::Error, "lazy item AI is NOT installed: {}",
                   placed ? error : "trampolines do not fit or are out of reach");
            return false;
        }

        LARGE_INTEGER frequency, now;
        ::QueryPerformanceFrequency(&frequency);
        ::QueryPerformanceCounter(&now);
        g_lastLog = now.QuadPart;
        g_appManager = reinterpret_cast<uint8_t* const*>(sites.appManager);
        g_masterOffset = sites.masterOffset;
        g_addObject = sites.addObject;
        g_logger = &logger;
        g_frequency = frequency.QuadPart;
        g_statsTicks = frequency.QuadPart * statsSeconds;

        for (size_t i = 0; i < count; ++i)
        {
            if (!WriteJump(patches[i].site, patches[i].length, patches[i].code, error))
            {
                // The constructor is untouched, so every item is still registered as stock; the
                // sites already written only add items that are already there.
                logger(Logger::Level::Error, "lazy item AI is NOT installed: {}", error);
                return false;
            }
        }

        // call rel32 to the counter, in place of call CServerAIMaster::AddObject.
        const auto rel = static_cast<int32_t>(deferredCode - (sites.ctorCall + 5));
        const uint8_t call[] = { 0xE8, static_cast<uint8_t>(rel), static_cast<uint8_t>(rel >> 8),
                                 static_cast<uint8_t>(rel >> 16), static_cast<uint8_t>(rel >> 24) };
        if (!WriteBytes(sites.ctorCall, call, error))
        {
            logger(Logger::Level::Error, "lazy item AI is NOT installed: {}. Items are still "
                   "registered on creation, as stock.", error);
            return false;
        }

        AddShutdownTotals(&LogLine);
        logger("lazy item AI installed: items join the AI list on their first effect that needs "
               "updates. Trampolines at 0x{:016X}.", reinterpret_cast<uintptr_t>(region.Base()));
        return true;
    }
}
