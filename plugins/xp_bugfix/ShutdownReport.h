#pragma once
// ShutdownReport: logs each installed fix's totals when the server begins shutting down.
#include <Plugin.hpp>
#include <Logger.h>

namespace xpbugfix
{
    /// A fix's totals since start, logged once at shutdown. Must not throw.
    using TotalsFunc = void (*)() noexcept;

    /// Adds `totals` to the summary. Call before InstallShutdownReport.
    void AddShutdownTotals(TotalsFunc totals);

    /// Hooks the server's "Application Shutting Down" line, which every exit from the main loop
    /// reaches. Does nothing if no fix added totals.
    bool InstallShutdownReport(nwn2::PluginHost host, Logger& logger);
}
