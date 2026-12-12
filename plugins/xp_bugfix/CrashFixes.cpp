// CrashFixes: upstream xp_bugfix's null-dereference guards, ported to the 64-bit NWN2:EE server.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// Each guard replaces a few instructions just before an unchecked pointer is used with a jump to a
// trampoline that tests the pointer, replays the instructions on the good path, and on the bad path
// takes a failure exit the function already has - the same exit the engine uses for a nearby error
// of the same kind - and records that it happened. Nothing is invented: each skip target is read
// from a branch the stock code already contains, as upstream's were.
//
// Five of upstream's seventeen were fixed by the vendor (1.21.1549 and 1.23.1763); the rest are
// verified present in the shipped x64 binary. See CRASH-FIX-TRIAGE.md. Ported so far:
//
//   InventoryUnequip  upstream #6   CNWSMessage::HandlePlayerToServerInventoryMessage
//       A client asks to unequip while it has no game object (not zoned in yet, or leaving).
//       CNWSPlayer::GetGameObject returns NULL and the next instruction reads its vtable.
//       Remotely triggerable. Skip: the handler's own "unequip failed" reply.
//
//   LevelUpBadFeat    upstream #10  CNWSCreatureStats::ValidateLevelUp
//       A level-up names a feat id the rules do not have - a hostile client, or a character saved
//       under an older feat.2da than the one now in the haks. The x64 build inlines GetFeat and
//       only sets the feat pointer when the id is valid, so the loop then reads +0x8C through a
//       stale or null pointer. Skip: fail the level-up with 0xE244, the code ValidateLevelUp
//       already returns for an invalid level-up. Logs the feat id, which upstream did not.
//
//   LevelUpNoLuo      upstream #12  CNWSMessage::HandlePlayerToServerLevelUpMessage
//       The player has no level-up object for the id in the message. CNWSPlayer's lookup returns
//       NULL and the handler reads [rax+50h]. Skip: the bookkeeping the handler would have done,
//       straight to its next step, exactly as upstream.
//
//   ExchangeItem      upstream #7   ExecuteCommandActionExchangeItem (ActionGiveItem/TakeItem)
//       The calling object is not a CNWSObject - a script run on an area or the module calls
//       ActionGiveItem. AsNWSObject returns NULL and is used as `this`. Skip: the command's own
//       early return, as when the item does not exist.
//
//   AcquireItem       upstream #8   CNWSItem::AcquireItem
//       An item that is not a container is asked to take another item. Its item repository is
//       NULL and goes straight into the slot search. Skip: the function's "could not acquire".
//
//   DropTurdAutomap   upstream #11  CNWSPlayer::DropTURD
//       A player leaves while their creature has no automap data. The stock code checks the
//       pointer for one field and then reads the next without it. Skip: the inlined automap copy
//       into the TURD, which then keeps its empty automap - upstream skipped the same copy.
//
//   UpdateCollider    upstream #2   NWN2_Collider::UpdateCollider
//       The collider has no AABB manager - "tends to happen when a creature dies while
//       polymorphed". Skip: the function's own return for "nothing to update".
//
//   PathfinderList    upstream CalcPositionLoop0/1   NWN2_JStar::SearchStep, both ends
//       When a search finishes, SearchStep walks its node list from tail to head by `next`,
//       setting each node's `prev`. A node is sometimes returned to the node pool while still in
//       the list (upstream never found where), and then the walk loops forever (the server
//       hangs), reaches NULL, or runs off into the pool's free list to its end marker,
//       0xDEADBEEFDEADBEEF on x64 (the server crashes). The loop is replaced by the same walk with
//       those three checks; on any of them it stops, logs, and SearchStep carries on, as
//       upstream's SafeInitPositionList did. Upstream found loops with a std::set of every node
//       visited, allocating per node on every search; this uses Brent's cycle detection instead -
//       two pointers, no allocation, and still at most about twice the list's length in steps.
//       Brent has to come back round a loop to see it, so it may write a node's prev a second
//       time first - a value the stock walk, going round forever, writes too. Upstream's set
//       stopped one node sooner. Nothing else differs.
//
//   NetFrameLength    upstream CheckUncompress0     CExoNetPacketWindow<...>::UnpacketizeFullMessages
//       A frame from a peer holds one or more messages, each with a 12-byte header that gives its
//       own length. The stock loop takes that length on trust: a message claiming more bytes than
//       the frame has left makes the server read past the frame (into whatever follows on the
//       heap, which it then treats as a message), and the "bytes left" counter then underflows
//       and the next message is read from up to 4 GB before the frame - a crash. A 32-bit length
//       of 0xFFFFFFF4 or more wraps to a message of 0 bytes and the loop never ends - a hang.
//       Any peer that has done the connection handshake can send this; no login is needed.
//       EE has the loop twice, one copy per transport (UDP and AML); both are replaced by the same
//       walk with the two missing checks. On a bad message the rest of that frame is dropped and
//       the server then consumes the frame as usual. (Upstream returned "no message" instead,
//       which left the bad frame at the head of the queue to be met again on every poll.)
//
//       Upstream's other half, CheckUncompress1 - an unchecked zlib result - is already fixed in
//       EE: its UncompressMessage checks the header, caps the size at 4 MB, retries a failed
//       inflate once with a doubled buffer, and on failure frees the buffer and drops the
//       message itself. The callers ignore its result, which is harmless now.
//
//   OutOfAmmo         upstream ResolveSafeProjectileItemPatch   CNWSCreature::ResolveSafeProjectile
//       The ammunition slot is empty; the item lookup returns NULL and its id is read.
//       Skip: the function's own return.
//
//   WalkmeshIndex     upstream FindFace hook   NWN2_AreaSurfaceMesh::FindFace and IsValid
//       A point on or past the edge of the area gives a tile index outside the tile grid, which
//       is then used unchecked. Skip: that tile, as upstream (it returned "no face").
//
// Three more are changes in place, with no bad path to report (see "In-place fixes" below):
// PathfinderUnqueue, SpellListCount and FamiliarAutomap.
//
// Upstream #9 (CItemRepository::GetItemPtrInRepository) is not here: on x64 the function tests the
// item pointer before using it (+0x697BAB), so the bug is not in this build.
//
// Every trampoline's bad path calls the logger through a wrapper that saves every volatile
// register, the flags and xmm0-5, and realigns the stack, so the engine sees nothing change but
// the branch it took.
#include "CrashFixes.h"
#include "CodePatch.h"
#include "ShutdownReport.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstring>
#include <format>
#include <string>
#include <vector>

namespace xpbugfix
{
    namespace
    {
        // ---- What the bad paths report ---------------------------------------------------------

        enum FixId : uint32_t
        {
            kInventoryUnequip,
            kLevelUpBadFeat,
            kLevelUpNoLuo,
            kExchangeItem,
            kAcquireItem,
            kDropTurdAutomap,
            kUpdateCollider,
            kPathfinderList,
            kNetFrameLength,
            kOutOfAmmo,
            kWalkmeshIndex,
            kFixCount
        };

        struct FixInfo
        {
            const char* name;
            const char* what;
            const char* detail;           // printf-style name for the detail value, or null
        };

        constexpr FixInfo kFixes[kFixCount] = {
            { "InventoryUnequip", "inventory message from a player with no game object", nullptr },
            { "LevelUpBadFeat", "level-up with a feat id the rules do not define", "feat id" },
            { "LevelUpNoLuo", "level-up message for a level-up object the player does not have",
              nullptr },
            { "ExchangeItem", "ActionGiveItem/ActionTakeItem run by something that is not an object",
              nullptr },
            { "AcquireItem", "an item that is not a container was asked to take an item", nullptr },
            { "DropTurdAutomap", "player left with no automap data; the TURD keeps no automap",
              nullptr },
            { "UpdateCollider", "collider with no AABB manager (died while polymorphed?)", nullptr },
            { "PathfinderList", "a pathfinding node list was broken; the walk was stopped",
              "kind (1 = loop, 2 = NULL link, 3 = into the node pool's free list, 4 = no tail)" },
            { "NetFrameLength", "a peer sent a message longer than its frame; the rest of the frame "
              "was dropped", "kind (1 = longer than the bytes left, 2 = fewer than 12 bytes left)" },
            { "OutOfAmmo", "a ranged attack with no ammunition equipped", nullptr },
            { "WalkmeshIndex", "a walkmesh lookup outside the area's tile grid; that tile was "
              "skipped", "tile index" },
        };

