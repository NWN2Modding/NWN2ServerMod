// ModuleDescription: a fix for NWN2:EE itself, with no NWNX4 counterpart.
//
// A 1.23 server answers a description query (BNDS) with the module's description. EE builds the
// reply (BNDR) from its server info, which it fills from nwn2player.ini and serverdesc.txt; nothing
// copies the module's description in, so server lists show EE servers without one.
//
// CNWSModule::LoadModuleStart already stores a byte in that info just before it reads
// Mod_Description. The call that keeps the description is pointed here, and the same call is made
// again into the info.
//
//   629A39  mov rax, [g_pAppManager] ; mov rcx, [rax+8]     ; LoadModuleStart: the server app
//   629A47  call [rax+38h] ; mov rax, [rax]                 ; its net layer
//   629A52  mov rax, [rax+4278h] ; mov [rax+6Dh], bl        ; the server info
//   629AEE  lea rcx, [rdi+178h] ; mov rdx, rax              ; the module's description
//   629AF8  call CExoLocString::operator=                   ; <- retargeted
//
//   D0CBF2  cmp [rbx+0D8h], r12b ; je                       ; PrepareBNDRMessage: no details set
//   D0CC30  lea rdx, [rbx+0A8h] ; lea rcx, [rbp-48h]        ; the description it sends
//   D0CC3B  call CExoLocString::operator=
#include "ModuleDescription.h"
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
        // ReadFieldCExoLocString's call, then the copy of its result to the module.
        constexpr const char* kLoadPattern =
            "48 8B 4F 10 E8 ?? ?? ?? ?? 90 48 8D 8F 78 01 00 00 48 8B D0 E8 ?? ?? ?? ?? 90";
        constexpr size_t kLoadCall = 0x14;

        // How the same function reaches the server info.
        constexpr const char* kInfoPattern =
            "48 8B 05 ?? ?? ?? ?? 48 8B 48 08 48 8B 01 FF 50 38 48 8B 00 48 85 C0 74 0A "
            "48 8B 80 78 42 00 00 88 58 6D";

        // The reply's copies of the info's details, the description last.
        constexpr const char* kReplyPattern =
            "44 38 A3 D8 00 00 00 74 ?? 0F B7 43 70 66 89 45 80 48 8D 53 78 48 8D 4D 88 "
            "E8 ?? ?? ?? ?? 48 8D 93 88 00 00 00 48 8D 4D 98 E8 ?? ?? ?? ?? "
            "48 8D 93 98 00 00 00 48 8D 4D A8 E8 ?? ?? ?? ?? "
            "48 8D 93 A8 00 00 00 48 8D 4D B8 E8";
        constexpr size_t kReplyCall = 0x49;

        // Literal in the patterns above.
        constexpr size_t kAppServer = 0x08;
        constexpr size_t kNetLayerSlot = 0x38;
        constexpr size_t kNetServerInfo = 0x4278;
        constexpr size_t kInfoHasDetails = 0xD8;
        constexpr size_t kInfoDescription = 0xA8;

        // CExoLocString: a string reference, then its texts; the count is at +14h.
        constexpr size_t kLocStringCount = 0x14;

        using AssignFunc = void* (*)(void* to, const void* from);

        AssignFunc g_assign = nullptr;
        uint8_t* const* g_appManager = nullptr;
        Logger* g_logger = nullptr;

        void* KeepDescription(void* description, const void* read) noexcept
        {
            void* const result = g_assign(description, read);

            uint8_t* const app = *reinterpret_cast<uint8_t**>(*g_appManager + kAppServer);
            using GetNetLayerFunc = uint8_t** (*)(uint8_t* app);
            const auto getNetLayer =
                (*reinterpret_cast<GetNetLayerFunc**>(app))[kNetLayerSlot / sizeof(void*)];
            uint8_t* const net = *getNetLayer(app);
            uint8_t* const info = net ? *reinterpret_cast<uint8_t**>(net + kNetServerInfo) : nullptr;

            const bool published = info && info[kInfoHasDetails] != 0;
            if (published)
            {
                g_assign(info + kInfoDescription, description);
            }

            try
            {
                uint32_t strRef = 0;
                int32_t texts = 0;
                std::memcpy(&strRef, description, sizeof(strRef));
                std::memcpy(&texts, static_cast<uint8_t*>(description) + kLocStringCount,
                            sizeof(texts));
                if (published)
                {
                    (*g_logger)("publish_module_description: the module's description ({} text(s), "
                                "string reference {}) is in the query reply.", texts,
                                static_cast<int32_t>(strRef));
                }
                else
                {
                    (*g_logger)(Logger::Level::Warning, "publish_module_description: the server "
                                "has no details to add the module's description to.");
                }
            }
            catch (...)
            {
            }

            return result;
        }
    }

    bool InstallModuleDescription(nwn2::PluginHost host, Logger& logger)
    {
        static constexpr const char* kNot =
            "The query reply has no module description, as stock.";

        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return false;
        }

        struct Site
        {
            const char* what;
            const char* pattern;
            uint8_t* at;
        };
        Site sites[] = {
            { "the module's description load", kLoadPattern, nullptr },
            { "the module load's server info", kInfoPattern, nullptr },
            { "the query reply's description", kReplyPattern, nullptr },
        };
        for (Site& site : sites)
        {
            NWN2Result error{};
            site.at = static_cast<uint8_t*>(
                addresses->FindUnique(addresses->self, site.pattern, &error));
            if (!site.at)
            {
                logger(Logger::Level::Error, "could not find {}: {}. {}", site.what,
                       error.message ? error.message : "no match", kNot);
                return false;
            }
        }

        uint8_t* const call = sites[0].at + kLoadCall;
        const uint8_t* const assign = Rel32Target(call, 1, 5);
        if (assign != Rel32Target(sites[2].at + kReplyCall, 1, 5))
        {
            logger(Logger::Level::Error, "the query reply does not copy its description as the "
                   "module load does. {}", kNot);
            return false;
        }

        static NearRegion region;
        Emitter e;
        e.JmpAbs(reinterpret_cast<const void*>(&KeepDescription));
        std::string why;
        uint8_t* code = nullptr;
        if (!region.Allocate(call, 4096, why) || !(code = region.Take(e.Size())) ||
            !InJumpRange(call, code))
        {
            logger(Logger::Level::Error, "publish_module_description is NOT installed: {}. {}",
                   why.empty() ? "the trampoline is out of reach" : why, kNot);
            return false;
        }
        e.CopyTo(code);

        g_assign = reinterpret_cast<AssignFunc>(const_cast<uint8_t*>(assign));
        g_appManager = reinterpret_cast<uint8_t* const*>(Rel32Target(sites[1].at, 3, 7));
        g_logger = &logger;

        const auto rel = static_cast<int32_t>(code - (call + 5));
        uint8_t bytes[4];
        std::memcpy(bytes, &rel, sizeof(bytes));
        if (!region.Seal(why) || !WriteBytes(call + 1, bytes, why))
        {
            logger(Logger::Level::Error, "publish_module_description is NOT installed: {}. {}",
                   why, kNot);
            return false;
        }

        logger("publish_module_description installed: module load 0x{:016X}, query reply 0x{:016X}.",
               reinterpret_cast<uintptr_t>(call), reinterpret_cast<uintptr_t>(sites[2].at));
        return true;
    }
}
