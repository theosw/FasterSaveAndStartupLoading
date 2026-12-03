#pragma once

#include "enable_parent_core.h"
#include "../common/skse_abi.h"

namespace plo::epi
{
    // Structurally verifies SkyrimSE.exe's AddChild and wraps its call sites during SKSEPlugin_Load.
    void Install(const skse::SKSEInterface* skse, const Config& cfg);

    // Called at SKSE kMessage_DataLoaded (disables & frees hash sets when !activeAfterDataLoad).
    void OnDataLoaded();

    // Resets cached sets on PreLoadGame / NewGame.
    void OnResetCache();

    // Logs a summary line at SKSE lifecycle events.
    void LogSummary(const char* when);

    bool IsInstalled() noexcept;
}  // namespace plo::epi