        struct FixState
        {
            std::atomic<uint64_t> count{ 0 };
            std::atomic<uint64_t> lastLog{ 0 };
        };

        FixState g_state[kFixCount];
        Logger* g_logger = nullptr;

        /// Called on every bad path. Logs the first occurrence, then at most once a minute.
        void Avoided(uint32_t fix, uint64_t detail) noexcept
        {
            if (fix >= kFixCount || !g_logger)
            {
                return;
            }

            FixState& state = g_state[fix];
            const uint64_t count = ++state.count;
            const uint64_t now = ::GetTickCount64();
            uint64_t last = state.lastLog.load();

            if (count != 1 && now - last < 60'000)
            {
                return;
            }
            if (!state.lastLog.compare_exchange_strong(last, now) && count != 1)
            {
                return;
            }

            const FixInfo& info = kFixes[fix];
            try
            {
                if (info.detail)
                {
                    (*g_logger)(Logger::Level::Warning, "crash avoided: {} - {} ({} {}). {} time(s) "
                                "since start.", info.name, info.what, info.detail, detail, count);
                }
                else
                {
                    (*g_logger)(Logger::Level::Warning, "crash avoided: {} - {}. {} time(s) since "
                                "start.", info.name, info.what, count);
                }
            }
            catch (...)
            {
            }
        }

        void LogTotals() noexcept
        {
            try
            {
                std::string line;
                for (uint32_t fix = 0; fix < kFixCount; ++fix)
                {
                    if (const uint64_t count = g_state[fix].count.load(); count != 0)
                    {
                        line += std::format("{}{} {}", line.empty() ? "" : ", ", kFixes[fix].name,
                                            count);
                    }
                }
                (*g_logger)("crash fixes, since start: {}", line.empty() ? "none fired" : line);
            }
            catch (...)
            {
            }
        }

        /// Calls Avoided(fix, <detail register>) leaving every register and the flags as they
        /// were. `detailToRdx` is one instruction moving the detail into rdx, or empty for 0.
        void EmitReport(Emitter& e, FixId fix, std::initializer_list<uint8_t> detailToRdx)
        {
            e.Bytes({ 0x9C });                          // pushfq
            e.Bytes({ 0x50, 0x51, 0x52 });              // push rax ; push rcx ; push rdx
            e.Bytes({ 0x41, 0x50, 0x41, 0x51 });        // push r8  ; push r9
            e.Bytes({ 0x41, 0x52, 0x41, 0x53 });        // push r10 ; push r11
            e.Bytes({ 0x55 });                          // push rbp
            e.Bytes({ 0x48, 0x8B, 0xEC });              // mov  rbp, rsp
            e.Bytes({ 0x48, 0x83, 0xE4, 0xF0 });        // and  rsp, -16          ; align
            e.Bytes({ 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00 });  // sub rsp, 80h ; shadow + xmm
            e.Bytes({ 0x66, 0x0F, 0x7F, 0x44, 0x24, 0x20 });  // movdqa [rsp+20h], xmm0
            e.Bytes({ 0x66, 0x0F, 0x7F, 0x4C, 0x24, 0x30 });  // movdqa [rsp+30h], xmm1
            e.Bytes({ 0x66, 0x0F, 0x7F, 0x54, 0x24, 0x40 });  // movdqa [rsp+40h], xmm2
            e.Bytes({ 0x66, 0x0F, 0x7F, 0x5C, 0x24, 0x50 });  // movdqa [rsp+50h], xmm3
            e.Bytes({ 0x66, 0x0F, 0x7F, 0x64, 0x24, 0x60 });  // movdqa [rsp+60h], xmm4
            e.Bytes({ 0x66, 0x0F, 0x7F, 0x6C, 0x24, 0x70 });  // movdqa [rsp+70h], xmm5
            if (detailToRdx.size() != 0)
            {
                e.Bytes(detailToRdx);                   // mov  rdx, <detail>
            }
            else
            {
                e.Bytes({ 0x33, 0xD2 });                // xor  edx, edx
            }
            e.Bytes({ 0xB9 });                          // mov  ecx, fix
            e.U32(fix);
            e.CallAbs(reinterpret_cast<const void*>(&Avoided));
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x44, 0x24, 0x20 });  // movdqa xmm0, [rsp+20h]
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x4C, 0x24, 0x30 });  // movdqa xmm1, [rsp+30h]
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x54, 0x24, 0x40 });  // movdqa xmm2, [rsp+40h]
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x5C, 0x24, 0x50 });  // movdqa xmm3, [rsp+50h]
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x64, 0x24, 0x60 });  // movdqa xmm4, [rsp+60h]
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x6C, 0x24, 0x70 });  // movdqa xmm5, [rsp+70h]
            e.Bytes({ 0x48, 0x8B, 0xE5 });              // mov  rsp, rbp
            e.Bytes({ 0x5D });                          // pop  rbp
            e.Bytes({ 0x41, 0x5B, 0x41, 0x5A });        // pop  r11 ; pop r10
            e.Bytes({ 0x41, 0x59, 0x41, 0x58 });        // pop  r9  ; pop r8
            e.Bytes({ 0x5A, 0x59, 0x58 });              // pop  rdx ; pop rcx ; pop rax
            e.Bytes({ 0x9D });                          // popfq
        }

        // ---- Locating ---------------------------------------------------------------------------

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

        struct Patch
        {
            const char* name;
            uint8_t* site;
            size_t length;
            Emitter code;
        };

        // ---- InventoryUnequip (#6) ----------------------------------------------------------------
        //
        //   6FE19A  mov  rcx, rsi
        //   6FE19D  call CNWSPlayer::GetGameObject            ; NULL if not zoned in
        //   6FE1A2  mov  rdx, [rax]                           ; <- patched, 6 bytes
        //   6FE1A5  mov  rcx, rax
        //   6FE1A8  call [rdx+0D0h]                           ; AsNWSCreature
        //   6FE1AE  mov  rbx, rax
        //   6FE1B1  test rax, rax
        //   6FE1B4  je   6FE234                               ; the "unequip failed" reply

        constexpr const char* kInventoryPattern =
            "48 8B CE E8 ?? ?? ?? ?? 48 8B 10 48 8B C8 FF 92 D0 00 00 00 48 8B D8 48 85 C0 0F 84";
        constexpr size_t kInventorySite = 0x08;
        constexpr size_t kInventoryLength = 6;
        constexpr size_t kInventoryFailJe = 0x1A;

        bool LocateInventory(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kInventoryPattern,
                               "the unequip case of HandlePlayerToServerInventoryMessage");
            if (!at) { return false; }

            uint8_t* site = at + kInventorySite;
            const uint8_t* fail = Rel32Target(at + kInventoryFailJe, 2, 6);

            Emitter e;
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax          ; game object
            e.Bytes({ 0x74, 0x14 });                    // jz   bad               ; over the next 20
            e.Bytes(std::span<const uint8_t>(site, kInventoryLength));
                                                        // mov  rdx,[rax] ; mov rcx,rax
            e.JmpAbs(site + kInventoryLength);          // jmp  call [rdx+0D0h]
            // bad:
            EmitReport(e, kInventoryUnequip, {});
            e.JmpAbs(fail);                             // jmp  the "unequip failed" reply

            out.push_back({ kFixes[kInventoryUnequip].name, site, kInventoryLength, std::move(e) });
            return true;
        }

        // ---- LevelUpBadFeat (#10) -----------------------------------------------------------------
        //
        // GetFeat, inlined; r12 = the feat id, rax = CNWSRules:
        //
        //   5CB73E  cmp  r12w, [rax+180h]          ; <- patched, 10 bytes (cmp + jae)
        //   5CB746  jae  5CB778                    ; id out of range  -> rbp left as it was
        //   5CB748  lea  rcx,[r12+r12*2] ; shl rcx,6 ; add rcx,[rax+158h]
        //   5CB757  cmp  dword ptr [rcx+84h], 0 ; jne 5CB778    ; removed
        //   5CB760  cmp  dword ptr [rcx+80h], 0 ; je  5CB778    ; never defined
        //   5CB769  lea  rbp,... ; rbp = the feat             ; <- valid
        //   5CB778  ...
        //   5CB82A  mov  ecx, [rbp+8Ch]                         ; the crash
        //   ...
        //   5CB7D4  jae  5CBC6C                    ; an existing failure exit in the same loop:
        //   5CBC6C  mov  eax, 102AEh ; jmp 5CB470  ; 5CB470 restores r13 and returns
        //
        // The trampoline repeats the three checks with the bytes copied from the site, goes on to
        // 5CB769 when the feat is valid, and otherwise returns 0xE244 through 5CB470.

        constexpr const char* kLevelUpFeatPattern =
            "48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 01 FF 10 66 44 3B A0 ?? ?? ?? ?? 73 30 "
            "4B 8D 0C 64 48 C1 E1 06 48 03 88 ?? ?? ?? ?? 83 B9 ?? ?? ?? ?? 00 75 18 "
            "83 B9 ?? ?? ?? ?? 00 74 0F 4B 8D 2C 64 48 C1 E5 06 48 03 A8 ?? ?? ?? ?? "
            "48 83 7C 24 78 00 74 7E 48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 01 FF 10 "
            "B8 45 07 00 00 66 41 3B C4 77 63 66 44 3B E6 73 07 BE 01 00 00 00 EB 10 "
            "B8 C9 08 00 00 66 44 3B E0 73 6F BE 02 00 00 00 48 8B 05 ?? ?? ?? ?? "
            "48 8B 48 08 48 8B 01 FF 50 38 48 8B 4C 24 78 8B 49 08 83 F9 60 0F 83";
        constexpr size_t kFeatCount = 0x10;          // cmp r12w,[rax+disp32], 8 bytes
        constexpr size_t kFeatSiteLength = 10;       // and the jae
        constexpr size_t kFeatAddress = 0x1A;        // lea/shl/add/cmp [rcx+84h], 22 bytes
        constexpr size_t kFeatDefined = 0x32;        // cmp [rcx+80h], 7 bytes
        constexpr size_t kFeatValid = 0x3B;          // lea rbp,...
        constexpr size_t kFeatLoopExit = 0xA6;       // jae <mov eax,102AEh ; jmp exit>
        constexpr uint32_t kInvalidLevelUp = 0xE244;

        // The exit both failure paths use: restore r13, then the epilogue.
        constexpr uint8_t kFeatExitBytes[] = { 0x4C, 0x8B, 0xAC, 0x24, 0xA8, 0x00, 0x00, 0x00,
                                               0x48, 0x81, 0xC4, 0xB0, 0x00, 0x00, 0x00 };

        bool LocateLevelUpFeat(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kLevelUpFeatPattern,
                               "the feat check in CNWSCreatureStats::ValidateLevelUp");
            if (!at) { return false; }

            const uint8_t* failBlock = Rel32Target(at + kFeatLoopExit, 2, 6);
            if (failBlock[0] != 0xB8 || failBlock[5] != 0xE9)
            {
                logger(Logger::Level::Error, "ValidateLevelUp's loop exit is {}, not mov eax ; jmp",
                       HexBytes(failBlock, 10));
                return false;
            }
            const uint8_t* exit = Rel32Target(failBlock + 5, 1, 5);
            if (!BytesEqual(exit, kFeatExitBytes))
            {
                logger(Logger::Level::Error, "ValidateLevelUp's exit is {}, not the r13 restore",
                       HexBytes(exit, sizeof(kFeatExitBytes)));
                return false;
            }

            uint8_t* site = at + kFeatCount;

            Emitter e;
            e.Bytes(std::span<const uint8_t>(at + kFeatCount, 8));     // cmp r12w,[rax+count]
            e.Bytes({ 0x73, 0x2F });                    // jae  bad               ; over the next 47
            e.Bytes(std::span<const uint8_t>(at + kFeatAddress, 22));
                                                        // lea/shl/add rcx ; cmp [rcx+84h],0
            e.Bytes({ 0x75, 0x17 });                    // jne  bad               ; removed
            e.Bytes(std::span<const uint8_t>(at + kFeatDefined, 7));   // cmp [rcx+80h],0
            e.Bytes({ 0x74, 0x0E });                    // je   bad               ; never defined
            e.JmpAbs(at + kFeatValid);                  // jmp  lea rbp,...       ; valid feat
            // bad:
            EmitReport(e, kLevelUpBadFeat, { 0x49, 0x8B, 0xD4 });       // mov rdx, r12
            e.Bytes({ 0xB8 });                          // mov  eax, 0E244h
            e.U32(kInvalidLevelUp);
            e.JmpAbs(exit);                             // jmp  restore r13 ; epilogue

            out.push_back({ kFixes[kLevelUpBadFeat].name, site, kFeatSiteLength, std::move(e) });
            return true;
        }

        // ---- LevelUpNoLuo (#12) -------------------------------------------------------------------
        //
        //   702CAA  mov  edx, [r12+3Ch] ; mov rcx, r12
        //   702CB2  call CNWSPlayer::GetLevelUpObject?          ; NULL if not found
        //   702CB7  cmp  dword ptr [rax+50h], 0     ; <- patched, 6 bytes (cmp + jle)
        //   702CBB  jle  702CC7
        //   702CBD  mov  rax,[rax+48h] ; mov rcx,[rax] ; inc byte ptr [rcx+2]
        //   702CC7  mov  rcx, rbp                    ; the handler's next step

        constexpr const char* kLevelUpLuoPattern =
            "8B D8 41 8B 54 24 3C 49 8B CC E8 ?? ?? ?? ?? 83 78 50 00 7E 0A 48 8B 40 48 "
            "48 8B 08 FE 41 02";
        constexpr size_t kLuoSite = 0x0F;
        constexpr size_t kLuoLength = 6;
        constexpr size_t kLuoNext = 0x1F;           // past inc byte ptr [rcx+2]

        bool LocateLevelUpLuo(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kLevelUpLuoPattern,
                               "the LUO update in HandlePlayerToServerLevelUpMessage");
            if (!at) { return false; }

            uint8_t* site = at + kLuoSite;

            Emitter e;
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax          ; the LUO
            e.Bytes({ 0x74, 0x22 });                    // jz   bad               ; over the next 34
            e.Bytes(std::span<const uint8_t>(site, 4)); // cmp  dword ptr [rax+50h], 0
            e.Bytes({ 0x7E, 0x0E });                    // jle  skip              ; over the next 14
            e.JmpAbs(site + kLuoLength);                // jmp  mov rax,[rax+48h]
            // skip:
            e.JmpAbs(at + kLuoNext);                    // jmp  the next step, as stock
            // bad:
            EmitReport(e, kLevelUpNoLuo, {});
            e.JmpAbs(at + kLuoNext);                    // jmp  the next step

            out.push_back({ kFixes[kLevelUpNoLuo].name, site, kLuoLength, std::move(e) });
            return true;
        }

        // ---- ExchangeItem (#7) -------------------------------------------------------------------
        //
        //   780ED0  test rax, rax ; je ...          ; the calling object
        //   780ED7  call GetItemByGameObjectID ; test rax, rax
        //   780EDF  je   780F27                     ; no item: the command's early return
        //   780EEF  mov  rcx,[rbx] ; mov rax,[rcx+78h] ; mov rcx,rbx ; call rax   ; AsNWSObject
        //   780EFB  mov  [rsp+28h], ebp             ; <- patched, 7 bytes
        //   780EFF  mov  r8d, r14d
        //   ...     mov  rcx, rax ; call AddGiveItemActions / AddTakeItemActions

        constexpr const char* kExchangePattern =
            "48 85 C0 74 ?? 8B D7 E8 ?? ?? ?? ?? 48 85 C0 74 46 48 8B 0D ?? ?? ?? ?? "
            "0F B6 B1 ?? ?? ?? ?? 48 8B 0B 48 8B 41 78 48 8B CB FF D0 89 6C 24 28 45 8B C6 "
            "40 88 74 24 20 8B D7 48 8B C8 41 81 FF 87 00 00 00";
        constexpr size_t kExchangeNoItemJe = 0x0F;   // je rel8 to the early return
        constexpr size_t kExchangeSite = 0x2B;
        constexpr size_t kExchangeLength = 7;

        bool LocateExchange(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kExchangePattern,
                               "the AsNWSObject call in ExecuteCommandActionExchangeItem");
            if (!at) { return false; }

            uint8_t* site = at + kExchangeSite;
            const uint8_t* fail = at + kExchangeNoItemJe + 2
                                + static_cast<int8_t>(at[kExchangeNoItemJe + 1]);

            Emitter e;
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax          ; CNWSObject
            e.Bytes({ 0x74, 0x15 });                    // jz   bad               ; over the next 21
            e.Bytes(std::span<const uint8_t>(site, kExchangeLength));
                                                        // mov [rsp+28h],ebp ; mov r8d,r14d
            e.JmpAbs(site + kExchangeLength);           // jmp  back
            // bad:
            EmitReport(e, kExchangeItem, {});
            e.JmpAbs(fail);                             // jmp  the command's early return

            out.push_back({ kFixes[kExchangeItem].name, site, kExchangeLength, std::move(e) });
            return true;
        }

        // ---- AcquireItem (#8) --------------------------------------------------------------------
        //
        //   69A27A  lea  rcx,[r15+748h] ; mov rdx,[rcx] ; call [rdx+218h]   ; GetItemRepository
        //   69A28A  mov  rdx, [rdi]                 ; <- patched, 8 bytes
        //   69A28D  lea  r8, [rsp+30h]
        //   69A292  mov  rcx, rax ; xor r9d,r9d ; mov r14, rax
        //   69A29B  call <find a slot>             ; rcx = the repository
        //   69A2A0  test eax, eax
        //   69A2A2  je   69A4C3                     ; "could not acquire": return 0

        constexpr const char* kAcquirePattern =
            "49 8D 8F 48 07 00 00 48 8B 11 FF 92 18 02 00 00 48 8B 17 4C 8D 44 24 30 "
            "48 8B C8 45 33 C9 4C 8B F0 E8 ?? ?? ?? ?? 85 C0 0F 84";
        constexpr size_t kAcquireSite = 0x10;
        constexpr size_t kAcquireLength = 8;
        constexpr size_t kAcquireFailJe = 0x28;

        bool LocateAcquire(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kAcquirePattern,
                               "the repository use in CNWSItem::AcquireItem");
            if (!at) { return false; }

            uint8_t* site = at + kAcquireSite;
            const uint8_t* fail = Rel32Target(at + kAcquireFailJe, 2, 6);

            Emitter e;
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax          ; repository
            e.Bytes({ 0x74, 0x16 });                    // jz   bad               ; over the next 22
            e.Bytes(std::span<const uint8_t>(site, kAcquireLength));
                                                        // mov rdx,[rdi] ; lea r8,[rsp+30h]
            e.JmpAbs(site + kAcquireLength);            // jmp  back
            // bad:
            EmitReport(e, kAcquireItem, {});
            e.JmpAbs(fail);                             // jmp  return 0

            out.push_back({ kFixes[kAcquireItem].name, site, kAcquireLength, std::move(e) });
            return true;
        }

        // ---- DropTurdAutomap (#11) ---------------------------------------------------------------
        //
        //   4FFE15  call CNWSPlayer::GetGameObject ; ... call [rdx+0D0h]   ; AsNWSCreature
        //   4FFE29  mov  rdi, [rax+860h]            ; the creature's automap data
        //   4FFE30  test rdi, rdi                   ; <- patched, 10 bytes
        //   4FFE33  jne  4FFE3A
        //   4FFE35  xor  r14d, r14d ; jmp 4FFE3E    ; NULL: checked for this field only...
        //   4FFE3A  mov  r14, [rdi+30h]
        //   4FFE3E  movsxd rbx, dword ptr [rdi+38h] ; ...and read anyway here
        //   ...     the copy into the TURD, inlined
        //   4FFEAF  jle  4FFF84                     ; no areas: skip the copy loop
        //   4FFF84  ...                             ; the rest of DropTURD - reads none of the
        //                                           ; copy's registers

        constexpr const char* kTurdPattern =
            "49 8B CD E8 ?? ?? ?? ?? 48 8B 10 48 8B C8 FF 92 D0 00 00 00 48 8B B8 ?? ?? ?? ?? "
            "48 85 FF 75 05 45 33 F6 EB 04 4C 8B 77 30 48 63 5F 38 48 8B CE E8 ?? ?? ?? ?? "
            "89 9E ?? ?? ?? ?? 48 8B EB B8 04 00 00 00 48 F7 E3 48 C7 C3 FF FF FF FF "
            "48 0F 40 C3 41 B8 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8B C8 FF 15 ?? ?? ?? ?? "
            "48 89 86 ?? ?? ?? ?? B8 08 00 00 00 48 F7 E5 48 0F 40 C3 41 B8 ?? ?? ?? ?? "
            "48 8D 15 ?? ?? ?? ?? 48 8B C8 FF 15 ?? ?? ?? ?? 48 89 86 ?? ?? ?? ?? "
            "48 85 ED 0F 8E";
        constexpr size_t kTurdSite = 0x1B;
        constexpr size_t kTurdLength = 10;
        constexpr size_t kTurdLoadR14 = 0x25;        // mov r14,[rdi+30h], 4 bytes
        constexpr size_t kTurdResume = 0x29;
        constexpr size_t kTurdSkipJle = 0x9A;        // jle rel32 past the copy

        bool LocateTurd(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kTurdPattern,
                               "the automap copy in CNWSPlayer::DropTURD");
            if (!at) { return false; }

            uint8_t* site = at + kTurdSite;
            const uint8_t* afterCopy = Rel32Target(at + kTurdSkipJle, 2, 6);

            Emitter e;
            e.Bytes({ 0x48, 0x85, 0xFF });              // test rdi, rdi          ; automap data
            e.Bytes({ 0x74, 0x12 });                    // jz   bad               ; over the next 18
            e.Bytes(std::span<const uint8_t>(at + kTurdLoadR14, 4));    // mov r14,[rdi+30h]
            e.JmpAbs(at + kTurdResume);                 // jmp  movsxd rbx,[rdi+38h]
            // bad:
            EmitReport(e, kDropTurdAutomap, {});
            e.JmpAbs(afterCopy);                        // jmp  past the automap copy

            out.push_back({ kFixes[kDropTurdAutomap].name, site, kTurdLength, std::move(e) });
            return true;
        }

        // ---- UpdateCollider (#2) -----------------------------------------------------------------
        //
        //   9383B4  mov  r10, rcx ; test r8b, r8b ; jne ...
        //   9383BC  test dword ptr [rcx+8], 100024h ; je ...
        //   9383C5  cmp  byte ptr [rcx+500h], r8b
        //   9383CC  je   938449                     ; nothing to update: return
        //   ...
        //   9383F7  imul rcx, rax, 88h              ; this collider's AABB index * 0x88
        //   9383FE  mov  rax, [r10+508h]            ; <- patched, 7 bytes: m_pAABBMgr
        //   938405  add  rcx, [rax+10h]             ; the crash when it is NULL

        constexpr const char* kColliderPattern =
            "4C 8B D1 45 84 C0 75 19 F7 41 08 24 00 10 00 74 10 44 38 81 ?? ?? ?? ?? 74 7B "
            "44 88 81 ?? ?? ?? ?? 48 81 C1 ?? ?? ?? ?? E8 ?? ?? ?? ?? 49 8D 4A 10 E8 ?? ?? ?? ?? "
            "41 8B 82 ?? ?? ?? ?? F2 41 0F 10 42 28 48 69 C8 88 00 00 00 49 8B 82 ?? ?? ?? ?? "
            "48 03 48 10";
        constexpr size_t kColliderReturnJe = 0x18;   // je rel8 to the return
        constexpr size_t kColliderSite = 0x4A;
        constexpr size_t kColliderLength = 7;

        bool LocateCollider(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kColliderPattern, "NWN2_Collider::UpdateCollider");
            if (!at) { return false; }

            uint8_t* site = at + kColliderSite;
            const uint8_t* done = at + kColliderReturnJe + 2
                                + static_cast<int8_t>(at[kColliderReturnJe + 1]);

            Emitter e;
            e.Bytes(std::span<const uint8_t>(site, kColliderLength));  // mov rax,[r10+508h]
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax          ; AABB manager
            e.Bytes({ 0x74, 0x0E });                    // jz   bad               ; over the next 14
            e.JmpAbs(site + kColliderLength);           // jmp  add rcx,[rax+10h]
            // bad:
            EmitReport(e, kUpdateCollider, {});
            e.JmpAbs(done);                             // jmp  the function's return

            out.push_back({ kFixes[kUpdateCollider].name, site, kColliderLength, std::move(e) });
            return true;
        }

        // ---- PathfinderList (CalcPositionLoop0/1) ------------------------------------------------
        //
        // The two ends of NWN2_JStar::SearchStep, r?? = the node just found, rdi = the search:
        //
        //   2A5BF2  cmp  r13, [rdi+30h] ; je 2A5C20         ; already at the head: nothing to do
        //   2A5BF8  ... call <insert the node>
        //   2A5C03  mov  rcx, [rdi+38h]          ; <- patched, 29 bytes: the whole loop
        //   2A5C07  mov  rax, [rcx]              ;    prev = tail, cur = tail->next
        //   2A5C10  mov  [rax+8], rcx            ;    loop: cur->prev = prev
        //   2A5C14  mov  rcx, rax ; mov rax,[rax] ;          prev = cur ; cur = cur->next
        //   2A5C1A  cmp  rcx, [rdi+30h] ; jne 2A5C10        ; until prev == head
        //   2A5C20  ...                          ;    resume: state = 2, return 2
        //
        // and the same at 2A60B6 (26 bytes, a 3-byte nop) resuming at 2A60D0 with state 3. Every
        // volatile register is dead at both resume points, and the stack is SearchStep's own.

        struct PathNode
        {
            PathNode* next;
            PathNode* prev;
        };

        constexpr size_t kSearchHead = 0x30;
        constexpr size_t kSearchTail = 0x38;
        constexpr uintptr_t kPoolFreeListEnd = 0xDEADBEEFDEADBEEFull;

        /// The stock walk, with the three checks. Never allocates.
        void LinkPathList(uint8_t* search) noexcept
        {
            PathNode* const head = *reinterpret_cast<PathNode**>(search + kSearchHead);
            PathNode* prev = *reinterpret_cast<PathNode**>(search + kSearchTail);
            if (!prev)
            {
                Avoided(kPathfinderList, 4);
                return;
            }

            // Brent: `mark` stays put for `power` steps, then jumps to the current node and
            // `power` doubles. Once the walk is inside a cycle and `power` is at least the cycle's
            // length, it comes back round to `mark`.
            const PathNode* mark = prev;
            size_t power = 1;
            size_t steps = 0;

            PathNode* cur = prev->next;
            for (;;)
            {
                if (!cur)
                {
                    Avoided(kPathfinderList, 2);
                    return;
                }
                if (reinterpret_cast<uintptr_t>(cur) == kPoolFreeListEnd)
                {
                    Avoided(kPathfinderList, 3);
                    return;
                }
                if (cur == mark)
                {
                    Avoided(kPathfinderList, 1);
                    return;
                }

                cur->prev = prev;
                if (cur == head)
                {
                    return;
                }

                if (++steps == power)
                {
                    mark = cur;
                    power <<= 1;
                    steps = 0;
                }

                prev = cur;
                cur = cur->next;
            }
        }

        constexpr const char* kSearchLeftPattern =
            "4C 3B 6F 30 74 28 49 8B D5 48 8B CF E8 ?? ?? ?? ?? 48 8B 4F 38 48 8B 01 "
            "66 0F 1F 44 00 00 48 89 48 08 48 8B C8 48 8B 00 48 3B 4F 30 75 F0 "
            "4C 8B 6C 24 30 B8 02 00 00 00";
        constexpr const char* kSearchRightPattern =
            "48 3B 77 30 74 29 48 8B D6 48 8B CF E8 ?? ?? ?? ?? 48 8B 4F 38 48 8B 01 "
            "0F 1F 00 48 89 48 08 48 8B C8 48 8B 00 48 3B 4F 30 75 F0 "
            "48 8D 5F 74 48 8B 74 24 40 B8 03 00 00 00";
        constexpr size_t kSearchLoop = 0x11;          // mov rcx,[rdi+38h]
        constexpr size_t kSearchLeftResume = 0x2E;    // past jne, = the je's target
        constexpr size_t kSearchRightResume = 0x2B;   // past jne, before lea rbx,[rdi+74h]
        constexpr size_t kSearchInsertCall = 0x0C;

        Emitter BuildPathListTrampoline(const uint8_t* resume)
        {
            Emitter e;
            e.Bytes({ 0x48, 0x8B, 0xCF });              // mov  rcx, rdi          ; the search
            e.CallAbs(reinterpret_cast<const void*>(&LinkPathList));
            e.JmpAbs(resume);                           // jmp  back past the loop
            return e;
        }

        bool LocatePathfinder(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* left = Find(addresses, logger, kSearchLeftPattern,
                                 "the left-hand node walk in NWN2_JStar::SearchStep");
            uint8_t* right = Find(addresses, logger, kSearchRightPattern,
                                  "the right-hand node walk in NWN2_JStar::SearchStep");
            if (!left || !right) { return false; }

            // Both ends insert the node through the same function, and the left end's "already
            // at the head" branch lands exactly where the walk ends - which is what makes the
            // resume point right.
            if (Rel32Target(left + kSearchInsertCall, 1, 5) != Rel32Target(right + kSearchInsertCall, 1, 5) ||
                left + 6 + static_cast<int8_t>(left[5]) != left + kSearchLeftResume)
            {
                logger(Logger::Level::Error, "the two SearchStep walks do not match each other");
                return false;
            }

            out.push_back({ kFixes[kPathfinderList].name, left + kSearchLoop,
                            kSearchLeftResume - kSearchLoop,
                            BuildPathListTrampoline(left + kSearchLeftResume) });
            out.push_back({ kFixes[kPathfinderList].name, right + kSearchLoop,
                            kSearchRightResume - kSearchLoop,
                            BuildPathListTrampoline(right + kSearchRightResume) });
            return true;
        }

        // ---- NetFrameLength (CheckUncompress0) ---------------------------------------------------
        //
        // In both UnpacketizeFullMessages copies; rdi = the packet window, rbp = the frame,
        // esi = its length:
        //
        //   D03175  test esi, esi ; je D031D9       ; <- patched, 96 bytes: the whole loop
        //   D03179  mov  r14d, esi                  ;    total = remaining = esi
        //   D03180  r8 = rbp + (total - remaining)  ;    loop: the next message's header
        //   D0318B  cmp  byte ptr [r8+7], 0 ; jge   ;    bit 7: 32-bit length, else 16-bit
        //   ...     ebx = length + 0Ch
        //   D031C9  mov  r9d, ebx
        //   D031CC  call UncompressMessage(transport [rdi+8], peer [rdi+14h], r8, r9d)
        //   D031D1  sub  esi, ebx ; jne D03180      ;    remaining -= length - unchecked
        //   D031D5  mov  ebx, [rsp+58h]             ;    resume: pop the frame, free it, return 1
        //
        // and the same at D00AC5 calling the AML transport's UncompressMessage. At the resume point
        // every volatile register is dead; ebx is reloaded there from the argument's home slot,
        // where it was unchanged, which is also what the skipped je relied on.

        constexpr size_t kWindowTransport = 0x08;
        constexpr size_t kWindowPeer = 0x14;
        constexpr uint32_t kMessageHeader = 0x0C;

        using UncompressFunc = bool (*)(uint8_t* transport, uint32_t peer, const uint8_t* message,
                                        uint32_t length);
        UncompressFunc g_uncompress[2] = {};

        /// The stock loop with the two checks. Never allocates.
        template <int Transport>
        void WalkFrame(uint8_t* window, const uint8_t* frame, uint32_t total) noexcept
        {
            uint32_t remaining = total;
            while (remaining != 0)
            {
                const uint8_t* message = frame + (total - remaining);
                if (remaining < kMessageHeader)
                {
                    Avoided(kNetFrameLength, 2);
                    return;
                }

                // As stock: bit 7 of byte 7 says the length is 32 bits, bytes C D A B, high first;
                // otherwise it is 16 bits, bytes A B. Widened so a huge length cannot wrap.
                uint64_t length = (message[7] & 0x80)
                    ? (uint64_t(message[0x0C]) << 24) | (uint64_t(message[0x0D]) << 16) |
                      (uint64_t(message[0x0A]) << 8) | message[0x0B]
                    : (uint64_t(message[0x0A]) << 8) | message[0x0B];
                length += kMessageHeader;

                if (length > remaining)
                {
                    Avoided(kNetFrameLength, 1);
                    return;
                }

                g_uncompress[Transport](*reinterpret_cast<uint8_t**>(window + kWindowTransport),
                                        *reinterpret_cast<uint32_t*>(window + kWindowPeer),
                                        message, static_cast<uint32_t>(length));
                remaining -= static_cast<uint32_t>(length);
            }
        }

        // The loop is identical in both copies; only the call's displacement to that transport's
        // own UncompressMessage differs, so it is what tells them apart. A different build moves
        // the functions, no longer matches, and the fix stays out.
        constexpr const char* kFrameLoopCommon =
            "66 45 3B EE 0F 85 ?? ?? ?? ?? 85 F6 74 60 44 8B F6 0F 1F 40 00 8B C6 4D 8B C6 "
            "4C 2B C0 4C 03 C5 41 80 78 07 00 7D 1E 41 0F B6 58 0C 41 0F B6 40 0D C1 E0 10 "
            "C1 E3 18 03 D8 41 0F B6 40 0A C1 E0 08 03 D8 EB 08 41 0F B6 58 0A C1 E3 08 "
            "41 0F B6 40 0B 8B 57 14 03 D8 48 8B 4F 08 83 C3 0C 44 8B CB ";
        constexpr const char* kFrameLoopUdpTail = "E8 7F 09 00 00 2B F3 75 AB 8B 5C 24 58";
        constexpr const char* kFrameLoopAmlTail = "E8 EF 33 00 00 2B F3 75 AB 8B 5C 24 58";
        constexpr size_t kFrameLoopSite = 0x0A;      // test esi, esi
        constexpr size_t kFrameLoopCall = 0x61;      // call UncompressMessage
        constexpr size_t kFrameLoopResume = 0x6A;    // mov ebx, [rsp+58h]

        // UncompressMessage's own prologue, the same in both transports: (transport, peer,
        // message, length), refusing anything shorter than a header.
        constexpr uint8_t kUncompressPrologue[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24,
            0x18, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30,
            0x41, 0x8B, 0xE9, 0x49, 0x8B, 0xF0, 0x44, 0x8B, 0xE2, 0x4C, 0x8B, 0xF9, 0x41, 0x83,
            0xF9, 0x0C };

        template <int Transport>
        bool LocateFrameLoop(NWN2AddressService* addresses, Logger& logger, const char* tail,
                             const char* what, std::vector<Patch>& out)
        {
            const std::string pattern = std::string(kFrameLoopCommon) + tail;
            uint8_t* at = Find(addresses, logger, pattern.c_str(), what);
            if (!at) { return false; }

            const uint8_t* uncompress = Rel32Target(at + kFrameLoopCall, 1, 5);
            if (!BytesEqual(uncompress, kUncompressPrologue))
            {
                logger(Logger::Level::Error, "{} does not call UncompressMessage", what);
                return false;
            }
            g_uncompress[Transport] = reinterpret_cast<UncompressFunc>(const_cast<uint8_t*>(uncompress));

            Emitter e;
            e.Bytes({ 0x48, 0x8B, 0xCF });              // mov  rcx, rdi          ; the window
            e.Bytes({ 0x48, 0x8B, 0xD5 });              // mov  rdx, rbp          ; the frame
            e.Bytes({ 0x44, 0x8B, 0xC6 });              // mov  r8d, esi          ; its length
            e.CallAbs(reinterpret_cast<const void*>(&WalkFrame<Transport>));
            e.JmpAbs(at + kFrameLoopResume);            // jmp  mov ebx,[rsp+58h]

            out.push_back({ kFixes[kNetFrameLength].name, at + kFrameLoopSite,
                            kFrameLoopResume - kFrameLoopSite, std::move(e) });
            return true;
        }

        bool LocateNetFrame(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            std::vector<Patch> found;
            if (!LocateFrameLoop<0>(addresses, logger, kFrameLoopUdpTail,
                                    "the UDP transport's UnpacketizeFullMessages loop", found) ||
                !LocateFrameLoop<1>(addresses, logger, kFrameLoopAmlTail,
                                    "the AML transport's UnpacketizeFullMessages loop", found))
            {
                return false;
            }
            for (Patch& patch : found) { out.push_back(std::move(patch)); }
            return true;
        }

        // ---- OutOfAmmo ---------------------------------------------------------------------------
        //
        //   708F10  test rax, rax ; je 708FE3       ; no launcher: the function's return
        //   ...     edx = the ammunition slot's item id, by launcher type
        //   708F63  call GetItemByGameObjectID      ; NULL if the slot is empty
        //   708F68  mov  eax, [rax+7E0h]            ; <- patched, 9 bytes
        //   708F6E  mov  [rsi+6Ch], eax
        //   708F71  mov  r8d, 5B3h

        constexpr const char* kAmmoPattern =
            "48 85 C0 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 8B 49 08 48 8B 11 FF 12 8B 4F 10 "
            "83 F9 08 74 28 83 F9 0B 74 23 8D 41 FA 48 8B 93 88 10 00 00 83 F8 01 76 0F 83 F9 3D "
            "75 05 8B 52 38 EB 14 8B 52 18 EB 0F 8B 52 3C EB 0A 48 8B 93 88 10 00 00 8B 52 34 "
            "E8 ?? ?? ?? ?? 8B 80 E0 07 00 00 89 46 6C 41 B8";
        constexpr size_t kAmmoReturnJe = 0x03;
        constexpr size_t kAmmoSite = 0x58;
        constexpr size_t kAmmoLength = 9;

        bool LocateAmmo(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            uint8_t* at = Find(addresses, logger, kAmmoPattern,
                               "the ammunition lookup in CNWSCreature::ResolveSafeProjectile");
            if (!at) { return false; }

            uint8_t* site = at + kAmmoSite;
            const uint8_t* done = Rel32Target(at + kAmmoReturnJe, 2, 6);

            Emitter e;
            e.Bytes({ 0x48, 0x85, 0xC0 });              // test rax, rax          ; the ammunition
            e.Bytes({ 0x74, 0x17 });                    // jz   bad               ; over the next 23
            e.Bytes(std::span<const uint8_t>(site, kAmmoLength));
                                                        // mov eax,[rax+7E0h] ; mov [rsi+6Ch],eax
            e.JmpAbs(site + kAmmoLength);               // jmp  back
            // bad:
            EmitReport(e, kOutOfAmmo, {});
            e.JmpAbs(done);                             // jmp  the function's return

            out.push_back({ kFixes[kOutOfAmmo].name, site, kAmmoLength, std::move(e) });
            return true;
        }

        // ---- WalkmeshIndex -----------------------------------------------------------------------
        //
        // FindFace and IsValid collect up to four tile indices (y * width + x and its neighbors)
        // and then, for each:
        //
        //   84A640  movsxd rax, dword ptr [rsp+rbx*4+20h]   ; <- patched, 8 bytes
        //   84A645  mov  rdx, r14
        //   84A648  mov  rcx, [rdi+120h]            ; the tile grid
        //   84A64F  imul rsi, rax, 150h ; add rcx, rsi ; call NWN2_SurfaceMesh::FindFace
        //   ...     test eax, eax ; jns <found>
        //   84A664  inc  rbx ; cmp rbx, rbp ; jl 84A640     ; the next index
        //
        // Width is [rdi+13Ch] and height [rdi+138h], as the function's own range checks read them.

        constexpr const char* kFindFacePattern =
            "48 63 44 9C 20 49 8B D6 48 8B 8F 20 01 00 00 48 69 F0 50 01 00 00 48 03 CE "
            "E8 ?? ?? ?? ?? 8B D0 85 C0 79 ?? 48 FF C3 48 3B DD 7C";
        constexpr const char* kIsValidPattern =
            "48 63 44 9C 20 49 8B D6 48 8B 8F 20 01 00 00 48 69 F0 50 01 00 00 48 03 CE "
            "E8 ?? ?? ?? ?? 48 63 C8 85 C0 79 ?? 48 FF C3 48 3B DD 7C";
        constexpr size_t kWalkmeshLength = 8;
        constexpr size_t kFindFaceNext = 0x24;       // inc rbx
        constexpr size_t kIsValidNext = 0x25;
        constexpr uint8_t kReadsHeight[] = { 0x3B, 0x87, 0x38, 0x01, 0x00, 0x00 };  // cmp eax,[rdi+138h]
        constexpr uint8_t kReadsWidth[] = { 0x0F, 0xAF, 0x87, 0x3C, 0x01, 0x00, 0x00 };
                                                                            // imul eax,[rdi+13Ch]

        bool LocateWalkmeshLoop(NWN2AddressService* addresses, Logger& logger, const char* pattern,
                                size_t nextOffset, const char* what, std::vector<Patch>& out)
        {
            uint8_t* site = Find(addresses, logger, pattern, what);
            if (!site) { return false; }

            bool height = false, width = false;
            for (const uint8_t* p = site - 0x110; p < site; ++p)
            {
                height = height || BytesEqual(p, kReadsHeight);
                width = width || BytesEqual(p, kReadsWidth);
            }
            if (!height || !width)
            {
                logger(Logger::Level::Error, "{} does not read the tile grid's size where expected",
                       what);
                return false;
            }

            Emitter e;
            e.Bytes(std::span<const uint8_t>(site, 5)); // movsxd rax,[rsp+rbx*4+20h]
            e.Bytes({ 0x8B, 0x8F, 0x3C, 0x01, 0x00, 0x00 });        // mov  ecx, [rdi+13Ch]
            e.Bytes({ 0x0F, 0xAF, 0x8F, 0x38, 0x01, 0x00, 0x00 });  // imul ecx, [rdi+138h]
            e.Bytes({ 0x3B, 0xC1 });                    // cmp  eax, ecx          ; unsigned
            e.Bytes({ 0x73, 0x11 });                    // jae  bad               ; over the next 17
            e.Bytes(std::span<const uint8_t>(site + 5, 3));         // mov  rdx, r14
            e.JmpAbs(site + kWalkmeshLength);           // jmp  back
            // bad:
            EmitReport(e, kWalkmeshIndex, { 0x48, 0x63, 0xD0 });    // movsxd rdx, eax
            e.JmpAbs(site + nextOffset);                // jmp  the next index

            out.push_back({ kFixes[kWalkmeshIndex].name, site, kWalkmeshLength, std::move(e) });
            return true;
        }

        bool LocateWalkmesh(NWN2AddressService* addresses, Logger& logger, std::vector<Patch>& out)
        {
            std::vector<Patch> found;
            if (!LocateWalkmeshLoop(addresses, logger, kFindFacePattern, kFindFaceNext,
                                    "NWN2_AreaSurfaceMesh::FindFace", found) ||
                !LocateWalkmeshLoop(addresses, logger, kIsValidPattern, kIsValidNext,
                                    "NWN2_AreaSurfaceMesh::IsValid", found))
            {
                return false;
            }
            for (Patch& patch : found) { out.push_back(std::move(patch)); }
            return true;
        }

        // ---- In-place fixes ----------------------------------------------------------------------
        //
        // PathfinderUnqueue   upstream NWN2_Pathfinder_ClearPath/Dtor_PatchJmp
        //   ClearPath(start, false), which the destructor calls, leaves a pathfinder whose search
        //   is in progress on the two global work queues. Destroyed there, it is the freed node
        //   PathfinderList guards against. Upstream removes the skip, in both functions; on x64 the
        //   destructor calls ClearPath, so there is one:
        //     2A5141  test bl, bl ; jne 2A5152
        //     2A5145  cmp  dword ptr [rsi+0C4h], 1
        //     2A514C  je   2A521B                    ; <- NOPed
        //
        // SpellListCount      upstream KnownSpells/Slots ToAdd/ToRemove patches
        //   WriteGameObjUpdate_PlayerUpdate walks four spell lists with 8-bit counters against
        //   32-bit counts; a list of 256 or more never ends. Each counter is widened in place:
        //     xor r14b,r14b -> xor r14d,r14d      movzx ecx,r14b -> mov ecx,r14d ; nop
        //     inc r14b      -> inc r14d           movzx eax,r14b -> mov eax,r14d ; nop
        //
        // FamiliarAutomap     upstream UnpossessFamiliar_DisableAutoMapCopy
        //   UnpossessFamiliar copies the familiar's automap over the master's without checking the
        //   two are the same size. Upstream skips the copy:
        //     6679EF  test rax, rax
        //     6679F2  je   667A63                    ; <- jmp

        struct Edit
        {
            size_t offset;
            std::vector<uint8_t> before;
            std::vector<uint8_t> after;
        };

        struct InPlaceFix
        {
            const char* name;
            const char* what;
            const char* pattern;
            std::vector<Edit> edits;
        };

        const std::vector<InPlaceFix>& InPlaceFixes()
        {
            static const std::vector<InPlaceFix> fixes = {
                { "PathfinderUnqueue", "NWN2_Pathfinder::ClearPath",
                  "41 0F B6 D8 48 8B F1 E8 ?? ?? ?? ?? 33 FF 48 89 7E 0C 84 DB 75 0D "
                  "83 BE C4 00 00 00 01 0F 84",
                  { { 0x1D, { 0x0F, 0x84 }, { 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 } } } },

                { "SpellListCount", "the spell lists in WriteGameObjUpdate_PlayerUpdate",
                  "45 32 F6 83 3F 00 7E 4B 41 0F B6 CE 48 8B 47 F8",
                  {   // known spells to remove
                      { 0x000, { 0x45, 0x32, 0xF6 }, { 0x45, 0x33, 0xF6 } },
                      { 0x008, { 0x41, 0x0F, 0xB6, 0xCE }, { 0x41, 0x8B, 0xCE, 0x90 } },
                      { 0x046, { 0x41, 0xFE, 0xC6 }, { 0x41, 0xFF, 0xC6 } },
                      { 0x04B, { 0x41, 0x0F, 0xB6, 0xC6, 0x3B, 0x07 }, { 0x41, 0x8B, 0xC6, 0x90 } },
                      // known spells to add
                      { 0x08D, { 0x45, 0x32, 0xF6 }, { 0x45, 0x33, 0xF6 } },
                      { 0x098, { 0x41, 0x0F, 0xB6, 0xCE }, { 0x41, 0x8B, 0xCE, 0x90 } },
                      { 0x0D1, { 0x41, 0xFE, 0xC6 }, { 0x41, 0xFF, 0xC6 } },
                      { 0x0D7, { 0x41, 0x0F, 0xB6, 0xC6, 0x3B, 0x47, 0x40 },
                               { 0x41, 0x8B, 0xC6, 0x90 } },
                      // slots to remove; the index is copied to r15
                      { 0x1E4, { 0x45, 0x32, 0xF6 }, { 0x45, 0x33, 0xF6 } },
                      { 0x208, { 0x45, 0x0F, 0xB6, 0xFE }, { 0x45, 0x8B, 0xFE, 0x90 } },
                      { 0x287, { 0x41, 0xFE, 0xC6 }, { 0x41, 0xFF, 0xC6 } },
                      { 0x28C, { 0x41, 0x0F, 0xB6, 0xC6, 0x41, 0x3B, 0x84, 0xFD, 0x68, 0x07 },
                               { 0x41, 0x8B, 0xC6, 0x90 } },
                      // slots to add; the counter is r15, the index r14
                      { 0x2EC, { 0x45, 0x32, 0xFF }, { 0x45, 0x33, 0xFF } },
                      { 0x318, { 0x45, 0x0F, 0xB6, 0xF7 }, { 0x45, 0x8B, 0xF7, 0x90 } },
                      { 0x457, { 0x41, 0xFE, 0xC7 }, { 0x41, 0xFF, 0xC7 } },
                      { 0x45D, { 0x41, 0x0F, 0xB6, 0xC7, 0x41, 0x3B, 0x84, 0xFD, 0xA8, 0x07 },
                               { 0x41, 0x8B, 0xC7, 0x90 } } } },

                { "FamiliarAutomap", "the automap copy in CNWSCreature::UnpossessFamiliar",
                  "48 8B 83 60 08 00 00 4C 8B BC 24 A0 00 00 00 48 8B AC 24 D0 00 00 00 48 85 C0 "
                  "74 6F 48 83 78 30 00 74 68 45 33 C9 44 39 48 38 7E 5F",
                  { { 0x1A, { 0x74 }, { 0xEB } } } },
            };
            return fixes;
        }

        /// Checks every edit of a fix against the code, then writes them all. Returns false,
        /// having changed nothing, if any byte differs.
        bool ApplyInPlace(NWN2AddressService* addresses, Logger& logger, const InPlaceFix& fix)
        {
            uint8_t* at = Find(addresses, logger, fix.pattern, fix.what);
            if (!at) { return false; }

            for (const Edit& edit : fix.edits)
            {
                if (!BytesEqual(at + edit.offset, edit.before))
                {
                    logger(Logger::Level::Error, "{}: unexpected code at 0x{:016X}: {}", fix.what,
                           reinterpret_cast<uintptr_t>(at + edit.offset),
                           HexBytes(at + edit.offset, edit.before.size()));
                    return false;
                }
            }

            std::string error;
            for (const Edit& edit : fix.edits)
            {
                if (!WriteBytes(at + edit.offset, edit.after, error))
                {
                    logger(Logger::Level::Error, "{}: {}", fix.what, error);
                    return false;
                }
            }

            logger("crash fix {} installed at 0x{:016X}.", fix.name,
                   reinterpret_cast<uintptr_t>(at + fix.edits.front().offset));
            return true;
        }
    }

    int InstallCrashFixes(nwn2::PluginHost host, Logger& logger)
    {
        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return 0;
        }

        g_logger = &logger;

        std::vector<Patch> patches;
        using Locator = bool (*)(NWN2AddressService*, Logger&, std::vector<Patch>&);
        const struct { const char* name; Locator locate; } fixes[] = {
            { kFixes[kInventoryUnequip].name, &LocateInventory },
            { kFixes[kLevelUpBadFeat].name, &LocateLevelUpFeat },
            { kFixes[kLevelUpNoLuo].name, &LocateLevelUpLuo },
            { kFixes[kExchangeItem].name, &LocateExchange },
            { kFixes[kAcquireItem].name, &LocateAcquire },
            { kFixes[kDropTurdAutomap].name, &LocateTurd },
            { kFixes[kUpdateCollider].name, &LocateCollider },
            { kFixes[kPathfinderList].name, &LocatePathfinder },
            { kFixes[kNetFrameLength].name, &LocateNetFrame },
            { kFixes[kOutOfAmmo].name, &LocateAmmo },
            { kFixes[kWalkmeshIndex].name, &LocateWalkmesh },
        };
        for (const auto& fix : fixes)
        {
            if (!fix.locate(addresses, logger, patches))
            {
                logger(Logger::Level::Error, "crash fix {} is NOT installed; that code is stock.",
                       fix.name);
            }
        }

        int installed = 0;
        for (const InPlaceFix& fix : InPlaceFixes())
        {
            if (ApplyInPlace(addresses, logger, fix))
            {
                ++installed;
            }
            else
            {
                logger(Logger::Level::Error, "crash fix {} is NOT installed; that code is stock.",
                       fix.name);
            }
        }

        if (patches.empty())
        {
            return installed;
        }

        static NearRegion region;
        std::string error;
        if (!region.Allocate(patches.front().site, 4096, error))
        {
            logger(Logger::Level::Error, "no crash guard is installed: {}", error);
            return installed;
        }

        std::vector<uint8_t*> code(patches.size(), nullptr);
        for (size_t i = 0; i < patches.size(); ++i)
        {
            code[i] = region.Take(patches[i].code.Size());
            if (!code[i] || !InJumpRange(patches[i].site, code[i]))
            {
                logger(Logger::Level::Error, "no crash guard is installed: trampolines do not fit "
                       "or are out of reach");
                return installed;
            }
            patches[i].code.CopyTo(code[i]);
        }

        if (!region.Seal(error))
        {
            logger(Logger::Level::Error, "no crash guard is installed: {}", error);
            return installed;
        }

        AddShutdownTotals(&LogTotals);
        for (size_t i = 0; i < patches.size(); ++i)
        {
            if (WriteJump(patches[i].site, patches[i].length, code[i], error))
            {
                ++installed;
                logger("crash fix {} installed at 0x{:016X}.", patches[i].name,
                       reinterpret_cast<uintptr_t>(patches[i].site));
            }
            else
            {
                logger(Logger::Level::Error, "crash fix {} is NOT installed: {}", patches[i].name,
                       error);
            }
        }
        return installed;
    }
}
