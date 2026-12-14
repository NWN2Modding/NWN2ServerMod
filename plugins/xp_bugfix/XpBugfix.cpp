// xp_bugfix, ported from NWNX4 to the NWN2ServerMod C ABI.
//
// Original: Copyright (C) 2008 Skywing (skywing@valhallalegends.com). GPL v2 or later.
//
// The original xp_bugfix is a collection of independent patches to nwn2server: crash fixes, performance
// fixes, and a few behaviour changes, each one switched by an ini key. This port brings them over
// one at a time. Each fix lives in its own file and is installed from OnInitialize if its key is
// set; a fix that cannot verify the code it patches refuses to install and leaves the server stock.
//
// Ported so far, in the order they are installed:
//   InitialAttachmentPointCount -> initial_attachment_point_count   MemoryConstants.cpp
//   InitialAreaAABBCount   -> initial_area_aabb_count     MemoryConstants.cpp
//   GAMEOBJARRAY_HOOK      -> object_cache_bits     ObjectCache.cpp
//   LAZY_ITEM_AI_HANDLING  -> lazy_item_ai          LazyItemAI.cpp
//   AIUpdateThrottle       -> ai_update_throttle    AIUpdateThrottle.cpp
//   AuroraServerNWScript's null RunScriptCallback -> discard_scripts_run   ScriptsRun.cpp
//   NullDerefCrash2/6/7/8/10/11/12 -> crash_fixes   CrashFixes.cpp
//   CalcPositionLoop0/1    -> crash_fixes           CrashFixes.cpp
//   CheckUncompress0       -> crash_fixes           CrashFixes.cpp (1 is fixed in EE)
//   ResolveSafeProjectile, FindFace/IsValid, Pathfinder ClearPath, spell list counters,
//   UnpossessFamiliar      -> crash_fixes           CrashFixes.cpp
//   GetClientObjectByClientId, HasFeat patches -> fast_client_lookup   ClientLookup.cpp
//   FacingPrecision        -> facing_precision      FacingPrecision.cpp
//
// Not from NWNX4: publish_module_description (ModuleDescription.cpp), for a field 1.23 sent in its
// query reply and EE leaves empty.
//
// Each installed fix also logs its totals when the server shuts down (ShutdownReport.cpp).
//
// Not ported: DatabaseBufferCount, which capped CodeBase's buffers. EE's x64 campaign database is
// SQLite; there is no CodeBase in the image.
//
// Not ported: SERVERAI_USES_POINTERS, which stores object pointers in CServerAIMaster's list in
// place of ids. The list's slots are 4 bytes and a pointer is 8 on x64, so it cannot be done in
// place, and with the object cache the AI loop's lookup is already one cache read and one node read
// - all that a parallel pointer list would save, at the price of hooking every add, remove and
// reorder of the list.
//
// What changed from the NWNX4 version:
//   Plugin subclass              -> nwn2::PluginBase
//   xp_bugfix.ini                -> xp_bugfix.yml, matching nwn2mod.config
//   __declspec(naked) asm        -> trampolines emitted at runtime (CodePatch.h); MSVC has no
//                                   inline assembly on x64
//   fixed 32-bit offsets         -> byte patterns via the loader's IAddressService, with every
//                                   patched byte verified before writing
//
// Script contract: registers as BUGFIX, as upstream, so nwnx_bugfix.nss keeps working. Its two
// functions are not ported yet - GetIsTLSEnabled always returns FALSE, and SetGameObjectUpdateTime
// is logged and ignored.
#include <Plugin.hpp>
#include <Logger.h>
#include <Data.h>
#include <Yaml.h>

#include "../common/LogConfig.h"
#include "AIUpdateThrottle.h"
#include "ClientLookup.h"
#include "CodePatch.h"
#include "CrashFixes.h"
#include "FacingPrecision.h"
#include "LazyItemAI.h"
#include "MemoryConstants.h"
#include "ModuleDescription.h"
#include "ObjectCache.h"
#include "ScriptsRun.h"
#include "ShutdownReport.h"

