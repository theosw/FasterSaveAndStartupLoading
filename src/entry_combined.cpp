// FasterSaveAndStartupLoading: universal SKSE64 plugin combining PluginFileMap + EnableParentIndex.
// Supports Skyrim SE 1.5.97, AE 1.6.x, and AE 1.7.x (SKSE 2.0.20 / 2.2.x / 2.3.x) in a single DLL
// with zero CommonLib or Address Library dependency.

#include "common/ini.h"
#include "common/logger.h"
#include "common/skse_abi.h"
#include "enable_parent_index/enable_parent_index.h"
#include "plugin_file_map/plugin_file_map.h"

#include <algorithm>
#include <cstdint>

namespace
{
    void LogRuntimeBanner(const char* name, const plo::skse::SKSEInterface* skse)
    {
        const std::uint32_t rv = skse ? skse->runtimeVersion : 0;
        const unsigned major = (rv >> 24) & 0xFFu;
        const unsigned minor = (rv >> 16) & 0xFFu;
        const unsigned build = (rv >> 4) & 0xFFFu;
        const unsigned sub = rv & 0xFu;
        plo::Log("%s %s (MIT), runtime %u.%u.%u.%u (0x%08X), skse 0x%08X",
                 name, plo::skse::kPluginVersionString, major, minor, build, sub, rv,
                 skse ? skse->skseVersion : 0);
    }

    void OnSkseMessage(plo::skse::SKSEMessage* msg)
    {
        if (!msg) return;
        switch (msg->type) {
            case plo::skse::kMessage_PostPostLoad:
                plo::pfm::OnPostPostLoad();
                break;
            case plo::skse::kMessage_DataLoaded:
                plo::epi::LogSummary("kDataLoaded");
                plo::epi::OnDataLoaded();
                plo::pfm::LogSummary("kDataLoaded");
                break;
            case plo::skse::kMessage_PreLoadGame:
                plo::epi::OnResetCache();
                break;
            case plo::skse::kMessage_PostLoadGame:
                plo::epi::LogSummary("kPostLoadGame");
                plo::pfm::LogSummary("kPostLoadGame");
                break;
            case plo::skse::kMessage_NewGame:
                plo::epi::OnResetCache();
                plo::epi::LogSummary("kNewGame");
                plo::pfm::LogSummary("kNewGame");
                break;
            case plo::skse::kMessage_SaveGame:
                plo::epi::LogSummary("kSaveGame");
                plo::pfm::LogSummary("kSaveGame");
                break;
            default:
                break;
        }
    }
}  // namespace

extern "C" {

// Signature-scanning + struct-independent: SKSE 2.2.x and 2.3.x load this DLL without Address Library.
__declspec(dllexport) plo::skse::SKSEPluginVersionData SKSEPlugin_Version = {
    plo::skse::SKSEPluginVersionData::kVersion,
    plo::skse::kPluginVersion,
    "FasterSaveAndStartupLoading",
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
    info->name = "FasterSaveAndStartupLoading";
    info->version = plo::skse::kPluginVersion;
    return skse && !skse->isEditor;
}

__declspec(dllexport) bool SKSEPlugin_Load(const plo::skse::SKSEInterface* skse)
{
    plo::GlobalLogger().OpenSkseLog(L"FasterSaveAndStartupLoading.log", skse ? skse->runtimeVersion : 0);
    LogRuntimeBanner("FasterSaveAndStartupLoading", skse);

    if (!skse || skse->isEditor) {
        plo::Log("editor or null SKSE interface: nothing installed");
        return true;
    }

    const std::wstring iniPath = plo::ini::GetPluginIniPath(L"FasterSaveAndStartupLoading.ini");

    plo::pfm::Config pfmCfg{};
    pfmCfg.enabled = plo::ini::ReadBool(iniPath, L"PluginFileMap", L"Enabled", true);
    pfmCfg.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"PluginFileMap", L"CompareFirst", 20000));
    pfmCfg.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"PluginFileMap", L"SampleEvery", 256));

    plo::epi::Config epiCfg{};
    epiCfg.enabled = plo::ini::ReadBool(iniPath, L"EnableParentIndex", L"Enabled", true);
    epiCfg.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"EnableParentIndex", L"CompareFirst", 4096));
    epiCfg.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"EnableParentIndex", L"SampleEvery", 64));
    epiCfg.activeAfterDataLoad = plo::ini::ReadBool(iniPath, L"EnableParentIndex", L"ActiveAfterDataLoad", false);

    // Confirm SKSE messaging registration before enabling lifecycle-dependent features.
    auto* messaging = static_cast<plo::skse::SKSEMessagingInterface*>(skse->QueryInterface(plo::skse::kInterface_Messaging));
    const bool listenerOk =
        messaging && messaging->RegisterListener &&
        messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", OnSkseMessage);

    // Features initialize and gate completely independently.
    plo::pfm::Initialize(pfmCfg);
    if (listenerOk || epiCfg.activeAfterDataLoad) {
        if (!listenerOk) {
            plo::Log("[EnableParentIndex] [warn] SKSE messaging listener unavailable; "
                     "ActiveAfterDataLoad=1 allows install, but lifecycle summaries/resets will not run");
        }
        plo::epi::Install(skse, epiCfg);
    } else if (epiCfg.enabled) {
        plo::Log("[EnableParentIndex] [warn] SKSE messaging listener unavailable/failed; "
                 "skipping install because ActiveAfterDataLoad=0 requires kDataLoaded");
    }

    if (!listenerOk) {
        plo::Log("[PluginFileMap] [warn] SKSE messaging listener unavailable/failed; "
                 "installing immediately instead of deferring to kMessage_PostPostLoad");
        plo::pfm::OnPostPostLoad();
    }

    return true;
}

}  // extern "C"
