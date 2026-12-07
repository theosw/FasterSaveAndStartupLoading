#include "source_list_fast.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace plo::sourcelist
{
    namespace
    {
        // Shared body signature immediately after the 5/6-byte push sequence in both SE 1.5.97 and AE 1.6.x/1.7.x:
        // sub rsp, 40h; mov qword ptr [rsp+20h], -2; mov [rsp+68h], rbx; mov [rsp+70h], rbp
        constexpr std::uint8_t kInternAppendBody[] = {
            0x48, 0x83, 0xEC, 0x40,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
            0x48, 0x89, 0x5C, 0x24, 0x68,
            0x48, 0x89, 0x6C, 0x24, 0x70,
        };

        using MmInitFn = void (*)(void*, void*);
        using MmAllocFn = void* (*)(void*, std::size_t, std::uint32_t, std::uint32_t);
        using SlCtorFn = SourceList* (*)(void*, SourceList*, const void*);
        using SlAppendSlotFn = std::int32_t (*)(std::uint32_t*, AllocDesc*, std::uint32_t, std::uint32_t);

        std::uintptr_t g_base = 0;
        SourceListMatch g_match{};
        MmInitFn e_MmInit = nullptr;
        MmAllocFn e_MmAlloc = nullptr;
        SlCtorFn e_SlCtor = nullptr;
        SlAppendSlotFn e_SlAppendSlot = nullptr;

        thread_local bool t_inHook = false;

        SourceList* EngineAppendNew(SourceList* existing, const void* additional, std::int32_t& outIdx)
        {
            auto* state = reinterpret_cast<volatile std::uint32_t*>(g_base + g_match.mmStateRva);
            if (*state != 2u) {
                e_MmInit(reinterpret_cast<void*>(g_base + g_match.mmObjRva), const_cast<std::uint32_t*>(state));
            }
            void* mem = e_MmAlloc(reinterpret_cast<void*>(g_base + g_match.mmObjRva), 0x10, 0, 0);
            SourceList* obj = mem ? e_SlCtor(mem, existing, additional) : nullptr;
            AllocDesc desc{ g_base + g_match.allocVtableRva, g_base + g_match.tableDataRva };
            const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(g_base + g_match.tableCapRva);
            auto* countPtr = reinterpret_cast<std::uint32_t*>(g_base + g_match.tableCountRva);
            outIdx = e_SlAppendSlot(countPtr, &desc, cap, 8);
            if (outIdx >= 0) {
                SourceList** tbl = *reinterpret_cast<SourceList***>(g_base + g_match.tableDataRva);
                if (tbl) tbl[static_cast<std::uint32_t>(outIdx)] = obj;
            }
            return obj;
        }

        SourceListIndexCore& Core()
        {
            static auto* inst = new SourceListIndexCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        SourceList* Hook_InternAppend(SourceList* existing, const void* additional)
        {
            return Core().InternAppend(existing, additional);
        }
    }  // namespace

    std::uint64_t SourceListIndexCore::HashList(const void* const* p, std::uint32_t n, const void* last) noexcept
    {
        std::uint64_t h = 14695981039346656037ull ^ (n + (last ? 1u : 0u));
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint64_t v = reinterpret_cast<std::uintptr_t>(p[i]);
            h = (h ^ (v >> 3)) * 1099511628211ull;
        }
        if (last) {
            const std::uint64_t v = reinterpret_cast<std::uintptr_t>(last);
            h = (h ^ (v >> 3)) * 1099511628211ull;
        }
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        return h ^ (h >> 33);
    }

    void SourceListIndexCore::EmitLog(const char* fmt, ...) const noexcept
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

    void SourceListIndexCore::Configure(const Bindings& b, const Config& cfg)
    {
        m_b = b;
        m_cfg = cfg;
        if (m_cfg.compareFirst < 0) m_cfg.compareFirst = 0;
        if (m_cfg.sampleEvery < 0) m_cfg.sampleEvery = 0;
        if (m_cfg.sampleEvery > 0) {
            const auto s = static_cast<std::uint64_t>(m_cfg.sampleEvery);
            m_samplePow2 = (s & (s - 1ull)) == 0ull;
            m_sampleMask = s - 1ull;
        } else {
            m_samplePow2 = false;
            m_sampleMask = 0;
        }
        m_index.reserve(65536);
    }

    bool SourceListIndexCore::ShouldSample(std::uint64_t n) const noexcept
    {
        if (n < static_cast<std::uint64_t>(m_cfg.compareFirst)) return true;
        if (m_cfg.sampleEvery <= 0) return false;
        return m_samplePow2 ? ((n & m_sampleMask) == 0ull)
                            : ((n % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0ull);
    }

    bool SourceListIndexCore::SyncLocked()
    {
        const std::uint32_t cur = *m_b.tableCountPtr;
        if (cur < m_indexedCount) {
            EmitLog("[SourceListFastMiss] table shrank (%u < %u); disabling", cur, m_indexedCount);
            m_active.store(false, std::memory_order_release);
            return false;
        }
        if (cur == m_indexedCount) return true;
        SourceList** tbl = *m_b.tableDataPtr;
        if (!tbl) return false;
        for (std::uint32_t i = m_indexedCount; i < cur; ++i) {
            SourceList* s = tbl[i];
            if (!s || (!s->data && s->count > 0)) continue;
            ListKey k{ s->data, s->count, nullptr, HashList(s->data, s->count, nullptr) };
            m_index.emplace(k, s);
            ++m_stats.externalSync;
        }
        m_indexedCount = cur;
        return true;
    }

    SourceList* SourceListIndexCore::LinearScanReadOnly(const SourceList* existing, const void* additional) const noexcept
    {
        const std::uint32_t cur = *m_b.tableCountPtr;
        SourceList** tbl = *m_b.tableDataPtr;
        if (!tbl) return nullptr;
        const std::uint32_t oldN = existing->count;
        const void* const* oldData = existing->data;
        for (std::uint32_t i = 0; i < cur; ++i) {
            SourceList* cand = tbl[i];
            if (!cand || cand->count != oldN + 1) continue;
            bool match = true;
            for (std::uint32_t j = 0; j < oldN; ++j) {
                if (cand->data[j] != oldData[j]) {
                    match = false;
                    break;
                }
            }
            if (match && cand->data[oldN] == additional) return cand;
        }
        return nullptr;
    }

    SourceList* SourceListIndexCore::InternAppend(SourceList* existing, const void* additional)
    {
        if (!m_active.load(std::memory_order_acquire) || t_inHook || !existing || !additional ||
            !m_b.tableDataPtr || !m_b.tableCountPtr || !m_b.appendNew) {
            return m_b.origInternAppend(existing, additional);
        }
        if (existing->count > 0 && !existing->data) {
            return m_b.origInternAppend(existing, additional);
        }

        for (std::uint32_t i = 0; i < existing->count; ++i) {
            if (existing->data[i] == additional) {
                AcquireSRWLockExclusive(&m_lock);
                ++m_stats.calls;
                ++m_stats.alreadyPresent;
                ReleaseSRWLockExclusive(&m_lock);
                return existing;
            }
        }

        AcquireSRWLockExclusive(&m_lock);
        if (!m_active.load(std::memory_order_relaxed)) {
            ReleaseSRWLockExclusive(&m_lock);
            return m_b.origInternAppend(existing, additional);
        }
        ++m_stats.calls;
        if (!SyncLocked()) {
            ++m_stats.fallback;
            ReleaseSRWLockExclusive(&m_lock);
            return m_b.origInternAppend(existing, additional);
        }

        const ListKey q{ existing->data, existing->count, additional, HashList(existing->data, existing->count, additional) };
        const auto it = m_index.find(q);
        const bool isHit = (it != m_index.end());
        const std::uint64_t n = m_stats.hits + m_stats.fastMisses;

        if (ShouldSample(n)) {
            ++m_stats.checks;
            SourceList* oracle = LinearScanReadOnly(existing, additional);
            SourceList* expected = isHit ? it->second : nullptr;
            if (oracle != expected) {
                ++m_stats.mismatches;
                m_active.store(false, std::memory_order_release);
                EmitLog("[SourceListFastMiss] MISMATCH on %s (tableCount=%u, oracle=%p, index=%p); disabling",
                        isHit ? "hit" : "miss", *m_b.tableCountPtr,
                        static_cast<void*>(oracle), static_cast<void*>(expected));
                ReleaseSRWLockExclusive(&m_lock);
                return m_b.origInternAppend(existing, additional);
            }
        }

        if (isHit) {
            SourceList* res = it->second;
            ++m_stats.hits;
            ReleaseSRWLockExclusive(&m_lock);
            return res;
        }

        const std::uint32_t prevCount = *m_b.tableCountPtr;
        std::int32_t idx = -1;
        t_inHook = true;
        SourceList* obj = m_b.appendNew(existing, additional, idx);
        t_inHook = false;

        if (obj && idx >= 0 && *m_b.tableCountPtr == prevCount + 1 &&
            static_cast<std::uint32_t>(idx) == prevCount &&
            obj->data && obj->count == existing->count + 1) {
            ListKey k{ obj->data, obj->count, nullptr, HashList(obj->data, obj->count, nullptr) };
            m_index.emplace(k, obj);
            m_indexedCount = prevCount + 1;
        } else {
            EmitLog("[SourceListFastMiss] unexpected append result (obj=%p idx=%d prev=%u cur=%u); disabling",
                    static_cast<void*>(obj), idx, prevCount, *m_b.tableCountPtr);
            m_active.store(false, std::memory_order_release);
        }
        ++m_stats.fastMisses;
        ReleaseSRWLockExclusive(&m_lock);
        return obj;
    }

    void SourceListIndexCore::Teardown()
    {
        AcquireSRWLockExclusive(&m_lock);
        m_active.store(false, std::memory_order_release);
        if (m_b.tableCountPtr) {
            m_stats.tableCount = *m_b.tableCountPtr;
        }
        m_index.clear();
        m_index.rehash(0);
        ReleaseSRWLockExclusive(&m_lock);
    }

    StatsSnapshot SourceListIndexCore::GetStats() const
    {
        AcquireSRWLockShared(&m_lock);
        StatsSnapshot out = m_stats;
        if (m_b.tableCountPtr) {
            out.tableCount = *m_b.tableCountPtr;
        }
        ReleaseSRWLockShared(&m_lock);
        out.active = m_active.load(std::memory_order_acquire);
        return out;
    }

    SourceListMatch FindAndVerifySourceList(const match::PeImageView& img)
    {
        SourceListMatch res;
        if (!img.text.data || img.pdata.empty()) {
            res.error = "missing PE sections";
            return res;
        }

        std::vector<SourceListMatch> candidates;
        std::size_t pos = 0;
        while (pos + sizeof(kInternAppendBody) <= img.text.size) {
            const std::size_t off = match::FindBytes(
                img.text.data, img.text.size, pos, img.text.size,
                kInternAppendBody, sizeof(kInternAppendBody));
            if (off == match::kNotFound) break;

            const std::uintptr_t hitRva = img.text.rva + off;
            const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, hitRva);
            if (rng && rng->beginRva < hitRva && (hitRva - rng->beginRva) <= 8) {
                const std::uintptr_t fnRva = rng->beginRva;
                const std::size_t fnLen = static_cast<std::size_t>(rng->endRva - rng->beginRva);
                if (fnLen >= 0x160 && fnLen <= 0x1C0) {
                    const std::uint8_t* fn = img.text.data + (fnRva - img.text.rva);
                    const auto calls =
                        match::CollectDirectCalls(fn, fnRva, fnLen, img.text.rva, img.text.size, &img.pdata);
                    // Expect exactly 4 direct E8 calls: [0] MmInit, [1] MmAlloc, [2] SlCtor, [3] SlAppendSlot
                    if (calls.size() == 4) {
                        static constexpr std::uint8_t kMmCmp[] = { 0x83, 0x3D };
                        static constexpr std::uint8_t kLeaRcx[] = { 0x48, 0x8D, 0x0D };
                        static constexpr std::uint8_t kLeaRax[] = { 0x48, 0x8D, 0x05 };
                        static constexpr std::uint8_t kMovR8d[] = { 0x44, 0x8B, 0x05 };

                        const std::size_t cmpPos =
                            match::FindBytes(fn, fnLen, 0xB0, calls[0].offset, kMmCmp, sizeof(kMmCmp));
                        const std::size_t objPos =
                            (cmpPos != match::kNotFound)
                                ? match::FindBytes(fn, fnLen, cmpPos + 7, calls[0].offset, kLeaRcx, sizeof(kLeaRcx))
                                : match::kNotFound;
                        const std::size_t vtblPos =
                            match::FindBytes(fn, fnLen, calls[2].offset + 5, calls[3].offset, kLeaRax, sizeof(kLeaRax));
                        const std::size_t dataPos =
                            (vtblPos != match::kNotFound)
                                ? match::FindBytes(fn, fnLen, vtblPos + 7, calls[3].offset, kLeaRax, sizeof(kLeaRax))
                                : match::kNotFound;
                        const std::size_t capPos =
                            (dataPos != match::kNotFound)
                                ? match::FindBytes(fn, fnLen, dataPos + 7, calls[3].offset, kMovR8d, sizeof(kMovR8d))
                                : match::kNotFound;
                        const std::size_t cntPos =
                            (capPos != match::kNotFound)
                                ? match::FindBytes(fn, fnLen, capPos + 7, calls[3].offset, kLeaRcx, sizeof(kLeaRcx))
                                : match::kNotFound;

                        if (cmpPos != match::kNotFound && fn[cmpPos + 6] == 0x02 &&
                            objPos != match::kNotFound && vtblPos != match::kNotFound &&
                            dataPos != match::kNotFound && capPos != match::kNotFound &&
                            cntPos != match::kNotFound) {
                            const std::uintptr_t tableDataRva = match::DecodeRel32(fnRva + dataPos + 7, fn + dataPos + 3);
                            const std::uintptr_t tableCapRva = match::DecodeRel32(fnRva + capPos + 7, fn + capPos + 3);
                            const std::uintptr_t tableCountRva = match::DecodeRel32(fnRva + cntPos + 7, fn + cntPos + 3);

                            // Structural invariant: global BSTArray layout { data (+0), cap (+8), count (+16) }
                            if (tableCapRva == tableDataRva + 8 && tableCountRva == tableDataRva + 16) {
                                SourceListMatch m;
                                m.found = true;
                                m.internAppendRva = fnRva;
                                m.mmInitRva = calls[0].targetRva;
                                m.mmAllocRva = calls[1].targetRva;
                                m.ctorRva = calls[2].targetRva;
                                m.appendSlotRva = calls[3].targetRva;
                                m.mmStateRva = match::DecodeRel32(fnRva + cmpPos + 7, fn + cmpPos + 2);
                                m.mmObjRva = match::DecodeRel32(fnRva + objPos + 7, fn + objPos + 3);
                                m.allocVtableRva = match::DecodeRel32(fnRva + vtblPos + 7, fn + vtblPos + 3);
                                m.tableDataRva = tableDataRva;
                                m.tableCapRva = tableCapRva;
                                m.tableCountRva = tableCountRva;
                                candidates.push_back(std::move(m));
                            }
                        }
                    }
                }
            }
            pos = off + 1;
        }

        if (candidates.empty()) {
            res.error = "SourceList::InternAppend not found";
            return res;
        }
        if (candidates.size() > 1) {
            res.error = "multiple SourceList::InternAppend candidates (" + std::to_string(candidates.size()) + ")";
            return res;
        }
        return candidates.front();
    }

    void Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[SourceListFastMiss] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        const SourceListMatch m = FindAndVerifySourceList(img);
        if (!m.found) {
            Log("[SourceListFastMiss] [warn] structural verification failed (%s): disabled cleanly", m.error.c_str());
            return;
        }

        g_base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        g_match = m;
        e_MmInit = reinterpret_cast<MmInitFn>(g_base + m.mmInitRva);
        e_MmAlloc = reinterpret_cast<MmAllocFn>(g_base + m.mmAllocRva);
        e_SlCtor = reinterpret_cast<SlCtorFn>(g_base + m.ctorRva);
        e_SlAppendSlot = reinterpret_cast<SlAppendSlotFn>(g_base + m.appendSlotRva);

        SourceListIndexCore::Bindings bindings{};
        bindings.tableDataPtr = reinterpret_cast<SourceList***>(g_base + m.tableDataRva);
        bindings.tableCountPtr = reinterpret_cast<std::uint32_t*>(g_base + m.tableCountRva);
        bindings.appendNew = EngineAppendNew;
        bindings.logFn = [](const char* msg) { Log("%s", msg); };

        Core().Configure(bindings, cfg);
        if (!hook::InstallPrologueDetour(
                "SourceList::InternAppend", g_base + m.internAppendRva,
                &Hook_InternAppend, Core().MutableBindings().origInternAppend)) {
            return;
        }

        Core().SetActive(true);
        g_installed.store(true, std::memory_order_release);
        Log("[SourceListFastMiss] installed: InternAppend +0x%llX (ctor +0x%llX, append +0x%llX, table +0x%llX)",
            static_cast<unsigned long long>(m.internAppendRva),
            static_cast<unsigned long long>(m.ctorRva),
            static_cast<unsigned long long>(m.appendSlotRva),
            static_cast<unsigned long long>(m.tableDataRva));
    }

    void OnDataLoaded()
    {
        if (g_installed.load(std::memory_order_acquire)) {
            Core().Teardown();
        }
    }

    void LogSummary(const char* when)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const StatsSnapshot s = Core().GetStats();
        Log("[SourceListFastMiss] SUMMARY at %s: %s, calls %llu (alreadyPresent %llu, hits %llu, fastMisses %llu, fb %llu, extSync %llu), tableCount %u, checks %llu, MISMATCHES %llu",
            when, s.active ? "on" : "OFF",
            static_cast<unsigned long long>(s.calls),
            static_cast<unsigned long long>(s.alreadyPresent),
            static_cast<unsigned long long>(s.hits),
            static_cast<unsigned long long>(s.fastMisses),
            static_cast<unsigned long long>(s.fallback),
            static_cast<unsigned long long>(s.externalSync),
            s.tableCount,
            static_cast<unsigned long long>(s.checks),
            static_cast<unsigned long long>(s.mismatches));
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::sourcelist