#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace
{
    constexpr const char* kVersion = "0.6.0";

    HMODULE GetOwnModule()
    {
        HMODULE hModule = nullptr;
        ::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetOwnModule),
            &hModule);
        return hModule;
    }

    std::filesystem::path OwnPath()
    {
        return std::filesystem::path(GetFullModulePath(GetOwnModule()));
    }

    Logger& GetLogger()
    {
        // File only. Some fixes log from inside the server's main loop, and the other two sinks
        // cost per line on a service: stdout goes nowhere, and OutputDebugStringW raises and
        // swallows an exception on every call when no debugger is attached.
        static Logger logger(OwnPath().replace_extension(L".log"), false, false);
        return logger;
    }

    struct XpBugfixConfig
    {
        /// Upstream's null-dereference guards. Always on upstream; here, like every fix, off unless set.
        std::optional<bool> crash_fixes;

        /// Upstream's InitialAttachmentPointCount: attachment points a game object allocates on
        /// its first one. Stock 16. 0, or absent, leaves it stock.
        std::optional<int> initial_attachment_point_count;

        /// Upstream's InitialAreaAABBCount: collision boxes an area allocates when created.
        /// Stock 2000. 0, or absent, leaves it stock.
        std::optional<int> initial_area_aabb_count;

        /// Upstream's replacement object table, as a cache of 2^n entries (8 bytes each) in front
        /// of the engine's own. 0, or absent, leaves lookups stock.
        std::optional<int> object_cache_bits;

        /// Upstream's lazy item AI handling: items join the AI list on their first effect that
        /// needs updates, not on creation.
        std::optional<bool> lazy_item_ai;

        /// Upstream's AIUpdateThrottle: milliseconds per frame the AI list may take before the
        /// rest is deferred to the next frame. 0, or absent, leaves the loop stock.
        std::optional<int> ai_update_throttle;

        /// From AuroraServerNWScript: don't record script names in CServerAIMaster's debug
        /// string, which grows without limit while no players are on.
        std::optional<bool> discard_scripts_run;

        /// Upstream's GetClientObjectByClientId and HasFeat patches: find a player by object id
        /// without walking the object table, and skip HasFeat's expansion check.
        std::optional<bool> fast_client_lookup;

        /// Upstream's FacingPrecision: the dot product below which a facing update is sent.
        /// Stock 0.95, upstream 0.999. 0, or absent, leaves it stock.
        std::optional<double> facing_precision;

        /// Not upstream: copy the module's description into the query reply, as 1.23 sent it.
        std::optional<bool> publish_module_description;

        /// A gap between frames of this many ms or more gets a line saying where the time went.
        /// Needs ai_update_throttle. Defaults to 300; 0 for never.
        std::optional<int> long_frame_ms;

        /// How often fixes that keep statistics log a summary. 0 for never.
        std::optional<int> stats_seconds;

        /// Log verbosity: none, error, warning, info, debug or trace. NWNX4's key and values.
        std::optional<std::string> log_level;

        /// Rotate the log past this size. Accepts a K, M or G suffix; 0 disables rotation.
        std::optional<std::string> log_max_file_size;
    };
}

/// <summary>Lets <c>YAML::Node</c> decode <see cref="XpBugfixConfig"/>.</summary>
template <>
struct YAML::convert<XpBugfixConfig>
{
    static bool decode(const Node& node, XpBugfixConfig& c)
    {
        if (!node.IsMap())
        {
            return false;
        }

        c.crash_fixes = node["crash_fixes"].as<std::optional<bool>>(std::nullopt);
        c.initial_attachment_point_count =
            node["initial_attachment_point_count"].as<std::optional<int>>(std::nullopt);
        c.initial_area_aabb_count =
            node["initial_area_aabb_count"].as<std::optional<int>>(std::nullopt);
        c.object_cache_bits  = node["object_cache_bits"].as<std::optional<int>>(std::nullopt);
        c.lazy_item_ai       = node["lazy_item_ai"].as<std::optional<bool>>(std::nullopt);
        c.ai_update_throttle = node["ai_update_throttle"].as<std::optional<int>>(std::nullopt);
        c.discard_scripts_run = node["discard_scripts_run"].as<std::optional<bool>>(std::nullopt);
        c.fast_client_lookup = node["fast_client_lookup"].as<std::optional<bool>>(std::nullopt);
        c.facing_precision   = node["facing_precision"].as<std::optional<double>>(std::nullopt);
        c.publish_module_description =
            node["publish_module_description"].as<std::optional<bool>>(std::nullopt);
        c.long_frame_ms      = node["long_frame_ms"].as<std::optional<int>>(std::nullopt);
        c.stats_seconds      = node["stats_seconds"].as<std::optional<int>>(std::nullopt);
        c.log_level          = node["log_level"].as<std::optional<std::string>>(std::nullopt);
        c.log_max_file_size  = node["log_max_file_size"].as<std::optional<std::string>>(std::nullopt);
        return true;
    }
};

