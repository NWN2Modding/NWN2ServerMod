// ShutdownReport. Not in upstream.
//
// Every exit from EE's main loop (main.cpp) reaches the same block, which logs the stock
// "Application Shutting Down" line:
//
//   107B6A  lea  rdx, [rip+"Application Shutting Down"]   <- 7 bytes, patched
//   107B71  mov  ecx, 1
//   107B76  call <log>
//
// The lea is replaced by a jump to a trampoline that logs the totals, then loads the same string
// and rejoins. Volatile registers are dead here and the stack is the function's own, aligned, with
// shadow space free. The teardown that follows is where the stock exit crash happens, so a summary
// in the log also shows the main loop ended normally.
#include "ShutdownReport.h"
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
        constexpr const char* kShutdownPattern =
            "48 8D 15 ?? ?? ?? ?? B9 01 00 00 00 E8 ?? ?? ?? ?? FF 15 ?? ?? ?? ?? 48 8B C8 "
            "FF 15 ?? ?? ?? ?? 44 8B C0";
        constexpr size_t kShutdownLength = 7;       // lea rdx, [rip+disp32]

        // The main loop's `test al,al ; jne <quit> ; mov [rsp+68h],1` after MainLoop.
        constexpr const char* kQuitBranchPattern = "84 C0 0F 85 ?? ?? ?? ?? C7 44 24 68 01 00 00 00";
        constexpr size_t kQuitBranch = 2;

        constexpr char kShutdownText[] = "Application Shutting Down";

        TotalsFunc g_totals[8]{};
        size_t g_count = 0;
        Logger* g_logger = nullptr;
        bool g_done = false;

        void LogTotals() noexcept
        {
            if (g_done || !g_logger)
            {
                return;
            }
            g_done = true;

            try
            {
                (*g_logger)("the server is shutting down; totals follow.");
            }
            catch (...)
            {
            }

            for (size_t i = 0; i < g_count; ++i)
            {
                g_totals[i]();
            }
        }
    }

    void AddShutdownTotals(TotalsFunc totals)
    {
        if (totals && g_count < std::size(g_totals))
        {
            g_totals[g_count++] = totals;
        }
    }

    bool InstallShutdownReport(nwn2::PluginHost host, Logger& logger)
    {
        if (g_count == 0)
        {
            return false;
        }

        auto* addresses = host.QueryService<NWN2AddressService>();
        if (!addresses || !addresses->FindUnique)
        {
            logger(Logger::Level::Error, "this loader does not provide IAddressService.");
            return false;
        }

        NWN2Result error{};
        auto* site = static_cast<uint8_t*>(addresses->FindUnique(addresses->self, kShutdownPattern,
                                                                  &error));
        auto* quit = static_cast<uint8_t*>(addresses->FindUnique(addresses->self, kQuitBranchPattern,
                                                                  &error));
        if (!site || !quit)
        {
            logger(Logger::Level::Error, "could not find the main loop's exit: {}. The shutdown "
                   "summary is NOT installed.", error.message ? error.message : "no match");
            return false;
        }

        const auto* text = reinterpret_cast<const char*>(Rel32Target(site, 3, kShutdownLength));
        if (Rel32Target(quit + kQuitBranch, 2, 6) != site ||
            std::memcmp(text, kShutdownText, sizeof(kShutdownText)) != 0)
        {
            logger(Logger::Level::Error, "the block at 0x{:016X} is not the main loop's exit. The "
                   "shutdown summary is NOT installed.", reinterpret_cast<uintptr_t>(site));
            return false;
        }

        static NearRegion region;
        std::string why;
        if (!region.Allocate(site, 4096, why))
        {
            logger(Logger::Level::Error, "the shutdown summary is NOT installed: {}", why);
            return false;
        }

        Emitter e;
        e.CallAbs(reinterpret_cast<const void*>(&LogTotals));
        e.Bytes({ 0x48, 0xBA });                    // mov rdx, imm64       ; the replaced lea
        e.U64(reinterpret_cast<uint64_t>(text));
        e.JmpAbs(site + kShutdownLength);

        uint8_t* code = region.Take(e.Size());
        if (!code || !InJumpRange(site, code))
        {
            logger(Logger::Level::Error, "the shutdown summary is NOT installed: the trampoline is "
                   "out of reach");
            return false;
        }
        e.CopyTo(code);

        g_logger = &logger;
        if (!region.Seal(why) || !WriteJump(site, kShutdownLength, code, why))
        {
            logger(Logger::Level::Error, "the shutdown summary is NOT installed: {}", why);
            return false;
        }

        logger("shutdown summary installed at 0x{:016X}.", reinterpret_cast<uintptr_t>(site));
        return true;
    }
}
