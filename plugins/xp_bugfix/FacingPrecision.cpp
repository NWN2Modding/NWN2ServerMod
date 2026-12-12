// FacingPrecision, ported from xp_bugfix to the 64-bit NWN2:EE server.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// CNWSMessage::ComputeUpdateRequired and ComputeUpdateRequired_Creature send a creature's facing
// to a client when the dot product of its facing and the last one sent falls below 0.95 (about 18
// degrees). Upstream raises that to 0.999 so clients and server agree after WASD movement.
//
// Upstream overwrites the constant. On x64 it is shared with two unrelated users, so the three
// loads are pointed at a value of our own instead:
//
//   5128B2  movss xmm0, [rip+0.95f]           ; ComputeUpdateRequired_Creature
//   513882  movss xmm0, [rip+0.95f]           ; ComputeUpdateRequired
//   513AE9  movss xmm0, [rip+0.95f]           ; ComputeUpdateRequired
#include "FacingPrecision.h"
#include "CodePatch.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstring>
#include <string>

namespace xpbugfix
{
    namespace
    {
        struct Use
        {
            const char* pattern;
            size_t load;                             // movss xmm0, [rip+disp32], 8 bytes
        };

        constexpr Use kUses[] = {
            { "F3 0F 10 8F F0 07 00 00 F3 0F 59 4E 1C F3 0F 58 D0 F3 0F 10 05 ?? ?? ?? ?? "
              "F3 0F 58 D1 0F 2F C2 44 0F 46 F3", 0x11 },
            { "F3 0F 58 D0 F3 41 0F 59 4E 1C 0F 42 C1 49 8B CE F3 0F 10 05 ?? ?? ?? ?? "
              "8B D8 83 CB 02 F3 0F 58 D1 0F 2F", 0x10 },
            { "F3 0F 58 D0 F3 41 0F 59 4E 1C 0F 42 F2 49 8B 16 F3 0F 10 05 ?? ?? ?? ?? "
              "8B C6 83 CE 02 F3 0F 58 D1 0F 2F C2", 0x10 },
        };
        constexpr size_t kLoadLength = 8;
        constexpr size_t kLoadDisp = 4;
        constexpr float kStock = 0.95f;
    }

    bool InstallFacingPrecision(nwn2::PluginHost host, Logger& logger, float value)
    {
        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return false;
        }

        uint8_t* loads[std::size(kUses)]{};
        for (size_t i = 0; i < std::size(kUses); ++i)
        {
            NWN2Result error{};
            auto* at = static_cast<uint8_t*>(
                addresses->FindUnique(addresses->self, kUses[i].pattern, &error));
            if (!at)
            {
                logger(Logger::Level::Error, "could not find facing check {}: {}. "
                       "facing_precision is NOT applied.", i + 1,
                       error.message ? error.message : "no match");
                return false;
            }

            loads[i] = at + kUses[i].load;
            float current = 0;
            std::memcpy(&current, Rel32Target(loads[i], kLoadDisp, kLoadLength), sizeof(current));
            if (current != kStock)
            {
                logger(Logger::Level::Error, "facing check {} compares against {}, not 0.95. "
                       "facing_precision is NOT applied.", i + 1, current);
                return false;
            }
        }

        // The value lives in a page near the image so a rip-relative load can reach it.
        static NearRegion region;
        std::string why;
        uint8_t* slot = nullptr;
        if (!region.Allocate(loads[0], 4096, why) || !(slot = region.Take(sizeof(value))))
        {
            logger(Logger::Level::Error, "facing_precision is NOT applied: {}", why);
            return false;
        }
        std::memcpy(slot, &value, sizeof(value));
        if (!region.Seal(why))
        {
            logger(Logger::Level::Error, "facing_precision is NOT applied: {}", why);
            return false;
        }

        for (uint8_t* load : loads)
        {
            if (!InJumpRange(load + kLoadLength - 5, slot))
            {
                logger(Logger::Level::Error, "facing_precision is NOT applied: the value is out "
                       "of reach");
                return false;
            }
        }

        for (uint8_t* load : loads)
        {
            const auto disp = static_cast<int32_t>(slot - (load + kLoadLength));
            uint8_t bytes[4];
            std::memcpy(bytes, &disp, sizeof(bytes));
            if (!WriteBytes(load + kLoadDisp, bytes, why))
            {
                // A load already redirected reads the new value; the rest still read 0.95.
                logger(Logger::Level::Error, "facing_precision is only partly applied: {}", why);
                return false;
            }
        }

        logger("facing_precision applied: facing updates below a dot product of {} (stock 0.95), "
               "at 0x{:016X} and two more.", value, reinterpret_cast<uintptr_t>(loads[0]));
        return true;
    }
}