namespace
{
    XpBugfixConfig LoadConfig()
    {
        auto path = OwnPath().replace_extension(L".yml");
        if (!std::filesystem::exists(path))
        {
            GetLogger()("no config at {}; every fix stays off.", path.string());
            return {};
        }

        auto config = Yaml::FromFile<XpBugfixConfig>(path);
        if (!config)
        {
            GetLogger()(Logger::Level::Error, "could not read {}: {}. Every fix stays off.",
                        path.string(), config.error());
            return {};
        }

        return *config;
    }

    class XpBugfix : public nwn2::PluginBase
    {
    public:
        const char* GetPluginId() const override { return "BUGFIX"; }

        void OnInitialize(nwn2::PluginHost host) override
        {
            XpBugfixConfig config = LoadConfig();
            nwn2ports::ApplyLogConfig(GetLogger(), config);
            GetLogger()("xp_bugfix {}; log times are local (UTC{}).", kVersion, Logger::UtcOffset());

            int statsSeconds = config.stats_seconds.value_or(60);
            if (statsSeconds < 0)
            {
                GetLogger()(Logger::Level::Warning, "stats_seconds {} is negative; using 0.",
                            statsSeconds);
                statsSeconds = 0;
            }

            if (config.crash_fixes.value_or(false))
            {
                xpbugfix::InstallCrashFixes(host, GetLogger());
            }
            else
            {
                GetLogger()("crash_fixes is off; no crash guard is installed.");
            }

            InstallMemoryConstantsFromConfig(host, config);
            InstallObjectCacheFromConfig(host, config, statsSeconds);

            if (config.lazy_item_ai.value_or(false))
            {
                xpbugfix::InstallLazyItemAI(host, GetLogger(), static_cast<uint32_t>(statsSeconds));
            }
            else
            {
                GetLogger()("lazy_item_ai is off; items join the AI list on creation, as stock.");
            }

            int throttle = config.ai_update_throttle.value_or(0);
            if (throttle < 0)
            {
                GetLogger()(Logger::Level::Warning,
                            "ai_update_throttle {} is negative; leaving the AI loop stock.",
                            throttle);
                throttle = 0;
            }

            if (throttle == 0)
            {
                GetLogger()("ai_update_throttle is 0; the AI loop is left stock.");
            }
            else
            {
                if (throttle > 1000)
                {
                    GetLogger()(Logger::Level::Warning,
                                "ai_update_throttle {} ms is longer than a second; frames will "
                                "rarely be throttled at all.", throttle);
                }

                const int longFrame = config.long_frame_ms.value_or(300);
                xpbugfix::InstallAIUpdateThrottle(host, GetLogger(),
                                                  static_cast<uint32_t>(throttle),
                                                  static_cast<uint32_t>(statsSeconds),
                                                  static_cast<uint32_t>(longFrame < 0 ? 0 : longFrame));
            }

            if (config.discard_scripts_run.value_or(false))
            {
                xpbugfix::InstallDiscardScriptsRun(host, GetLogger());
            }
            else
            {
                GetLogger()("discard_scripts_run is off; script names are recorded, as stock.");
            }

            if (config.fast_client_lookup.value_or(false))
            {
                xpbugfix::InstallClientLookup(host, GetLogger());
            }
            else
            {
                GetLogger()("fast_client_lookup is off; players are found by object id as stock.");
            }

            const double facing = config.facing_precision.value_or(0.0);
            if (facing == 0.0)
            {
                GetLogger()("facing_precision is 0; facing updates use the stock 0.95.");
            }
            else if (facing < 0.5 || facing > 1.0)
            {
                GetLogger()(Logger::Level::Warning,
                            "facing_precision {} is outside 0.5..1; leaving the stock 0.95.", facing);
            }
            else
            {
                xpbugfix::InstallFacingPrecision(host, GetLogger(), static_cast<float>(facing));
            }

            if (config.publish_module_description.value_or(false))
            {
                xpbugfix::InstallModuleDescription(host, GetLogger());
            }
            else
            {
                GetLogger()("publish_module_description is off; the query reply has no module "
                            "description, as stock.");
            }

            xpbugfix::InstallShutdownReport(host, GetLogger());

            if (const std::string regions = xpbugfix::DescribeRegions(); !regions.empty())
            {
                GetLogger()("trampoline pages (a sampler shows these as outside any module): {}",
                            regions);
            }
        }

