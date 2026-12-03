// Optional standalone DLL entry point for EnableParentIndex.

#include "common/ini.h"
#include "common/logger.h"
#include "common/skse_abi.h"
#include "enable_parent_index/enable_parent_index.h"

#include <algorithm>

namespace
{
    void OnSkseMessage(plo::skse::SKSEMessage* msg)
    {
        if (!msg) return;
        switch (msg->type) {
            case plo::skse::kMessage_DataLoaded:
                plo::epi::LogSummary("kDataLoaded");
                plo::epi::OnDataLoaded();
                break;
            case plo::skse::kMessage_PreLoadGame:
                plo::epi::OnResetCache();
                break;
            case plo::skse::kMessage_PostLoadGame:
                plo::epi::LogSummary("kPostLoadGame");
                break;
            case plo::skse::kMessage_NewGame:
                plo::epi::OnResetCache();
                plo::epi::LogSummary("kNewGame");
                break;
            case plo::skse::kMessage_SaveGame:
                plo::epi::LogSummary("kSaveGame");
                break;
            default:
                break;
        }
    }
}  // namespace

extern "C" {

__declspec(dllexport) plo::skse::SKSEPluginVersionData SKSEPlugin_Version = {
    plo::skse::SKSEPluginVersionData::kVersion,
    plo::skse::kPluginVersion,
    "EnableParentIndex",
    "Theo",
    "",
    plo::skse::SKSEPluginVersionData::kVersionIndependentEx_NoStructUse,
    plo::skse::SKSEPluginVersionData::kVersionIndependent_Signatures,
    { 0 },
    0,
};

__declspec(dllexport) bool SKSEPlugin_Query(const plo::skse::SKSEInterface* skse, plo::skse::PluginInfo* info)
{
    if (!info) return false;
    info->infoVersion = plo::skse::PluginInfo::kInfoVersion;
    info->name = "EnableParentIndex";
    info->version = plo::skse::kPluginVersion;
    return skse && !skse->isEditor;
}

__declspec(dllexport) bool SKSEPlugin_Load(const plo::skse::SKSEInterface* skse)
{
    plo::GlobalLogger().OpenSkseLog(L"EnableParentIndex.log", skse ? skse->runtimeVersion : 0);
    plo::Log("EnableParentIndex %s (standalone), runtime 0x%08X",
             plo::skse::kPluginVersionString, skse ? skse->runtimeVersion : 0);
    if (!skse || skse->isEditor) return true;

    const std::wstring iniPath = plo::ini::GetPluginIniPath(L"EnableParentIndex.ini");
    plo::epi::Config cfg{};
    cfg.enabled = plo::ini::ReadBool(iniPath, L"General", L"Enabled", true);
    cfg.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"General", L"CompareFirst", 4096));
    cfg.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"General", L"SampleEvery", 64));
    cfg.activeAfterDataLoad = plo::ini::ReadBool(iniPath, L"General", L"ActiveAfterDataLoad", false);

    auto* messaging = static_cast<plo::skse::SKSEMessagingInterface*>(skse->QueryInterface(plo::skse::kInterface_Messaging));
    const bool listenerOk =
        messaging && messaging->RegisterListener &&
        messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", OnSkseMessage);

    if (listenerOk || cfg.activeAfterDataLoad) {
        if (!listenerOk) {
            plo::Log("[EnableParentIndex] [warn] SKSE messaging listener unavailable; "
                     "ActiveAfterDataLoad=1 allows install, but lifecycle summaries/resets will not run");
        }
        plo::epi::Install(skse, cfg);
    } else if (cfg.enabled) {
        plo::Log("[EnableParentIndex] [warn] SKSE messaging listener unavailable/failed; "
                 "skipping install because ActiveAfterDataLoad=0 requires kDataLoaded");
    }
    return true;
}

}  // extern "C"
