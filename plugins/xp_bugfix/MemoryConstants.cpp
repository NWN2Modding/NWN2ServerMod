// MemoryConstants: InitialAttachmentPointCount and InitialAreaAABBCount, ported from xp_bugfix to
// the 64-bit NWN2:EE server.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// Both are a single constant in the server's code, patched in place. Both arrays grow on demand
// when the starting size runs out, so a smaller start changes when memory is allocated, never
// whether it is.
//
// INITIAL ATTACHMENT POINT COUNT (upstream default 1, stock 16)
//
// Every NWN2_Object - every game object, including the placed effects, lights and environment
// objects that are most of our ~184,000 - gets one attachment point, "Base", from
// NWN2_Object::AddBaseAttachmentPoint. The first add allocates room for 16. Upstream: "only client
// applications appear to use anything beyond the base attachment point". On x64 an attachment point
// is 72 bytes, so the 15 unused ones cost 1,080 bytes a game object - about 190 MB for our world if every object has its base point.
//
//   NWN2_DynamicArray<NWN2_Object::NWN2_AttachmentPoint>::add   nwn2server64+0x2B9280
//     2B92A8  test eax,eax ; jle 2B92CC          ; no storage yet
//     2B92CC  mov  ebp, 10h                      ; <- the 16
//     2B92D7  mov  eax, 48h ; mul r15            ; 72 bytes an element
//   and with storage, it doubles (lea ebp,[rax+rax]).
//
// On 32-bit, upstream patched three copies of this growth because two callers had it inlined. On
// x64 there is one: AddBaseAttachmentPoint and both other callers call add, and the only other
// function that sizes these arrays (+0x2B9650) is referenced from nowhere in the image. The patch
// checks that AddBaseAttachmentPoint, found separately by the "Base" name it copies, calls this
// add.
//
// INITIAL AREA AABB COUNT (upstream default 100, stock 2000)
//
// CNWArea::CNWArea creates the area's collision AABB manager with room for 2,000 boxes, 136 bytes
// each on x64: 272 KB an area, 84 MB across our 310 areas. Every place that adds a box (18 call
// sites of the resize function, +0x8251B0) first compares the count with the capacity and grows it
// by 200 when full, so an area with more than 100 boxes simply grows.
//
//   CNWArea::CNWArea                                            nwn2server64+0x982930
//     9829AF  call operator new(78h)
//     9829BF  mov  edx, 7D0h                     ; <- the 2000
//     9829C7  call <AABB manager ctor>           ; checked against the ctor's own prologue
//
// NOT PORTED: DatabaseBufferCount. It capped CodeBase's buffer pool in the campaign database.
// EE's 64-bit server has no CodeBase - CCampaignDB is SQLite, and migrates old CodeBase files on
// first open - so there is nothing to patch.
#include "MemoryConstants.h"
#include "CodePatch.h"

#include <cstring>
#include <string>

namespace xpbugfix
{
    namespace
    {
        constexpr const char* kAttachmentAddPattern =
            "8B 41 08 39 41 0C 0F 8C ?? ?? ?? ?? 85 C0 7E 20 8D 2C 00 3B E8 0F 84 ?? ?? ?? ?? "
            "48 8B 31 85 ED 7F 16 33 FF 48 89 79 08 48 89 39 E9 ?? ?? ?? ?? "
            "BD 10 00 00 00 48 8B 31 44 8B FD B8 48 00 00 00 49 F7 E7";
        constexpr size_t kAttachmentAddStart = 0x1C;    // the function begins this far before
        constexpr size_t kAttachmentCount = 0x31;       // imm32 of mov ebp,10h

        // NWN2_Object::AddBaseAttachmentPoint: copies "Base" onto the stack, then calls add on
        // this+78h.
        constexpr const char* kAddBasePattern =
            "8B 05 ?? ?? ?? ?? 89 44 24 20 0F B6 05 ?? ?? ?? ?? 88 44 24 24 89 54 24 40 "
            "48 8D 41 2C 48 89 44 24 48 48 8D 05 ?? ?? ?? ?? 48 89 44 24 50 48 83 C1 78 "
            "48 8D 54 24 20 E8";
        constexpr size_t kAddBaseName = 0x00;           // mov eax,[rip+"Base"]
        constexpr size_t kAddBaseCall = 0x37;           // call add

