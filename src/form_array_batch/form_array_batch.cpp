#include "form_array_batch.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <algorithm>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace plo::formbatch
{
    namespace
    {
        // Exact AE 1.6.1170 / 1.7.104 sequence in TESDataHandler::ConstructObject:
        //   49 81 C5 18 07 00 00   add r13, 0x718
        //   49 8D 4D 10            lea rcx, [r13 + 0x10]
        //   83 39 00               cmp dword ptr [rcx], 0        <-- idxSite (20 bytes)
        //   74 04                  je +4
        //   4D 8B 7D 00            mov r15, [r13]
        //   4D 8B 45 00            mov r8, [r13]
        //   4D 2B F8               sub r15, r8
        //   49 C1 FF 03            sar r15, 3
        constexpr std::uint8_t kFullSeq[] = {
            0x49, 0x81, 0xC5, 0x18, 0x07, 0x00, 0x00,
            0x49, 0x8D, 0x4D, 0x10,
            0x83, 0x39, 0x00,
            0x74, 0x04,
            0x4D, 0x8B, 0x7D, 0x00,
            0x4D, 0x8B, 0x45, 0x00,
            0x4D, 0x2B, 0xF8,
            0x49, 0xC1, 0xFF, 0x03,
        };
        constexpr std::size_t kIdxOffsetInSeq = 11;
        constexpr std::size_t kIdxPatchLen = 20;

        FormArrayBatchCore& Core()
        {
            static auto* inst = new FormArrayBatchCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        std::uintptr_t Hook_ConstructObjectList(void* dataHandler, void* tesFile, std::uint8_t isFirst)
        {
            return Core().ConstructObjectList(dataHandler, tesFile, isFirst);
        }
    }  // namespace

    void BatchReverseAndRotate(void** data, std::uint32_t preCount, std::uint32_t newCount) noexcept
    {
        if (!data || newCount <= preCount) return;
        const std::uint32_t added = newCount - preCount;
        if (added > 1u) {
            std::reverse(data + preCount, data + newCount);
        }
        if (preCount > 0u) {
            std::rotate(data, data + preCount, data + newCount);
        }
    }

    void FormArrayBatchCore::Configure(const Bindings& b, const Config& cfg)
    {
        m_b = b;
        m_cfg = cfg;
        m_inCall.store(false, std::memory_order_relaxed);
        m_calls.store(0, std::memory_order_relaxed);
        m_batched.store(0, std::memory_order_relaxed);
        m_rotates.store(0, std::memory_order_relaxed);
        m_anomalies.store(0, std::memory_order_relaxed);
        m_active.store(false, std::memory_order_release);
    }

    void FormArrayBatchCore::SetActive(bool active) noexcept
    {
        m_active.store(active, std::memory_order_release);
    }

    bool FormArrayBatchCore::IsActive() const noexcept
    {
        return m_active.load(std::memory_order_acquire);
    }

    void FormArrayBatchCore::EmitLog(const char* fmt, ...) const noexcept
    {
        if (!m_b.logFn) return;
        try {
            char buf[512]{};
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            m_b.logFn(buf);
        } catch (...) {
        }
    }

    std::uintptr_t FormArrayBatchCore::ConstructObjectList(void* dataHandler, void* tesFile, std::uint8_t isFirst)
    {
        if (!m_active.load(std::memory_order_acquire) || !dataHandler || !m_b.appendFlag) {
            return m_b.origConstructObjList(dataHandler, tesFile, isFirst);
        }
        if (m_inCall.exchange(true, std::memory_order_acq_rel)) {
            return m_b.origConstructObjList(dataHandler, tesFile, isFirst);
        }

        auto* arr = reinterpret_cast<BstPtrArray*>(
            static_cast<std::uint8_t*>(dataHandler) + m_b.arrayOffset);
        const std::uint32_t preCount = arr->size;
        *m_b.appendFlag = 1;
        std::atomic_thread_fence(std::memory_order_release);

        // RAII guard ensures *appendFlag, appended suffix order, and m_inCall are ALWAYS
        // restored even if origConstructObjList unwinds via an exception.
        struct BatchScopeGuard
        {
            FormArrayBatchCore* self;
            BstPtrArray* arr;
            std::uint32_t preCount;
            ~BatchScopeGuard()
            {
                *self->m_b.appendFlag = 0;
                std::atomic_thread_fence(std::memory_order_release);

                const std::uint32_t newCount = arr->size;
                self->m_calls.fetch_add(1, std::memory_order_relaxed);
                if (newCount > preCount) {
                    if (!arr->data) {
                        self->m_anomalies.fetch_add(1, std::memory_order_relaxed);
                        self->m_active.store(false, std::memory_order_release);
                        self->EmitLog("[FormArray718BatchReverse] ANOMALY: null data for size %u -> %u; disabling",
                                      preCount, newCount);
                    } else {
                        const std::uint32_t added = newCount - preCount;
                        self->m_batched.fetch_add(added, std::memory_order_relaxed);
                        BatchReverseAndRotate(arr->data, preCount, newCount);
                        if (preCount > 0u) {
                            self->m_rotates.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                } else if (newCount < preCount) {
                    self->m_anomalies.fetch_add(1, std::memory_order_relaxed);
                    self->m_active.store(false, std::memory_order_release);
                    self->EmitLog("[FormArray718BatchReverse] ANOMALY: size shrank %u -> %u; disabling",
                                  preCount, newCount);
                }
                self->m_inCall.store(false, std::memory_order_release);
            }
        } guard{ this, arr, preCount };

        return m_b.origConstructObjList(dataHandler, tesFile, isFirst);
    }

    void FormArrayBatchCore::Teardown() noexcept
    {
        m_active.store(false, std::memory_order_release);
        if (m_b.appendFlag) {
            *m_b.appendFlag = 0;
            std::atomic_thread_fence(std::memory_order_release);
        }
    }

    Stats FormArrayBatchCore::GetStats() const noexcept
    {
        return {
            m_calls.load(std::memory_order_relaxed),
            m_batched.load(std::memory_order_relaxed),
            m_rotates.load(std::memory_order_relaxed),
            m_anomalies.load(std::memory_order_relaxed),
        };
    }

    MatchResult FindAndVerifyFormArrayBatch(const match::PeImageView& img)
    {
        MatchResult out{};
        if (!img.text.data || img.text.size < 64 || img.pdata.empty()) return out;

        // 1. Find unique 31-byte +0x718 index calculation inside ConstructObject.
        const std::size_t off = match::FindBytes(
            img.text.data, img.text.size, 0, img.text.size, kFullSeq, sizeof(kFullSeq));
        if (off == match::kNotFound) return out;
        if (match::FindBytes(img.text.data, img.text.size, off + 1, img.text.size, kFullSeq, sizeof(kFullSeq)) != match::kNotFound) {
            return out;  // ambiguous
        }

        const std::uintptr_t seqRva = img.text.rva + off;
        const std::uintptr_t idxSiteRva = seqRva + kIdxOffsetInSeq;
        const pe::RuntimeFuncRange* coRng = pe::FindRuntimeFunction(img.pdata, idxSiteRva);
        if (!coRng) return out;

        const std::size_t coIdx = static_cast<std::size_t>(coRng - img.pdata.data());
        if (coIdx == 0) return out;

        // 2. ConstructObjectList is the immediately preceding .pdata function.
        const pe::RuntimeFuncRange& colRng = img.pdata[coIdx - 1];
        const std::size_t colLen = colRng.endRva - colRng.beginRva;
        if (colLen < 0x200 || colLen > 0x600) return out;

        // 3. Find all E8 direct call sites to ConstructObjectList inside valid .pdata functions.
        std::unordered_map<std::uintptr_t, std::vector<std::uintptr_t>> byCallerFn;
        std::size_t totalCallers = 0;
        for (std::size_t i = 0; i + 5 <= img.text.size; ++i) {
            if (img.text.data[i] != 0xE8) continue;
            const std::uintptr_t siteRva = img.text.rva + i;
            if (match::DecodeRel32(siteRva + 5, img.text.data + i + 1) != colRng.beginRva) continue;
            const pe::RuntimeFuncRange* callerRng = pe::FindRuntimeFunction(img.pdata, siteRva);
            if (!callerRng) continue;
            byCallerFn[callerRng->beginRva].push_back(siteRva);
            ++totalCallers;
        }
        if (totalCallers != 3) return out;

        std::uintptr_t loadFilesRva = 0;
        std::uintptr_t cs1 = 0;
        std::uintptr_t cs2 = 0;
        int pairFnCount = 0;
        for (const auto& kv : byCallerFn) {
            if (kv.second.size() == 2) {
                loadFilesRva = kv.first;
                cs1 = kv.second[0];
                cs2 = kv.second[1];
                ++pairFnCount;
            }
        }
        if (pairFnCount != 1 || loadFilesRva == 0 || cs1 == 0 || cs2 == 0) return out;

        out.found = true;
        out.constructObjRva = coRng->beginRva;
        out.idxSiteRva = idxSiteRva;
        out.constructObjListRva = colRng.beginRva;
        out.loadFilesRva = loadFilesRva;
        out.callSite1Rva = cs1;
        out.callSite2Rva = cs2;
        out.arrayOffset = 0x718;
        return out;
    }

    bool Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[FormArray718BatchReverse] disabled in INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        const MatchResult m = FindAndVerifyFormArrayBatch(img);
        if (!m.found) {
            Log("[FormArray718BatchReverse] not present on this runtime (AE 1.6+/1.7+ inlined index only); skipping");
            return false;
        }

        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        const std::uintptr_t idxSite = base + m.idxSiteRva;
        const std::uintptr_t cs1 = base + m.callSite1Rva;
        const std::uintptr_t cs2 = base + m.callSite2Rva;
        const std::uintptr_t colAddr = base + m.constructObjListRva;

        // Re-verify live bytes at idxSite and both call sites before allocating/patching.
        if (std::memcmp(reinterpret_cast<const void*>(idxSite), kFullSeq + kIdxOffsetInSeq, kIdxPatchLen) != 0) {
            Log("[FormArray718BatchReverse] [warn] live bytes at idxSite +0x%llX changed (already hooked?); skipping",
                static_cast<unsigned long long>(m.idxSiteRva));
            return false;
        }
        auto verifyCall = [colAddr](std::uintptr_t site) -> bool {
            const auto* p = reinterpret_cast<const std::uint8_t*>(site);
            return p[0] == 0xE8 && match::DecodeRel32(site + 5, p + 1) == colAddr;
        };
        if (!verifyCall(cs1) || !verifyCall(cs2)) {
            Log("[FormArray718BatchReverse] [warn] LoadFiles call sites already redirected; skipping");
            return false;
        }

        std::uint8_t* flagPage = hook::TrampolinePool::AllocNearbyRWPage(idxSite);
        if (!flagPage) {
            Log("[FormArray718BatchReverse] [warn] nearby RW flag page alloc failed; skipping");
            return false;
        }
        flagPage[0] = 0;

        // Instruction at idxSite+7 is 7 bytes: 80 3D <disp32> 00 (next RIP = idxSite + 14).
        const std::intptr_t flagDisp =
            reinterpret_cast<std::intptr_t>(flagPage) - static_cast<std::intptr_t>(idxSite + 14);
        if (flagDisp < INT32_MIN || flagDisp > INT32_MAX) {
            VirtualFree(flagPage, 0, MEM_RELEASE);
            Log("[FormArray718BatchReverse] [warn] flag page out of rel32 range; skipping");
            return false;
        }

        FormArrayBatchCore::Bindings b{};
        b.origConstructObjList = reinterpret_cast<FormArrayBatchCore::ConstructObjListFn>(colAddr);
        b.appendFlag = flagPage;
        b.arrayOffset = m.arrayOffset;
        b.logFn = [](const char* msg) { Log("%s", msg); };
        Core().Configure(b, cfg);

        // Patch both call sites first while m_active == false (pure pass-through) so a call-site
        // failure never leaves an orphaned index patch or leaked flag page.
        if (!hook::PatchDirectCallSite("LoadFiles::ConstructObjectList#1", cs1, colAddr, &Hook_ConstructObjectList) ||
            !hook::PatchDirectCallSite("LoadFiles::ConstructObjectList#2", cs2, colAddr, &Hook_ConstructObjectList)) {
            VirtualFree(flagPage, 0, MEM_RELEASE);
            Log("[FormArray718BatchReverse] [warn] call site patch failed; skipping");
            return false;
        }

        // Patch 20-byte index calculation (vanilla index=0 when flag==0, arr->size when flag==1):
        //   0..3:   4D 8B 45 00          mov r8, [r13]
        //   4..6:   45 31 FF             xor r15d, r15d
        //   7..13:  80 3D <disp32> 00    cmp byte ptr [rip+flagDisp], 0
        //   14..15: 74 03                je +3 (to nop)
        //   16..18: 44 8B 39             mov r15d, dword ptr [rcx]
        //   19:     90                   nop
        std::uint8_t patch[kIdxPatchLen]{};
        patch[0] = 0x4D; patch[1] = 0x8B; patch[2] = 0x45; patch[3] = 0x00;
        patch[4] = 0x45; patch[5] = 0x31; patch[6] = 0xFF;
        patch[7] = 0x80; patch[8] = 0x3D;
        const auto fd32 = static_cast<std::int32_t>(flagDisp);
        std::memcpy(patch + 9, &fd32, sizeof(fd32));
        patch[13] = 0x00;
        patch[14] = 0x74; patch[15] = 0x03;
        patch[16] = 0x44; patch[17] = 0x8B; patch[18] = 0x39;
        patch[19] = 0x90;

        DWORD oldProtect = 0;
        auto* pIdx = reinterpret_cast<std::uint8_t*>(idxSite);
        if (!VirtualProtect(pIdx, kIdxPatchLen, PAGE_EXECUTE_READWRITE, &oldProtect)) {
            VirtualFree(flagPage, 0, MEM_RELEASE);
            Log("[FormArray718BatchReverse] [warn] VirtualProtect on idxSite failed (%lu)", GetLastError());
            return false;
        }
        std::memcpy(pIdx, patch, kIdxPatchLen);
        DWORD ignored = 0;
        VirtualProtect(pIdx, kIdxPatchLen, oldProtect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), pIdx, kIdxPatchLen);

        Core().SetActive(true);
        g_installed.store(true, std::memory_order_release);
        Log("[FormArray718BatchReverse] installed idxSite=+0x%llX cs1=+0x%llX cs2=+0x%llX col=+0x%llX",
            static_cast<unsigned long long>(m.idxSiteRva),
            static_cast<unsigned long long>(m.callSite1Rva),
            static_cast<unsigned long long>(m.callSite2Rva),
            static_cast<unsigned long long>(m.constructObjListRva));
        return true;
    }

    void OnDataLoaded()
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        Core().Teardown();
    }

    void LogSummary(const char* phase)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const Stats st = Core().GetStats();
        Log("[FormArray718BatchReverse] [%s] calls=%llu batched=%llu rotates=%llu anomalies=%llu active=%d",
            phase ? phase : "summary",
            static_cast<unsigned long long>(st.calls),
            static_cast<unsigned long long>(st.batched),
            static_cast<unsigned long long>(st.rotates),
            static_cast<unsigned long long>(st.anomalies),
            Core().IsActive() ? 1 : 0);
    }
}  // namespace plo::formbatch
