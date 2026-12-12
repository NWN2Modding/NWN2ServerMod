#pragma once
// FacingPrecision: upstream's FacingPrecision setting. See FacingPrecision.cpp.
#include <Plugin.hpp>
#include <Logger.h>

namespace xpbugfix
{
    /// Sets how far a creature's facing may drift before clients are sent an update. `value` is the
    /// cosine of that angle: stock 0.95, upstream's default 0.999.
    ///
    /// Returns false, having changed nothing, if the three uses are not found as expected.
    bool InstallFacingPrecision(nwn2::PluginHost host, Logger& logger, float value);
}
