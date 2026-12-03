#include "enable_parent_index.h"

#include "add_child_matcher.h"
#include "../common/logger.h"
#include "../common/pe_utils.h"

#include <climits>
#include <cstdint>
#include <cstring>
#include <string>

namespace plo::epi
{
    namespace
    {
        // Intentionally leaked singleton so ExitProcess never hangs on a destroyed mutex.
        EnableParentIndexCore& Core()
        {
            static auto* instance = new EnableParentIndexCore();
            return *instance;
        }

        bool g_installed = false;

        template <std::size_t SiteIdx>
        void Hook_AddChildSite(void* list, std::uint32_t* handlePtr)
        {
            Core().AddChild(list, handlePtr, SiteIdx);
        }

        constexpr AddChildFn kSiteHooks[kMaxTrackedCallSites] = {
            &Hook_AddChildSite<0>,
            &Hook_AddChildSite<1>,
            &Hook_AddChildSite<2>,
            &Hook_AddChildSite<3>,
        };

        std::uint8_t* WriteAbsJumpStub(skse::SKSETrampolineInterface* tramp, skse::PluginHandle handle, void* targetFn)
        {
            auto* stub = static_cast<std::uint8_t*>(tramp->AllocateFromBranchPool(handle, 14));
            if (!stub) return nullptr;
            const std::uint8_t jmp[6] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
            std::memcpy(stub, jmp, 6);
            const auto addr = reinterpret_cast<std::uintptr_t>(targetFn);
            std::memcpy(stub + 6, &addr, 8);
            FlushInstructionCache(GetCurrentProcess(), stub, 14);
            return stub;
        }
    }  // namespace

    void Install(const skse::SKSEInterface* skse, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[EnableParentIndex] Enabled=0 in INI: nothing installed");
            return;
        }
        if (!skse || skse->isEditor) {
            Log("[EnableParentIndex] editor or null SKSE interface: nothing installed");
            return;
        }

        auto* tramp = static_cast<skse::SKSETrampolineInterface*>(skse->QueryInterface(skse::kInterface_Trampoline));
        if (!tramp || !tramp->AllocateFromBranchPool) {
            Log("[EnableParentIndex] [error] no SKSE trampoline interface: nothing installed");
            return;
        }

        const auto* exeBase = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
        const pe::SectionView text = pe::FindSection(exeBase, ".text");
        if (!text.data || text.size == 0) {
            Log("[EnableParentIndex] [error] could not locate .text section: nothing installed");
            return;
        }

        const auto pdata = pe::ReadRuntimeFunctions(exeBase);
        const AddChildMatch match = FindAndVerifyAddChild(
            text.data, text.rva, text.size, pdata.empty() ? nullptr : &pdata);
        if (!match.found) {
            Log("[EnableParentIndex] [warn] structural verification failed (%s): feature disabled cleanly", match.error.c_str());
            return;
        }
        if (match.tailJumpCount > 0) {
            Log("[EnableParentIndex] [warn] found %zu unexpected tail-jumps to AddChild (+0x%llX): feature disabled cleanly",
                match.tailJumpCount, static_cast<unsigned long long>(match.addChildRva));
            return;
        }

        const auto baseAddr = reinterpret_cast<std::uintptr_t>(exeBase);
        EngineBindings bindings{};
        bindings.addChild = reinterpret_cast<AddChildFn>(baseAddr + match.addChildRva);
        bindings.getByType = reinterpret_cast<GetByTypeFn>(baseAddr + match.getByTypeRva);
        bindings.lockWrite = reinterpret_cast<LockFn>(baseAddr + match.lockWriteRva);
        bindings.unlockWrite = reinterpret_cast<LockFn>(baseAddr + match.unlockWriteRva);
        bindings.listLockOffset = match.listLockOffset;
        bindings.headOffset = match.headOffset;

        Core().Configure(bindings, cfg, [](const char* msg) { Log("%s", msg); });

        const skse::PluginHandle me = skse->GetPluginHandle();
        std::size_t wrapped = 0;
        char wrappedList[256]{};
        std::size_t wrappedListLen = 0;

