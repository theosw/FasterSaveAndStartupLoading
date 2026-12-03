#pragma once

#include "mapped_stream_table.h"
#include "../common/skse_abi.h"

namespace plo::pfm
{
    // Configures PluginFileMap during SKSEPlugin_Load. Actual IAT patching is deferred
    // until OnPostPostLoad() so plugins that hook stdio during Load/PostLoad (e.g. SLOPPY)
    // are detected cleanly regardless of DLL alphabetical order.
    void Initialize(const Config& cfg);

    // Installs IAT hooks on SkyrimSE.exe during SKSE kMessage_PostPostLoad.
    void OnPostPostLoad();

    // Verifies all patched IAT slots still point to our hooks; if another module overwrote
    // any slot mid-session, disables PluginFileMap and hands all mapped streams back to UCRT.
    bool VerifyIatOwnership();

    // Logs a summary line at SKSE lifecycle events.
    void LogSummary(const char* when);

    bool IsInstalled() noexcept;
}  // namespace plo::pfm