        bool OnNWNXGetInt(const char* function, const char* /*param1*/, int32_t /*param2*/,
                          int32_t& outValue) override
        {
            std::string_view fn(function ? function : "");

            // nwnx_bugfix.nss's GetIsTLSEnabled. TLS rode on upstream's replacement net layer,
            // which does not exist for EE, so no player is ever on TLS here.
            if (fn == "GET PLAYER TLS ENABLED")
            {
                outValue = 0;
                return true;
            }

            return false;
        }

        void OnNWNXSetInt(const char* function, const char* /*param1*/, int32_t /*param2*/,
                          int32_t value) override
        {
            std::string_view fn(function ? function : "");

            if (fn == "GAMEOBJUPDATETIME" && !_warnedGameObjUpdateTime)
            {
                _warnedGameObjUpdateTime = true;
                GetLogger()(Logger::Level::Warning,
                            "a script called SetGameObjectUpdateTime({}); GameObjUpdateTime is not "
                            "ported, so it has no effect. Logged once.", value);
            }
        }

        void OnNWNXGetString(const char* function, const char* /*param1*/, int32_t /*param2*/,
                             nwn2::StringResult& result) override
        {
            std::string_view fn(function ? function : "");

            if (fn == "GET SUBCLASS")         { result.Set("BUGFIX"); }
            else if (fn == "GET VERSION")     { result.Set(kVersion); }
            else if (fn == "GET DESCRIPTION") { result.Set("Server bugfixes and patches."); }
        }

        void OnUnhandledException(const char* callback, const char* what) noexcept override
        {
            GetLogger()(Logger::Level::Error, "exception escaping {}: {}",
                        callback ? callback : "?", what ? what : "?");
        }

    private:
        static void InstallMemoryConstantsFromConfig(nwn2::PluginHost host,
                                                     const XpBugfixConfig& config)
        {
            const int points = config.initial_attachment_point_count.value_or(0);
            if (points == 0)
            {
                GetLogger()("initial_attachment_point_count is 0; game objects start with 16, "
                            "as stock.");
            }
            else if (points < 1 || points > 15)
            {
                GetLogger()(Logger::Level::Warning,
                            "initial_attachment_point_count {} is outside 1..15; leaving the "
                            "stock 16.", points);
            }
            else
            {
                xpbugfix::InstallInitialAttachmentPointCount(host, GetLogger(),
                                                             static_cast<uint32_t>(points));
            }

            const int boxes = config.initial_area_aabb_count.value_or(0);
            if (boxes == 0)
            {
                GetLogger()("initial_area_aabb_count is 0; areas start with 2000, as stock.");
            }
            else if (boxes < 1 || boxes > 1999)
            {
                GetLogger()(Logger::Level::Warning,
                            "initial_area_aabb_count {} is outside 1..1999; leaving the stock "
                            "2000.", boxes);
            }
            else
            {
                xpbugfix::InstallInitialAreaAABBCount(host, GetLogger(),
                                                      static_cast<uint32_t>(boxes));
            }
        }

        static void InstallObjectCacheFromConfig(nwn2::PluginHost host, const XpBugfixConfig& config,
                                                 int statsSeconds)
        {
            const int bits = config.object_cache_bits.value_or(0);
            if (bits == 0)
            {
                GetLogger()("object_cache_bits is 0; object lookups are left stock.");
                return;
            }

            if (bits < 15 || bits > 24)
            {
                GetLogger()(Logger::Level::Warning,
                            "object_cache_bits {} is outside 15..24; object lookups are left "
                            "stock.", bits);
                return;
            }

            xpbugfix::InstallObjectCache(host, GetLogger(), static_cast<uint32_t>(bits),
                                         static_cast<uint32_t>(statsSeconds));
        }

        bool _warnedGameObjUpdateTime = false;
    };
}

NWN2_EXPORT_PLUGIN(XpBugfix)
