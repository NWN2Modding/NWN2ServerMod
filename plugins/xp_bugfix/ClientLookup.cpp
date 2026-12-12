// ClientLookup, ported from xp_bugfix to the 64-bit NWN2:EE server.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// GetClientObjectByObjectId   upstream GetClientObjectByClientId_Patch
//   Finds the player who owns an object id. Stock, for every connected player it looks the player's
//   object up in the object table, twice, to compare an id it already has; 236 call sites. Upstream
//   compares the player's two stored ids directly, and so does this. The one difference from
//   stock, as upstream: a player whose object is no longer in the table still matches.
//
//   5573B0  mov [rsp+8], rbx                  ; <- entry, replaced by a jump
//   5573C8  mov rax, [rcx+100D0h] ; mov r8, [rax]     ; the client list's first node
//   5573E2  mov r11, [r8+10h]                 ; the player
//   5573EF  mov r10d, [r11+3Ch]               ; its object id          (the two table walks)
//   5574A3  cmp [r11+4Ch], ebx                ; its second object id
//   5574A9  mov r8, [r8+8]                    ; next node
//
// HasFeat                     upstream CNWSCreatureStats_HasFeat_PatchJmp
//   Every feat check, for NPCs too, calls the function above to ask whether the owning player has
//   the expansion a feat came from. Upstream skips the check ("all players have all expansion
//   packs in practice"); EE ships them all.
//
//   5C75C0  call GetClientObjectByObjectId    ; <- xor eax, eax
//   5C75C5  mov  r15, rax ; test rax, rax ; je <the real check>
#include "ClientLookup.h"
#include "CodePatch.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

namespace xpbugfix
{
    namespace
    {
        constexpr const char* kLookupPattern =
            "48 89 5C 24 08 48 89 7C 24 10 8B DA 81 FA 00 00 00 7F 0F 84 ?? ?? ?? ?? "
            "48 8B 81 ?? ?? ?? ?? 4C 8B 00 4D 85 C0 0F 84 ?? ?? ?? ?? 48 8B 3D ?? ?? ?? ?? "
            "4D 8B 58 10 4D 85 DB 0F 84 ?? ?? ?? ?? 45 8B 53 3C";
        constexpr size_t kLookupEntryLength = 5;     // mov [rsp+8], rbx
        constexpr size_t kLookupListDisp = 0x1B;     // mov rax, [rcx+disp32]
        constexpr size_t kLookupTail = 0xF3;
        // cmp [r11+4Ch],ebx ; je ; mov r8,[r8+8]
        constexpr uint8_t kLookupTailBytes[] = { 0x41, 0x39, 0x5B, 0x4C, 0x74, 0x1A,
                                                 0x4D, 0x8B, 0x40, 0x08 };

        // Literal in the pattern and the tail above.
        constexpr size_t kNodeNext = 0x08;
        constexpr size_t kNodePlayer = 0x10;
        constexpr size_t kPlayerObjectId = 0x3C;
        constexpr size_t kPlayerObjectId2 = 0x4C;
        constexpr uint32_t kObjectInvalid = 0x7F000000;

        constexpr const char* kHasFeatPattern =
            "8B 92 98 00 00 00 48 8B 4F 08 E8 ?? ?? ?? ?? 4C 8B F8 48 85 C0 74 41 "
            "4C 8B 0F 48 8B CF 41 FF 11 B8 45 07 00 00";
        constexpr size_t kHasFeatCall = 0x0A;

        uint32_t g_listOffset = 0;

        template <typename T>
        T Field(const uint8_t* base, size_t offset)
        {
            return *reinterpret_cast<const T*>(base + offset);
        }

        /// GetClientObjectByObjectId(this, id): the CNWSPlayer, or null.
        const uint8_t* FindClient(const uint8_t* internal, uint32_t id) noexcept
        {
            if (id == kObjectInvalid)
            {
                return nullptr;
            }

            const uint8_t* list = Field<const uint8_t*>(internal, g_listOffset);
            for (const uint8_t* node = Field<const uint8_t*>(list, 0); node;
                 node = Field<const uint8_t*>(node, kNodeNext))
            {
                const uint8_t* player = Field<const uint8_t*>(node, kNodePlayer);
                if (player && (Field<uint32_t>(player, kPlayerObjectId) == id ||
                               Field<uint32_t>(player, kPlayerObjectId2) == id))
                {
                    return player;
                }
            }
            return nullptr;
        }
    }

    int InstallClientLookup(nwn2::PluginHost host, Logger& logger)
    {
        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return 0;
        }

        NWN2Result error{};
        auto* lookup = static_cast<uint8_t*>(
            addresses->FindUnique(addresses->self, kLookupPattern, &error));
        if (!lookup || !BytesEqual(lookup + kLookupTail, kLookupTailBytes))
        {
            logger(Logger::Level::Error, "could not find GetClientObjectByObjectId as expected: {}. "
                   "fast_client_lookup is NOT installed.",
                   lookup ? "its loop differs" : (error.message ? error.message : "no match"));
            return 0;
        }

        // HasFeat first: on its own it only removes a call.
        int installed = 0;
        std::string why;
        auto* hasFeat = static_cast<uint8_t*>(
            addresses->FindUnique(addresses->self, kHasFeatPattern, &error));
        if (hasFeat && Rel32Target(hasFeat + kHasFeatCall, 1, 5) == lookup)
        {
            constexpr uint8_t kNoClient[] = { 0x33, 0xC0, 0x0F, 0x1F, 0x00 };  // xor eax,eax ; nop
            if (WriteBytes(hasFeat + kHasFeatCall, kNoClient, why))
            {
                ++installed;
                logger("fast_client_lookup: HasFeat's expansion check removed at 0x{:016X}.",
                       reinterpret_cast<uintptr_t>(hasFeat + kHasFeatCall));
            }
        }
        if (installed == 0)
        {
            logger(Logger::Level::Error, "fast_client_lookup: HasFeat is NOT changed: {}",
                   !hasFeat ? "its expansion check was not found"
                            : why.empty() ? "its call is not to GetClientObjectByObjectId" : why.c_str());
        }

        static NearRegion region;
        Emitter e;
        e.JmpAbs(reinterpret_cast<const void*>(&FindClient));
        uint8_t* code = nullptr;
        if (!region.Allocate(lookup, 4096, why) || !(code = region.Take(e.Size())) ||
            !InJumpRange(lookup, code))
        {
            logger(Logger::Level::Error, "fast_client_lookup: GetClientObjectByObjectId is NOT "
                   "replaced: {}", why.empty() ? "the trampoline is out of reach" : why);
            return installed;
        }
        e.CopyTo(code);

        g_listOffset = ReadU32(lookup + kLookupListDisp);
        if (!region.Seal(why) || !WriteJump(lookup, kLookupEntryLength, code, why))
        {
            logger(Logger::Level::Error, "fast_client_lookup: GetClientObjectByObjectId is NOT "
                   "replaced: {}", why);
            return installed;
        }

        logger("fast_client_lookup: GetClientObjectByObjectId replaced at 0x{:016X} (client list "
               "at +0x{:X}).", reinterpret_cast<uintptr_t>(lookup), g_listOffset);
        return installed + 1;
    }
}
