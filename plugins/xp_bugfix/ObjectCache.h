#pragma once
// ObjectCache: upstream's replacement object table (XP_BUGFIX_GAMEOBJARRAY_HOOK), rebuilt as a
// cache in front of the engine's own table. See ObjectCache.cpp for the full account.
#include <Plugin.hpp>
#include <Logger.h>

#include <cstdint>

namespace xpbugfix
{
    /// Puts a 2^`bits`-entry cache (8 bytes an entry) in front of the hottest object-id lookups.
    /// `bits` must be 15..24. `statsSeconds` is how often a summary line is logged, 0 for never.
    ///
    /// Returns false, having changed nothing, if any byte of this server build differs from what
    /// the patch expects.
    bool InstallObjectCache(nwn2::PluginHost host, Logger& logger, uint32_t bits,
                            uint32_t statsSeconds);
}
