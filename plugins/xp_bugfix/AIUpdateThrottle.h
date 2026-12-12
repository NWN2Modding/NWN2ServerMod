#pragma once
// AIUpdateThrottle: caps how long one server frame spends walking CServerAIMaster's object list,
// and carries on next frame from where it stopped. See AIUpdateThrottle.cpp for the full account.
#include <Plugin.hpp>
#include <Logger.h>

#include <cstdint>

namespace xpbugfix
{
    /// Patches CServerAIMaster::UpdateState. `budgetMs` is upstream's AIUpdateThrottle value and
    /// must be non-zero; `statsSeconds` is how often a summary line is logged, 0 for never.
    /// A gap of `longFrameMs` or more between frames gets a line of its own; 0 for never.
    ///
    /// Returns false, having changed nothing, if any byte of this server build differs from what
    /// the patch expects.
    bool InstallAIUpdateThrottle(nwn2::PluginHost host, Logger& logger, uint32_t budgetMs,
                                 uint32_t statsSeconds, uint32_t longFrameMs);
}
