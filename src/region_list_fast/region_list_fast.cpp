#include "region_list_fast.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace plo::regionlist
{
    namespace
    {
        // Exact leaf body of TESRegionList::LookupByID on AE 1.6.1170 / 1.7.104 (42 bytes):
        //   xor r8d, r8d; lea rax, [rcx+8]; test rcx, rcx; cmovz rax, r8;
        //   test rax, rax; jz +0x17; loop: mov rcx, [rax]; test rcx, rcx; jz +5;
        //   cmp [rcx+14h], edx; jz +6; mov rax, [rax+8]; jmp loop; mov rax, rcx; ret
        constexpr std::uint8_t kAeLookupBody[] = {
            0x45, 0x33, 0xC0,
            0x48, 0x8D, 0x41, 0x08,
            0x48, 0x85, 0xC9,
            0x49, 0x0F, 0x44, 0xC0,
            0x48, 0x85, 0xC0,
            0x74, 0x17,
            0x48, 0x8B, 0x08,
            0x48, 0x85, 0xC9,
            0x74, 0x05,
            0x39, 0x51, 0x14,
            0x74, 0x06,
            0x48, 0x8B, 0x40, 0x08,
            0xEB, 0xE8,
            0x48, 0x8B, 0xC1,
            0xC3,
        };

        // Exact leaf body of TESRegionList::LookupByID on SE 1.5.97 (39 bytes):
        //   test rcx, rcx; jz +0x20; lea rax, [rcx+8]; test rax, rax; jz +0x17; ...; xor eax, eax; ret
        constexpr std::uint8_t kSeLookupBody[] = {
            0x48, 0x85, 0xC9,
            0x74, 0x20,
            0x48, 0x8D, 0x41, 0x08,
            0x48, 0x85, 0xC0,
            0x74, 0x17,
            0x48, 0x8B, 0x08,
            0x48, 0x85, 0xC9,
            0x74, 0x05,
            0x39, 0x51, 0x14,
            0x74, 0x06,
            0x48, 0x8B, 0x40, 0x08,
            0xEB, 0xE8,
            0x48, 0x8B, 0xC1,
            0xC3,
            0x33, 0xC0,
            0xC3,
        };

        struct SrwExclusiveGuard
        {
            SRWLOCK* lock;
            explicit SrwExclusiveGuard(SRWLOCK* l) noexcept : lock(l) { AcquireSRWLockExclusive(lock); }
            ~SrwExclusiveGuard() { ReleaseSRWLockExclusive(lock); }
            SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
            SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
        };

        struct SrwSharedGuard
        {
            SRWLOCK* lock;
            explicit SrwSharedGuard(SRWLOCK* l) noexcept : lock(l) { AcquireSRWLockShared(lock); }
            ~SrwSharedGuard() { ReleaseSRWLockShared(lock); }
            SrwSharedGuard(const SrwSharedGuard&) = delete;
            SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
        };

        RegionListCacheCore& Core()
        {
            static auto* inst = new RegionListCacheCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        void* Hook_RegionLookupById(void* regionList, std::uint32_t formID)
        {
            return Core().LookupById(regionList, formID);
        }
    }  // namespace

    void RegionListCacheCore::Configure(const Bindings& b, const Config& cfg)
    {
        SrwExclusiveGuard guard(&m_lock);
        m_b = b;
        m_cfg = cfg;
        m_listPtr = nullptr;
        m_headItem = nullptr;
        m_headNext = nullptr;
        m_prevTailNode = nullptr;
        m_tailNode = nullptr;
        m_map.clear();
        m_map.reserve(1024);
        m_calls = m_hits = m_misses = m_rebuilds = m_checks = m_mismatches = 0;
        m_active.store(false, std::memory_order_release);
    }

    void RegionListCacheCore::SetActive(bool active) noexcept
    {
        m_active.store(active, std::memory_order_release);
    }

    bool RegionListCacheCore::IsActive() const noexcept
    {
        return m_active.load(std::memory_order_acquire);
    }

    void RegionListCacheCore::EmitLog(const char* fmt, ...) const noexcept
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

    void* RegionListCacheCore::LookupById(void* regionList, std::uint32_t formID)
    {
        if (!m_active.load(std::memory_order_acquire) || !regionList) {
            return m_b.origLookup(regionList, formID);
        }

        auto* head = reinterpret_cast<SimpleListNode*>(
            static_cast<std::uint8_t*>(regionList) + m_b.listOffset);

        SrwExclusiveGuard guard(&m_lock);
        if (!m_active.load(std::memory_order_relaxed)) {
            return m_b.origLookup(regionList, formID);
        }

        if (regionList != m_listPtr ||
            head->item != m_headItem ||
            head->next != m_headNext ||
            (m_prevTailNode && m_prevTailNode->next != m_tailNode) ||
            (m_tailNode && m_tailNode->next != nullptr)) {
            m_map.clear();
            m_listPtr = regionList;
            m_headItem = head->item;
            m_headNext = head->next;
            m_prevTailNode = nullptr;
            m_tailNode = nullptr;
            SimpleListNode* prev = nullptr;
            SimpleListNode* tail = head;
            for (SimpleListNode* n = head; n; n = n->next) {
                prev = (n == head) ? nullptr : tail;
                tail = n;
                if (n->item) {
                    const std::uint32_t fid = *reinterpret_cast<const std::uint32_t*>(
                        static_cast<const std::uint8_t*>(n->item) + m_b.formIdOffset);
                    m_map.try_emplace(fid, n->item);
                }
            }
            m_prevTailNode = prev;
            m_tailNode = tail;
            ++m_rebuilds;
        }

        void* ans = nullptr;
        const auto it = m_map.find(formID);
        if (it != m_map.end()) {
            ans = it->second;
            ++m_hits;
        } else {
            ++m_misses;
        }

        const std::uint64_t callIdx = ++m_calls;
        const bool doCheck =
            (m_cfg.compareFirst > 0 && callIdx <= static_cast<std::uint64_t>(m_cfg.compareFirst)) ||
            (m_cfg.sampleEvery > 0 && (callIdx % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0);
        if (doCheck) {
            void* truth = m_b.origLookup(regionList, formID);
            ++m_checks;
            if (truth != ans) {
                ++m_mismatches;
                if (m_active.exchange(false, std::memory_order_acq_rel)) {
                    EmitLog("[RegionListFastLookup] MISMATCH formID=0x%08X fast=%p truth=%p; disabling",
                            formID, ans, truth);
                }
                ans = truth;
            }
        }
        return ans;
    }

    void RegionListCacheCore::Teardown()
    {
        m_active.store(false, std::memory_order_release);
        SrwExclusiveGuard guard(&m_lock);
        std::unordered_map<std::uint32_t, void*>().swap(m_map);
        m_listPtr = nullptr;
        m_headItem = nullptr;
        m_headNext = nullptr;
        m_prevTailNode = nullptr;
        m_tailNode = nullptr;
    }

    Stats RegionListCacheCore::GetStats() const noexcept
    {
        auto* self = const_cast<RegionListCacheCore*>(this);
        SrwSharedGuard guard(&self->m_lock);
        return { m_calls, m_hits, m_misses, m_rebuilds, m_checks, m_mismatches };
    }

    MatchResult FindAndVerifyRegionListLookup(const match::PeImageView& img)
    {
        MatchResult out{};
        if (!img.text.data || img.text.size < 64 || img.pdata.empty()) return out;

        std::uintptr_t lookupRva = 0;
        int bodyMatches = 0;

        auto scanBody = [&](const std::uint8_t* sig, std::size_t sigLen) {
            std::size_t pos = 0;
            while (pos + sigLen <= img.text.size) {
                const std::size_t off = match::FindBytes(img.text.data, img.text.size, pos, img.text.size, sig, sigLen);
                if (off == match::kNotFound) break;
                lookupRva = img.text.rva + off;
                ++bodyMatches;
                pos = off + 1;
            }
        };
        scanBody(kAeLookupBody, sizeof(kAeLookupBody));
        scanBody(kSeLookupBody, sizeof(kSeLookupBody));

        if (bodyMatches != 1 || lookupRva == 0) return out;

        // Locate the single E8 direct call site in .text inside a valid .pdata function.
        std::uintptr_t callSiteRva = 0;
        int callerCount = 0;
        for (std::size_t i = 0; i + 5 <= img.text.size; ++i) {
            if (img.text.data[i] != 0xE8) continue;
            const std::uintptr_t siteRva = img.text.rva + i;
            if (match::DecodeRel32(siteRva + 5, img.text.data + i + 1) != lookupRva) continue;
            if (!pe::FindRuntimeFunction(img.pdata, siteRva)) continue;
            callSiteRva = siteRva;
            ++callerCount;
        }
        if (callerCount != 1 || callSiteRva == 0) return out;

        out.found = true;
        out.lookupRva = lookupRva;
        out.callSiteRva = callSiteRva;
        out.listOffset = 0x08;
        out.formIdOffset = 0x14;
        return out;
    }

    bool Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[RegionListFastLookup] disabled in INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        const MatchResult m = FindAndVerifyRegionListLookup(img);
        if (!m.found) {
            Log("[RegionListFastLookup] [warn] signature verification failed; skipping");
            return false;
        }

        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(img.imageBase);

        RegionListCacheCore::Bindings b{};
        b.origLookup = reinterpret_cast<RegionListCacheCore::LookupFn>(base + m.lookupRva);
        b.listOffset = m.listOffset;
        b.formIdOffset = m.formIdOffset;
        b.logFn = [](const char* msg) { Log("%s", msg); };
        Core().Configure(b, cfg);

        if (!hook::PatchDirectCallSite(
                "TESRegionList::LookupByID",
                base + m.callSiteRva,
                base + m.lookupRva,
                &Hook_RegionLookupById)) {
            Log("[RegionListFastLookup] [warn] call site patch failed; skipping");
            return false;
        }

        Core().SetActive(true);
        g_installed.store(true, std::memory_order_release);
        Log("[RegionListFastLookup] installed callSite=+0x%llX -> lookup=+0x%llX (CompareFirst=%d SampleEvery=%d)",
            static_cast<unsigned long long>(m.callSiteRva),
            static_cast<unsigned long long>(m.lookupRva),
            cfg.compareFirst, cfg.sampleEvery);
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
        Log("[RegionListFastLookup] [%s] calls=%llu hits=%llu misses=%llu rebuilds=%llu checks=%llu mismatches=%llu active=%d",
            phase ? phase : "summary",
            static_cast<unsigned long long>(st.calls),
            static_cast<unsigned long long>(st.hits),
            static_cast<unsigned long long>(st.misses),
            static_cast<unsigned long long>(st.rebuilds),
            static_cast<unsigned long long>(st.checks),
            static_cast<unsigned long long>(st.mismatches),
            Core().IsActive() ? 1 : 0);
    }
}  // namespace plo::regionlist
