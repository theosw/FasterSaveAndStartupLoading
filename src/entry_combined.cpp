// FasterSaveAndStartupLoading: universal SKSE64 plugin combining pure SkyrimSE.exe save-load
// and startup engine optimizations.
// Supports Skyrim SE 1.5.97, AE 1.6.x, and AE 1.7.x (SKSE 2.0.20 / 2.2.x / 2.3.x) in a single DLL
// with zero CommonLib or Address Library dependency.

#include "active_effect_compare/active_effect_compare.h"
#include "all_forms_presize/all_forms_presize.h"
#include "audio_file_found/audio_file_found.h"
#include "common/detour.h"
#include "common/ini.h"
#include "common/logger.h"
#include "common/matcher_utils.h"
#include "common/skse_abi.h"
#include "dynamic_cast_cache/dynamic_cast_cache.h"
#include "enable_parent_index/enable_parent_index.h"
#include "esm_bg_prefetch/esm_bg_prefetch.h"
#include "form_array_batch/form_array_batch.h"
#include "ini_setting_fast/ini_setting_fast.h"
#include "inlined_mod_lookup/inlined_mod_lookup.h"
#include "io_manager_fast/io_manager_fast.h"
#include "large_ref_erase/large_ref_erase.h"
#include "mod_list_index/mod_list_index.h"
#include "plugin_file_map/plugin_file_map.h"
#include "region_list_fast/region_list_fast.h"
#include "source_list_fast/source_list_fast.h"
#include "string_pool_fast/string_pool_fast.h"

#include <algorithm>
#include <cstdint>

namespace
{
    struct AllConfigs
    {
        plo::pfm::Config pfm{};
        plo::epi::Config epi{};
        plo::strpool::Config strpool{};
        plo::dyncast::Config dyncast{};
        plo::modlist::Config modlist{};
        plo::sourcelist::Config sourcelist{};
        plo::largeref::Config largeref{};
        plo::audio::Config audio{};
        plo::iniset::Config iniset{};
        plo::prefetch::Config prefetch{};
        plo::aecmp::Config aecmp{};
        plo::iomgr::Config iomgr{};
        plo::inlinedmod::Config inlinedmod{};
        plo::regionlist::Config regionlist{};
        plo::formbatch::Config formbatch{};
        plo::allforms::Config allforms{};
    };

    AllConfigs g_cfg{};
    bool g_listenerOk = false;
    bool g_postPostLoadDone = false;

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

    void InstallPostPostLoadModules()
    {
        if (g_postPostLoadDone) return;
        g_postPostLoadDone = true;

        plo::pfm::OnPostPostLoad();
        if (g_listenerOk || g_cfg.dyncast.activeAfterDataLoad) {
            plo::dyncast::Install(g_cfg.dyncast);
        } else if (g_cfg.dyncast.enabled) {
            plo::Log("[DynamicCastCache] [warn] SKSE messaging listener unavailable/failed; "
                     "skipping install because KeepActiveInGame=0 requires kDataLoaded");
        }

        const auto* exeBase = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
        plo::match::PeImageView img{};
        if (!plo::match::BuildImageView(exeBase, img)) {
            plo::Log("[v2.0] [warn] could not parse SkyrimSE.exe PE sections (.text/.rdata/.pdata); "
                     "skipping signature-matched engine modules");
            return;
        }

        // Session-long pure engine optimizations requiring no teardown callback.
        plo::audio::Install(img, g_cfg.audio);
        plo::aecmp::Install(img, g_cfg.aecmp);
        plo::iomgr::Install(img, g_cfg.iomgr);

        if (!g_listenerOk) {
            plo::Log("[v2.1] [warn] SKSE messaging listener unavailable; "
                     "skipping lifecycle-gated startup modules (BSStringPoolFast, ModListIndex, InlinedModLookupFast, "
                     "RegionListFastLookup, FormArray718BatchReverse, AllFormsTablePresize, SourceListFastMiss, "
                     "LargeRefErase, IniSettingGetFast)");
            return;
        }

        // Install AllFormsTablePresize BEFORE FormArray718BatchReverse because AllForms matches
        // the pristine ConstructObject index sequence before FormArray718BatchReverse patches it.
        plo::modlist::Install(img, g_cfg.modlist);
        plo::inlinedmod::Install(img, g_cfg.inlinedmod);
        plo::regionlist::Install(img, g_cfg.regionlist);
        plo::allforms::Install(img, g_cfg.allforms);
        plo::formbatch::Install(img, g_cfg.formbatch);
        plo::sourcelist::Install(img, g_cfg.sourcelist);
        plo::largeref::Install(img, g_cfg.largeref);
        plo::iniset::Install(img, g_cfg.iniset);
        plo::strpool::Install(img, g_cfg.strpool);
    }

