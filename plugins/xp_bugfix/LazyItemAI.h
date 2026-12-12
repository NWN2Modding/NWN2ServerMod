#pragma once
// LazyItemAI: upstream's XP_BUGFIX_LAZY_ITEM_AI_HANDLING. Items join CServerAIMaster's list when
// they first need effect updates, not when they are created. See LazyItemAI.cpp.
#include <Plugin.hpp>
#include <Logger.h>

#include <cstdint>

namespace xpbugfix
{
    /// Patches CNWSItem::CNWSItem, CNWSObject::ApplyEffect and both copies of
    /// CNWSObject::UpdateEffectListEx. `statsSeconds` is the shortest gap between summary lines,
    /// 0 for never.
    ///
    /// Returns false, having changed nothing, if any byte of this server build differs from what
    /// the patch expects.
    bool InstallLazyItemAI(nwn2::PluginHost host, Logger& logger, uint32_t statsSeconds);
}
