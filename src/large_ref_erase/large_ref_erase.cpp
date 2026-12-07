#include "large_ref_erase.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace plo::largeref
{
    namespace
    {
        // HashU32 prefix identical across SE 1.5.97, AE 1.6.1170, and AE 1.7.104:
        // mov [rsp+8], rbx; movzx eax, dl; lea rbx, [rip+crc32Table]
        constexpr std::uint8_t kHashU32Prefix[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08,
            0x0F, 0xB6, 0xC2,
            0x48, 0x8D, 0x1D,
        };

        // Shared SEH frame header inside LargeRefData::Clear/Dtor across SE and AE.
        constexpr std::uint8_t kClearFrameSig[] = {
            0x48, 0x83, 0xEC, 0x30,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
        };

        struct ScopedCsLock
        {
            CRITICAL_SECTION* cs;
            explicit ScopedCsLock(CRITICAL_SECTION* c) noexcept : cs(c) { EnterCriticalSection(cs); }
            ~ScopedCsLock() noexcept { LeaveCriticalSection(cs); }
            ScopedCsLock(const ScopedCsLock&) = delete;
            ScopedCsLock& operator=(const ScopedCsLock&) = delete;
        };

        LargeRefIndexCore& Core()
        {
            static auto* inst = new LargeRefIndexCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        void Hook_Clear(void* self) { Core().Clear(self); }
        void Hook_LoadRnam(void* self, void* file) { Core().LoadRnam(self, file); }
        void Hook_Append(void* self, std::uint32_t refID, std::uint32_t a3, std::uint32_t cellKey)
        {
            Core().Append(self, refID, a3, cellKey);
        }
        void Hook_Remove(void* self, std::uint32_t refID) { Core().RemoveFormID(self, refID); }
    }  // namespace

    void LargeRefIndexCore::EmitLog(const char* fmt, ...) const noexcept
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

    void LargeRefIndexCore::Configure(const Bindings& b, const Config& cfg)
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
    }

    bool LargeRefIndexCore::ShouldSample(std::uint64_t n) const noexcept
    {
        if (n <= static_cast<std::uint64_t>(m_cfg.compareFirst)) return true;
        if (m_cfg.sampleEvery <= 0) return false;
        return m_samplePow2 ? ((n & m_sampleMask) == 0ull)
                            : ((n % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0ull);
    }

    std::uint32_t* LargeRefIndexCore::FindCellArray(const LargeRefMap* m, std::uint32_t cellKey) const noexcept
    {
        if (!m || !m->entries || m->capacity == 0 || !m_b.hashU32) return nullptr;
        std::uint32_t hash = 0;
        m_b.hashU32(&hash, cellKey);
        const std::uint32_t mask = m->capacity - 1u;
        LargeRefBucket* b = &m->entries[hash & mask];
        if (!b->next) return nullptr;
        LargeRefBucket* sentinel = m->sentinel;
        while (true) {
            if (b->key == cellKey) return b->arr;
            b = b->next;
            if (!b || b == sentinel) return nullptr;
        }
    }

    std::uint32_t LargeRefIndexCore::EraseFromArrayExact(std::uint32_t* arr, std::uint32_t refID) noexcept
    {
        if (!arr) return 0u;
        std::uint32_t count = arr[0];
        if (count == 0u) return 0u;
        std::uint32_t cleared = 0u;
        std::uint32_t eax = 0u;
        std::uint32_t r9d = 1u;
        while (eax < count) {
            if (arr[r9d] == refID) {
                arr[r9d] = arr[count];
                arr[count] = 0u;
                --count;
                --eax;
                --r9d;
                ++cleared;
            }
            ++eax;
            ++r9d;
        }
        return cleared;
    }

    void LargeRefIndexCore::PushUniqueKey(std::vector<std::uint32_t>& v, std::uint32_t key)
    {
        for (std::uint32_t k : v) {
            if (k == key) return;
        }
        v.push_back(key);
    }

    void LargeRefIndexCore::IndexOneMap(
        const LargeRefMap* m, std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& out)
    {
        if (!m || !m->entries || m->capacity == 0u) return;
        const std::uint32_t cap = m->capacity;
        for (std::uint32_t i = 0; i < cap; ++i) {
            const LargeRefBucket& b = m->entries[i];
            if (!b.next || !b.arr) continue;
            const std::uint32_t cnt = b.arr[0];
            for (std::uint32_t j = 1; j <= cnt; ++j) {
                const std::uint32_t fid = b.arr[j];
                if (fid != 0u) {
                    PushUniqueKey(out[fid], b.key);
                }
            }
        }
    }

    bool LargeRefIndexCore::VerifyAbsentInMap(const LargeRefMap* m, std::uint32_t refID) noexcept
    {
        if (!m || !m->entries || m->capacity == 0u) return true;
        const std::uint32_t cap = m->capacity;
        for (std::uint32_t i = 0; i < cap; ++i) {
            const LargeRefBucket& b = m->entries[i];
            if (!b.next || !b.arr) continue;
            const std::uint32_t cnt = b.arr[0];
            for (std::uint32_t j = 1; j <= cnt; ++j) {
                if (b.arr[j] == refID) return false;
            }
        }
        return true;
    }

    void LargeRefIndexCore::Clear(void* self)
    {
        if (!m_active.load(std::memory_order_acquire) || !self) {
            m_b.origClear(self);
            return;
        }
        // Recursive CRITICAL_SECTION serializes engine mutation + index invalidation against RemoveFormID
        // while allowing reentrant LoadRNAM -> Clear/Append calls on the same thread.
        ScopedCsLock guard(&m_lock);
        if (m_indexes.erase(self) > 0) ++m_stats.clearInvalidations;
        m_b.origClear(self);
    }

    void LargeRefIndexCore::LoadRnam(void* self, void* file)
    {
        if (!m_active.load(std::memory_order_acquire) || !self) {
            m_b.origLoadRnam(self, file);
            return;
        }
        ScopedCsLock guard(&m_lock);
        m_b.origLoadRnam(self, file);
        if (m_indexes.erase(self) > 0) ++m_stats.rnamInvalidations;
    }

    void LargeRefIndexCore::Append(void* self, std::uint32_t refID, std::uint32_t a3, std::uint32_t cellKey)
    {
        if (!m_active.load(std::memory_order_acquire) || !self) {
            m_b.origAppend(self, refID, a3, cellKey);
            return;
        }
        ScopedCsLock guard(&m_lock);
        m_b.origAppend(self, refID, a3, cellKey);
        if (refID != 0u && m_active.load(std::memory_order_relaxed)) {
            auto it = m_indexes.find(self);
            if (it != m_indexes.end()) {
                PushUniqueKey(it->second.map08[refID], cellKey);
                ++m_stats.appendUpdates;
            }
        }
    }

    void LargeRefIndexCore::RemoveFormID(void* self, std::uint32_t refID)
    {
        if (!m_active.load(std::memory_order_acquire) || !self || refID == 0u) {
            m_b.origRemove(self, refID);
            return;
        }

        ScopedCsLock guard(&m_lock);
        if (!m_active.load(std::memory_order_relaxed)) {
            m_b.origRemove(self, refID);
            return;
        }

        auto itWorld = m_indexes.find(self);
        if (itWorld == m_indexes.end()) {
            WorldIndex widx;
            IndexOneMap(Map68(self), widx.map68);
            IndexOneMap(Map08(self), widx.map08);
            ++m_stats.builds;
            itWorld = m_indexes.emplace(self, std::move(widx)).first;
        }

        auto& widx = itWorld->second;
        auto eraseIn = [&](LargeRefMap* m, std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& inv) {
            auto it = inv.find(refID);
            if (it == inv.end()) return;
            for (std::uint32_t cellKey : it->second) {
                ++m_stats.cellsTouched;
                if (std::uint32_t* arr = FindCellArray(m, cellKey)) {
                    m_stats.slotsCleared += EraseFromArrayExact(arr, refID);
                }
            }
            inv.erase(it);
        };

        eraseIn(Map68(self), widx.map68);
        eraseIn(Map08(self), widx.map08);
        ++m_stats.removeCalls;
        ++m_stats.fastErases;

        if (ShouldSample(m_stats.removeCalls)) {
            const bool ok68 = VerifyAbsentInMap(Map68(self), refID);
            const bool ok08 = VerifyAbsentInMap(Map08(self), refID);
            ++m_stats.checks;
            if (!ok68 || !ok08) {
                ++m_stats.mismatches;
                m_active.store(false, std::memory_order_release);
                EmitLog("[LargeRefErase] MISMATCH self=%p refID=%08X (ok68=%d ok08=%d); healing & disabling",
                        self, refID, ok68 ? 1 : 0, ok08 ? 1 : 0);
                m_b.origRemove(self, refID);
                return;
            }
        }
    }

    void LargeRefIndexCore::Teardown()
    {
        ScopedCsLock guard(&m_lock);
        m_active.store(false, std::memory_order_release);
        m_indexes.clear();
        m_indexes.rehash(0);
    }

    StatsSnapshot LargeRefIndexCore::GetStats() const
    {
        ScopedCsLock guard(&m_lock);
        StatsSnapshot out = m_stats;
        out.active = m_active.load(std::memory_order_acquire);
        return out;
    }

    LargeRefMatch FindAndVerifyLargeRef(const match::PeImageView& img)
    {
        LargeRefMatch res;
        if (!img.text.data || img.pdata.empty()) {
            res.error = "missing PE sections";
            return res;
        }

        // Scan .pdata functions for LargeRefData::RemoveFormID:
        // - size 0x50..0xA0
        // - prologue: mov [rsp+imm8], rbx; mov [rsp+imm8], rsi; push rdi; sub rsp, 20h
        // - sets TLS alloc tag 0x6B (B9 68 07 00 00 ... 6B 00 00 00)
        // - makes exactly 2 direct E8 calls to the SAME target (RemoveFromMap on map68 and map08)
        // - preceded by LargeRefAppend (idx-1) whose first E8 call is HashU32, and LargeRefLoadRnam (idx-2).
        std::vector<LargeRefMatch> candidates;
        static constexpr std::uint8_t kTlsOff[] = { 0xB9, 0x68, 0x07, 0x00, 0x00 };
        static constexpr std::uint8_t kTag6B[] = { 0x6B, 0x00, 0x00, 0x00 };
        static constexpr std::uint8_t kRnamPro[] = { 0x48, 0x89, 0x54, 0x24, 0x10 };

        for (std::size_t idx = 2; idx < img.pdata.size(); ++idx) {
            const auto& remRng = img.pdata[idx];
            const std::size_t remLen = static_cast<std::size_t>(remRng.endRva - remRng.beginRva);
            if (remLen < 0x50 || remLen > 0xA0) continue;
            if (!match::InRange(remRng.beginRva, img.text.rva, img.text.size)) continue;

            const std::uint8_t* fn = img.text.data + (remRng.beginRva - img.text.rva);
            // 48 89 5C 24 ??  48 89 74 24 ??  57  48 83 EC 20
            if (fn[0] != 0x48 || fn[1] != 0x89 || fn[2] != 0x5C || fn[3] != 0x24 ||
                fn[5] != 0x48 || fn[6] != 0x89 || fn[7] != 0x74 || fn[8] != 0x24 ||
                fn[10] != 0x57 || fn[11] != 0x48 || fn[12] != 0x83 || fn[13] != 0xEC || fn[14] != 0x20) {
                continue;
            }
            if (match::FindBytes(fn, remLen, 0x15, 0x40, kTlsOff, sizeof(kTlsOff)) == match::kNotFound) continue;
            if (match::FindBytes(fn, remLen, 0x20, 0x50, kTag6B, sizeof(kTag6B)) == match::kNotFound) continue;

            const auto remCalls =
                match::CollectDirectCalls(fn, remRng.beginRva, remLen, img.text.rva, img.text.size, &img.pdata);
            if (remCalls.size() != 2 || remCalls[0].targetRva != remCalls[1].targetRva) continue;

            // Verify LargeRefAppend at idx - 1
            const auto& appRng = img.pdata[idx - 1];
            const std::size_t appLen = static_cast<std::size_t>(appRng.endRva - appRng.beginRva);
            if (appLen < 0x1A0 || appLen > 0x3C0 || !match::InRange(appRng.beginRva, img.text.rva, img.text.size)) {
                continue;
            }
            const std::uint8_t* appFn = img.text.data + (appRng.beginRva - img.text.rva);
            const auto appCalls =
                match::CollectDirectCalls(appFn, appRng.beginRva, appLen, img.text.rva, img.text.size, &img.pdata);
            if (appCalls.empty()) continue;

            // Verify first call of LargeRefAppend is HashU32
            const std::uintptr_t hashRva = appCalls[0].targetRva;
            if (!match::InRange(hashRva, img.text.rva, img.text.size)) continue;
            const std::size_t hashOff = static_cast<std::size_t>(hashRva - img.text.rva);
            if (hashOff + sizeof(kHashU32Prefix) > img.text.size ||
                std::memcmp(img.text.data + hashOff, kHashU32Prefix, sizeof(kHashU32Prefix)) != 0) {
                continue;
            }

            // Verify LargeRefLoadRnam at idx - 2
            const auto& rnamRng = img.pdata[idx - 2];
            const std::size_t rnamLen = static_cast<std::size_t>(rnamRng.endRva - rnamRng.beginRva);
            if (rnamLen < 0x700 || rnamLen > 0xC00 || !match::InRange(rnamRng.beginRva, img.text.rva, img.text.size)) {
                continue;
            }
            const std::uint8_t* rnamFn = img.text.data + (rnamRng.beginRva - img.text.rva);
            if (std::memcmp(rnamFn, kRnamPro, sizeof(kRnamPro)) != 0) continue;

            // Locate LargeRefData::Clear at idx + 1 and prove it is called by ~LargeRefData at idx - 3.
            // This layout is uniform across SE 1.5.97, AE 1.6.1170, and AE 1.7.104.
            if (idx < 3 || idx + 1 >= img.pdata.size()) continue;
            const auto& dtorRng = img.pdata[idx - 3];
            const auto& clrRng = img.pdata[idx + 1];
            const std::size_t dtorLen = static_cast<std::size_t>(dtorRng.endRva - dtorRng.beginRva);
            const std::size_t clrLen = static_cast<std::size_t>(clrRng.endRva - clrRng.beginRva);
            if (dtorLen < 0x40 || dtorLen > 0x90 || clrLen < 0x100 || clrLen > 0x220 ||
                !match::InRange(dtorRng.beginRva, img.text.rva, img.text.size) ||
                !match::InRange(clrRng.beginRva, img.text.rva, img.text.size)) {
                continue;
            }
            const std::uint8_t* clrFn = img.text.data + (clrRng.beginRva - img.text.rva);
            if (match::FindBytes(clrFn, clrLen, 0, 24, kClearFrameSig, sizeof(kClearFrameSig)) == match::kNotFound ||
                match::MeasureSafePrologueLen(clrFn, clrLen) < 5) {
                continue;
            }
            const std::uint8_t* dtorFn = img.text.data + (dtorRng.beginRva - img.text.rva);
            const auto dtorCalls =
                match::CollectDirectCalls(dtorFn, dtorRng.beginRva, dtorLen, img.text.rva, img.text.size, &img.pdata);
            bool dtorCallsClear = false;
            for (const auto& dc : dtorCalls) {
                if (dc.targetRva == clrRng.beginRva) {
                    dtorCallsClear = true;
                    break;
                }
            }
            if (!dtorCallsClear) continue;
            const std::uintptr_t clearRva = clrRng.beginRva;

            LargeRefMatch m;
            m.found = true;
            m.clearRva = clearRva;
            m.loadRnamRva = rnamRng.beginRva;
            m.appendRva = appRng.beginRva;
            m.removeRva = remRng.beginRva;
            m.hashU32Rva = hashRva;
            candidates.push_back(std::move(m));
        }

        if (candidates.empty()) {
            res.error = "LargeRefData cluster not found";
            return res;
        }
        if (candidates.size() > 1) {
            res.error = "ambiguous LargeRefData cluster (" + std::to_string(candidates.size()) + " matches)";
            return res;
        }
        return candidates.front();
    }

    void Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[LargeRefErase] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        const LargeRefMatch m = FindAndVerifyLargeRef(img);
        if (!m.found) {
            Log("[LargeRefErase] [warn] structural verification failed (%s): disabled cleanly", m.error.c_str());
            return;
        }

        const auto base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        LargeRefIndexCore::Bindings b{};
        b.hashU32 = reinterpret_cast<HashU32Fn>(base + m.hashU32Rva);
        b.logFn = [](const char* msg) { Log("%s", msg); };

        // Configure BEFORE installing hooks so pass-through orig pointers are written directly in-place.
        Core().Configure(b, cfg);
        auto& live = Core().MutableBindings();
        const bool ok1 = hook::InstallPrologueDetour("LargeRefData::Clear", base + m.clearRva, &Hook_Clear, live.origClear);
        const bool ok2 = ok1 && hook::InstallPrologueDetour("LargeRefData::LoadRNAM", base + m.loadRnamRva, &Hook_LoadRnam, live.origLoadRnam);
        const bool ok3 = ok2 && hook::InstallPrologueDetour("LargeRefData::Append", base + m.appendRva, &Hook_Append, live.origAppend);
        const bool ok4 = ok3 && hook::InstallPrologueDetour("LargeRefData::RemoveFormID", base + m.removeRva, &Hook_Remove, live.origRemove);

        if (!ok4) {
            Log("[LargeRefErase] [warn] partial install (%d,%d,%d,%d): leaving OFF", ok1, ok2, ok3, ok4);
            return;
        }

        Core().SetActive(true);
        g_installed.store(true, std::memory_order_release);
        Log("[LargeRefErase] installed: Remove +0x%llX, Append +0x%llX, LoadRNAM +0x%llX, Clear +0x%llX, HashU32 +0x%llX",
            static_cast<unsigned long long>(m.removeRva),
            static_cast<unsigned long long>(m.appendRva),
            static_cast<unsigned long long>(m.loadRnamRva),
            static_cast<unsigned long long>(m.clearRva),
            static_cast<unsigned long long>(m.hashU32Rva));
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
        Log("[LargeRefErase] SUMMARY at %s: %s, calls %llu (fast %llu), cellsTouched %llu, slotsCleared %llu, builds %llu, appends %llu, rnamInv %llu, clearInv %llu, checks %llu, MISMATCHES %llu",
            when, s.active ? "on" : "OFF",
            static_cast<unsigned long long>(s.removeCalls),
            static_cast<unsigned long long>(s.fastErases),
            static_cast<unsigned long long>(s.cellsTouched),
            static_cast<unsigned long long>(s.slotsCleared),
            static_cast<unsigned long long>(s.builds),
            static_cast<unsigned long long>(s.appendUpdates),
            static_cast<unsigned long long>(s.rnamInvalidations),
            static_cast<unsigned long long>(s.clearInvalidations),
            static_cast<unsigned long long>(s.checks),
            static_cast<unsigned long long>(s.mismatches));
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::largeref