        for (std::size_t i = 0; i < match.callSiteRvas.size(); ++i) {
            const std::uintptr_t siteRva = match.callSiteRvas[i];
            auto* site = reinterpret_cast<std::uint8_t*>(baseAddr + siteRva);

            std::int32_t rel = 0;
            std::memcpy(&rel, site + 1, sizeof(rel));
            if (site[0] != 0xE8 ||
                static_cast<std::uintptr_t>(static_cast<std::intptr_t>(baseAddr + siteRva + 5) + rel) !=
                    baseAddr + match.addChildRva) {
                Log("[EnableParentIndex] call site +0x%llX was modified by another plugin: left alone",
                    static_cast<unsigned long long>(siteRva));
                continue;
            }

            const std::size_t hookIdx = i < kMaxTrackedCallSites ? i : (kMaxTrackedCallSites - 1);
            std::uint8_t* stub = WriteAbsJumpStub(tramp, me, reinterpret_cast<void*>(kSiteHooks[hookIdx]));
            if (!stub) {
                Log("[EnableParentIndex] [error] SKSE branch pool exhausted at site +0x%llX",
                    static_cast<unsigned long long>(siteRva));
                continue;
            }

            const std::intptr_t delta =
                reinterpret_cast<std::intptr_t>(stub) - static_cast<std::intptr_t>(baseAddr + siteRva + 5);
            if (delta > INT32_MAX || delta < INT32_MIN) {
                Log("[EnableParentIndex] [error] branch stub out of rel32 range for +0x%llX",
                    static_cast<unsigned long long>(siteRva));
                continue;
            }

            const auto newRel = static_cast<std::int32_t>(delta);
            DWORD oldProtect = 0;
            if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) {
                Log("[EnableParentIndex] [error] VirtualProtect failed at +0x%llX",
                    static_cast<unsigned long long>(siteRva));
                continue;
            }
            std::memcpy(site + 1, &newRel, sizeof(newRel));
            VirtualProtect(site, 5, oldProtect, &oldProtect);
            FlushInstructionCache(GetCurrentProcess(), site, 5);
            ++wrapped;
            if (wrappedListLen + 1 < sizeof(wrappedList)) {
                const int n = std::snprintf(
                    wrappedList + wrappedListLen, sizeof(wrappedList) - wrappedListLen,
                    "%s+0x%llX", wrappedListLen == 0 ? "" : ", ",
                    static_cast<unsigned long long>(siteRva));
                if (n > 0) {
                    const auto add = static_cast<std::size_t>(n);
                    wrappedListLen = (wrappedListLen + add < sizeof(wrappedList))
                                         ? (wrappedListLen + add)
                                         : (sizeof(wrappedList) - 1);
                }
            }
        }

        if (wrapped == 0) {
            Log("[EnableParentIndex] no call sites wrapped: nothing installed");
            return;
        }

        Core().SetActive(true);
        g_installed = true;
        Log("[EnableParentIndex] installed: AddChild +0x%llX (len 0x%zX, hash %016llX, lockOff +0x%zX, "
            "LockWrite +0x%llX, GetByType +0x%llX, UnlockWrite +0x%llX); wrapped %zu of %zu call sites [%s] "
            "(ignoredNonCallerHits %zu); first %d skips checked by full walk, then 1 in %d; ActiveAfterDataLoad=%d",
            static_cast<unsigned long long>(match.addChildRva), match.addChildLen,
            static_cast<unsigned long long>(match.addChildHash), match.listLockOffset,
            static_cast<unsigned long long>(match.lockWriteRva),
            static_cast<unsigned long long>(match.getByTypeRva),
            static_cast<unsigned long long>(match.unlockWriteRva),
            wrapped, match.callSiteRvas.size(), wrappedList, match.ignoredNonCallerHits,
            cfg.compareFirst, cfg.sampleEvery, cfg.activeAfterDataLoad ? 1 : 0);
    }

    void OnDataLoaded()
    {
        if (g_installed) {
            Core().OnDataLoaded();
        }
    }

    void OnResetCache()
    {
        if (g_installed) {
            Core().ResetCache();
        }
    }

    void LogSummary(const char* when)
    {
        if (!g_installed) return;
        const StatsSnapshot s = Core().GetStats();
        Log("[EnableParentIndex] SUMMARY at %s: %s, calls %llu (site0=%llu, site1=%llu, postDataLoad=%llu), "
            "walks skipped %llu, engine handled %llu (possible dup %llu, first child %llu, empty head %llu), "
            "MISMATCHES %llu, full-walk checks %llu, sets %zu (largest %llu), rebuilds %llu (%llu steps), "
            "wrapper time %.3f s",
            when, s.active ? "on" : "OFF",
            static_cast<unsigned long long>(s.calls),
            static_cast<unsigned long long>(s.siteCalls[0]),
            static_cast<unsigned long long>(s.siteCalls[1]),
            static_cast<unsigned long long>(s.postDataLoadCalls),
            static_cast<unsigned long long>(s.skipped),
            static_cast<unsigned long long>(s.engineWalks + s.noExtra + s.emptyHead),
            static_cast<unsigned long long>(s.engineWalks),
            static_cast<unsigned long long>(s.noExtra),
            static_cast<unsigned long long>(s.emptyHead),
            static_cast<unsigned long long>(s.mismatches),
            static_cast<unsigned long long>(s.checks),
            s.activeSets, static_cast<unsigned long long>(s.largest),
            static_cast<unsigned long long>(s.rebuilds),
            static_cast<unsigned long long>(s.rebuildSteps),
            s.secondsInWrapper);
    }

    bool IsInstalled() noexcept
    {
        return g_installed;
    }
}  // namespace plo::epi
