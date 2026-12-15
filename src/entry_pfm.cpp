// Optional standalone DLL entry point for PluginFileMap.

#include "common/ini.h"
#include "common/logger.h"
#include "common/skse_abi.h"
#include "plugin_file_map/plugin_file_map.h"

#include <algorithm>

namespace
{
    void OnSkseMessage(plo::skse::SKSEMessage* msg)
    {
        if (!msg) return;
        switch (msg->type) {
            case plo::skse::kMessage_PostPostLoad:
                plo::pfm::OnPostPostLoad();
                break;
            case plo::skse::kMessage_DataLoaded:
                plo::pfm::LogSummary("kDataLoaded");
                break;
            case plo::skse::kMessage_PostLoadGame:
                plo::pfm::LogSummary("kPostLoadGame");
                break;
            case plo::skse::kMessage_NewGame:
                plo::pfm::LogSummary("kNewGame");
                break;
            case plo::skse::kMessage_SaveGame:
                plo::pfm::LogSummary("kSaveGame");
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
    "PluginFileMap",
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
    info->name = "PluginFileMap";
    info->version = plo::skse::kPluginVersion;
    return skse && !skse->isEditor;
}

__declspec(dllexport) bool SKSEPlugin_Load(const plo::skse::SKSEInterface* skse)
{
    plo::GlobalLogger().OpenSkseLog(L"PluginFileMap.log", skse ? skse->runtimeVersion : 0);
    plo::Log("PluginFileMap %s (standalone), runtime 0x%08X",
             plo::skse::kPluginVersionString, skse ? skse->runtimeVersion : 0);
    if (!skse || skse->isEditor) return true;

    const std::wstring iniPath = plo::ini::GetPluginIniPath(L"PluginFileMap.ini");
    plo::pfm::Config cfg{};
    cfg.enabled = plo::ini::ReadBool(iniPath, L"General", L"Enabled", true);
    cfg.bypassStreamCeiling = plo::ini::ReadBool(iniPath, L"General", L"BypassStreamCeiling", true);
    cfg.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"General", L"CompareFirst", 4096));
    cfg.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"General", L"SampleEvery", 256));

    plo::pfm::Initialize(cfg);
    auto* messaging = static_cast<plo::skse::SKSEMessagingInterface*>(skse->QueryInterface(plo::skse::kInterface_Messaging));
    const bool listenerOk =
        messaging && messaging->RegisterListener &&
        messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", OnSkseMessage);
    if (!listenerOk) {
        plo::Log("[PluginFileMap] [warn] SKSE messaging listener unavailable/failed; "
                 "installing immediately instead of deferring to kMessage_PostPostLoad");
        plo::pfm::OnPostPostLoad();
    }
    return true;
}

}  // extern "C"