    void OnSkseMessage(plo::skse::SKSEMessage* msg)
    {
        if (!msg) return;
        switch (msg->type) {
            case plo::skse::kMessage_PostPostLoad:
                InstallPostPostLoadModules();
                break;
            case plo::skse::kMessage_InputLoaded:
                plo::strpool::OnInputLoaded();
                plo::prefetch::OnInputLoaded();
                break;
            case plo::skse::kMessage_DataLoaded:
                plo::prefetch::OnDataLoaded();
                plo::epi::LogSummary("kDataLoaded");
                plo::epi::OnDataLoaded();
                plo::pfm::LogSummary("kDataLoaded");
                plo::dyncast::LogSummary("kDataLoaded");
                plo::dyncast::OnDataLoaded();
                plo::modlist::LogSummary("kDataLoaded");
                plo::modlist::OnDataLoaded();
                plo::inlinedmod::LogSummary("kDataLoaded");
                plo::inlinedmod::OnDataLoaded();
                plo::regionlist::LogSummary("kDataLoaded");
                plo::regionlist::OnDataLoaded();
                plo::formbatch::LogSummary("kDataLoaded");
                plo::formbatch::OnDataLoaded();
                plo::allforms::LogSummary("kDataLoaded");
                plo::sourcelist::LogSummary("kDataLoaded");
                plo::sourcelist::OnDataLoaded();
                plo::largeref::LogSummary("kDataLoaded");
                plo::largeref::OnDataLoaded();
                plo::audio::LogSummary("kDataLoaded");
                plo::aecmp::LogSummary("kDataLoaded");
                plo::iomgr::LogSummary("kDataLoaded");
                plo::iniset::LogSummary("kDataLoaded");
                plo::iniset::OnDataLoaded();
                plo::strpool::LogSummary("kDataLoaded");
                break;
            case plo::skse::kMessage_PreLoadGame:
                plo::epi::OnResetCache();
                plo::strpool::Teardown("kPreLoadGame");
                break;
            case plo::skse::kMessage_PostLoadGame:
                plo::strpool::Teardown("kPostLoadGame");
                plo::epi::LogSummary("kPostLoadGame");
                plo::pfm::LogSummary("kPostLoadGame");
                plo::dyncast::LogSummary("kPostLoadGame");
                plo::aecmp::LogSummary("kPostLoadGame");
                plo::iomgr::LogSummary("kPostLoadGame");
                break;
            case plo::skse::kMessage_NewGame:
                plo::epi::OnResetCache();
                plo::strpool::Teardown("kNewGame");
                plo::epi::LogSummary("kNewGame");
                plo::pfm::LogSummary("kNewGame");
                plo::dyncast::LogSummary("kNewGame");
                plo::aecmp::LogSummary("kNewGame");
                plo::iomgr::LogSummary("kNewGame");
                break;
            case plo::skse::kMessage_SaveGame:
                plo::strpool::Teardown("kSaveGame");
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

    plo::hook::GlobalPool().Initialize(skse);

    const std::wstring iniPath = plo::ini::GetPluginIniPath(L"FasterSaveAndStartupLoading.ini");

    g_cfg.pfm.enabled = plo::ini::ReadBool(iniPath, L"PluginFileMap", L"Enabled", true);
    g_cfg.pfm.bypassStreamCeiling = plo::ini::ReadBool(iniPath, L"PluginFileMap", L"BypassStreamCeiling", true);
    g_cfg.pfm.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"PluginFileMap", L"CompareFirst", 4096));
    g_cfg.pfm.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"PluginFileMap", L"SampleEvery", 256));

    g_cfg.epi.enabled = plo::ini::ReadBool(iniPath, L"EnableParentIndex", L"Enabled", true);
    g_cfg.epi.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"EnableParentIndex", L"CompareFirst", 4096));
    g_cfg.epi.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"EnableParentIndex", L"SampleEvery", 64));
    g_cfg.epi.activeAfterDataLoad = plo::ini::ReadBool(iniPath, L"EnableParentIndex", L"ActiveAfterDataLoad", false);

    g_cfg.strpool.enabled = plo::ini::ReadBool(iniPath, L"BSStringPoolFast", L"Enabled", true);
    g_cfg.strpool.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"BSStringPoolFast", L"CompareFirst", 64));
    g_cfg.strpool.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"BSStringPoolFast", L"SampleEvery", 4096));
    g_cfg.strpool.backgroundCsSeed = plo::ini::ReadBool(iniPath, L"BSStringPoolFast", L"BackgroundCsSeed", true);

    g_cfg.dyncast.enabled = plo::ini::ReadBool(iniPath, L"DynamicCastCache", L"Enabled", true);
    g_cfg.dyncast.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"DynamicCastCache", L"CompareFirst", 128));
    g_cfg.dyncast.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"DynamicCastCache", L"SampleEvery", 1024));
    g_cfg.dyncast.activeAfterDataLoad = plo::ini::ReadBool(iniPath, L"DynamicCastCache", L"KeepActiveInGame", false);

    g_cfg.modlist.enabled = plo::ini::ReadBool(iniPath, L"ModListIndex", L"Enabled", true);
    g_cfg.modlist.checkMastersChanged = plo::ini::ReadBool(iniPath, L"ModListIndex", L"CheckMastersChanged", true);
    g_cfg.modlist.lookupModByName = plo::ini::ReadBool(iniPath, L"ModListIndex", L"LookupModByName", true);
    g_cfg.modlist.resolveMasters = plo::ini::ReadBool(iniPath, L"ModListIndex", L"ResolveMasters", true);
    g_cfg.modlist.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"ModListIndex", L"CompareFirst", 64));
    g_cfg.modlist.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"ModListIndex", L"SampleEvery", 256));

    g_cfg.sourcelist.enabled = plo::ini::ReadBool(iniPath, L"SourceListFastMiss", L"Enabled", true);
    g_cfg.sourcelist.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"SourceListFastMiss", L"CompareFirst", 64));
    g_cfg.sourcelist.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"SourceListFastMiss", L"SampleEvery", 256));

    g_cfg.largeref.enabled = plo::ini::ReadBool(iniPath, L"LargeRefErase", L"Enabled", true);
    g_cfg.largeref.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"LargeRefErase", L"CompareFirst", 64));
    g_cfg.largeref.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"LargeRefErase", L"SampleEvery", 256));

    g_cfg.audio.enabled = plo::ini::ReadBool(iniPath, L"AudioFileFoundFast", L"Enabled", true);
    g_cfg.audio.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"AudioFileFoundFast", L"CompareFirst", 64));
    g_cfg.audio.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"AudioFileFoundFast", L"SampleEvery", 1024));

    g_cfg.iniset.enabled = plo::ini::ReadBool(iniPath, L"IniSettingGetFast", L"Enabled", true);
    g_cfg.iniset.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"IniSettingGetFast", L"CompareFirst", 64));
    g_cfg.iniset.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"IniSettingGetFast", L"SampleEvery", 256));

    g_cfg.prefetch.enabled = plo::ini::ReadBool(iniPath, L"EsmBgPrefetch", L"Enabled", true);
    g_cfg.prefetch.maxPrefetchMB = std::max(0, plo::ini::ReadInt(iniPath, L"EsmBgPrefetch", L"MaxPrefetchMB", 2048));
    g_cfg.prefetch.minFreeRamMB = std::max(0, plo::ini::ReadInt(iniPath, L"EsmBgPrefetch", L"MinFreeRamMB", 4096));
    g_cfg.prefetch.includeCoreBsas = plo::ini::ReadBool(iniPath, L"EsmBgPrefetch", L"IncludeCoreBsas", true);

    g_cfg.aecmp.enabled = plo::ini::ReadBool(iniPath, L"ActiveEffectCompareFast", L"Enabled", true);
    g_cfg.aecmp.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"ActiveEffectCompareFast", L"CompareFirst", 64));
    g_cfg.aecmp.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"ActiveEffectCompareFast", L"SampleEvery", 1024));

    g_cfg.iomgr.enabled = plo::ini::ReadBool(iniPath, L"IOManagerFastMap", L"Enabled", true);
    g_cfg.iomgr.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"IOManagerFastMap", L"SampleEvery", 4096));

    g_cfg.inlinedmod.enabled = plo::ini::ReadBool(iniPath, L"InlinedModLookupFast", L"Enabled", true);
    g_cfg.inlinedmod.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"InlinedModLookupFast", L"CompareFirst", 64));
    g_cfg.inlinedmod.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"InlinedModLookupFast", L"SampleEvery", 256));

    g_cfg.regionlist.enabled = plo::ini::ReadBool(iniPath, L"RegionListFastLookup", L"Enabled", true);
    g_cfg.regionlist.compareFirst = std::max(0, plo::ini::ReadInt(iniPath, L"RegionListFastLookup", L"CompareFirst", 64));
    g_cfg.regionlist.sampleEvery = std::max(0, plo::ini::ReadInt(iniPath, L"RegionListFastLookup", L"SampleEvery", 256));

    g_cfg.formbatch.enabled = plo::ini::ReadBool(iniPath, L"FormArray718BatchReverse", L"Enabled", true);

    g_cfg.allforms.enabled = plo::ini::ReadBool(iniPath, L"AllFormsTablePresize", L"Enabled", true);
    g_cfg.allforms.minPlugins = std::max(0, plo::ini::ReadInt(iniPath, L"AllFormsTablePresize", L"MinPlugins", 500));
    g_cfg.allforms.targetCapacity = static_cast<std::uint32_t>(
        std::max(0, plo::ini::ReadInt(iniPath, L"AllFormsTablePresize", L"TargetCapacity", 2097152)));

    auto* messaging = static_cast<plo::skse::SKSEMessagingInterface*>(skse->QueryInterface(plo::skse::kInterface_Messaging));
    g_listenerOk =
        messaging && messaging->RegisterListener &&
        messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", OnSkseMessage);

    plo::pfm::Initialize(g_cfg.pfm);
    plo::prefetch::Configure(g_cfg.prefetch);

    if (g_listenerOk || g_cfg.epi.activeAfterDataLoad) {
        if (!g_listenerOk) {
            plo::Log("[EnableParentIndex] [warn] SKSE messaging listener unavailable; "
                     "ActiveAfterDataLoad=1 allows install, but lifecycle summaries/resets will not run");
        }
        plo::epi::Install(skse, g_cfg.epi);
    } else if (g_cfg.epi.enabled) {
        plo::Log("[EnableParentIndex] [warn] SKSE messaging listener unavailable/failed; "
                 "skipping install because ActiveAfterDataLoad=0 requires kDataLoaded");
    }

    if (!g_listenerOk) {
        plo::Log("[v2.0] [warn] SKSE messaging listener unavailable/failed; "
                 "installing non-teardown modules immediately instead of deferring to kMessage_PostPostLoad");
        InstallPostPostLoadModules();
    }

    return true;
}

}  // extern "C"