        constexpr const char* kAreaPattern =
            "48 89 AB 20 0C 00 00 48 89 AB 28 0C 00 00 44 8D 45 3C 48 8D 15 ?? ?? ?? ?? "
            "8D 4D 78 FF 15 ?? ?? ?? ?? 48 89 44 24 60 48 85 C0 74 0F BA D0 07 00 00 "
            "48 8B C8 E8";
        constexpr size_t kAreaCount = 0x2D;             // imm32 of mov edx,7D0h
        constexpr size_t kAreaCall = 0x34;              // call <AABB manager ctor>

        // The AABB manager's constructor: count in edx, kept in edi for the final reserve.
        constexpr uint8_t kAabbCtorPrologue[] = {
            0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x20, 0x48, 0x89, 0x4C, 0x24,
            0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0xFA, 0x48, 0x8B, 0xF1 };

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

        NWN2AddressService* Addresses(nwn2::PluginHost host, Logger& logger)
        {
            auto* addresses = host.QueryService<NWN2AddressService>();
            if (!addresses || !addresses->FindUnique)
            {
                logger(Logger::Level::Error, "this loader does not provide IAddressService.");
                return nullptr;
            }
            return addresses;
        }

        bool WriteCount(uint8_t* at, uint32_t value, std::string& error)
        {
            uint8_t bytes[4];
            std::memcpy(bytes, &value, sizeof(bytes));
            return WriteBytes(at, bytes, error);
        }
    }

    bool InstallInitialAttachmentPointCount(nwn2::PluginHost host, Logger& logger, uint32_t count)
    {
        auto* addresses = Addresses(host, logger);
        if (!addresses) { return false; }

        uint8_t* add = Find(addresses, logger, kAttachmentAddPattern,
                            "NWN2_DynamicArray<NWN2_AttachmentPoint>::add");
        uint8_t* base = Find(addresses, logger, kAddBasePattern,
                             "NWN2_Object::AddBaseAttachmentPoint");
        if (!add || !base)
        {
            logger(Logger::Level::Error, "initial_attachment_point_count is NOT applied.");
            return false;
        }

        const uint8_t* addStart = add - kAttachmentAddStart;
        const char* name = reinterpret_cast<const char*>(Rel32Target(base + kAddBaseName, 2, 6));
        if (Rel32Target(base + kAddBaseCall, 1, 5) != addStart || std::memcmp(name, "Base", 5) != 0)
        {
            logger(Logger::Level::Error, "AddBaseAttachmentPoint does not add \"Base\" through the "
                   "array found. initial_attachment_point_count is NOT applied.");
            return false;
        }

        std::string error;
        if (!WriteCount(add + kAttachmentCount, count, error))
        {
            logger(Logger::Level::Error, "initial_attachment_point_count is NOT applied: {}", error);
            return false;
        }

        logger("initial_attachment_point_count applied: game objects start with {} attachment "
               "point(s), not 16 (0x{:016X}).", count,
               reinterpret_cast<uintptr_t>(add + kAttachmentCount));
        return true;
    }

    bool InstallInitialAreaAABBCount(nwn2::PluginHost host, Logger& logger, uint32_t count)
    {
        auto* addresses = Addresses(host, logger);
        if (!addresses) { return false; }

        uint8_t* area = Find(addresses, logger, kAreaPattern, "CNWArea::CNWArea's AABB manager");
        if (!area)
        {
            logger(Logger::Level::Error, "initial_area_aabb_count is NOT applied.");
            return false;
        }

        if (!BytesEqual(Rel32Target(area + kAreaCall, 1, 5), kAabbCtorPrologue))
        {
            logger(Logger::Level::Error, "CNWArea::CNWArea's call is not to the AABB manager's "
                   "constructor. initial_area_aabb_count is NOT applied.");
            return false;
        }

        std::string error;
        if (!WriteCount(area + kAreaCount, count, error))
        {
            logger(Logger::Level::Error, "initial_area_aabb_count is NOT applied: {}", error);
            return false;
        }

        logger("initial_area_aabb_count applied: areas start with room for {} collision boxes, "
               "not 2000 (0x{:016X}).", count, reinterpret_cast<uintptr_t>(area + kAreaCount));
        return true;
    }
}
