#include "ini_setting_fast.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace plo::iniset
{
    namespace
    {
        // Verified identical 26-byte prefix across SE 1.5.97, AE 1.6.1170, and AE 1.7.104:
        // push rsi; sub rsp, 20h; mov rsi, rdx; test rdx, rdx; jz +68h;
        // lea rax, [rcx+118h]; test rax, rax; jz +5Ch
        constexpr std::uint8_t kIniGetSettingSig[] = {
            0x40, 0x56,
            0x48, 0x83, 0xEC, 0x20,
            0x48, 0x8B, 0xF2,
            0x48, 0x85, 0xD2,
            0x74, 0x68,
            0x48, 0x8D, 0x81, 0x18, 0x01, 0x00, 0x00,
            0x48, 0x85, 0xC0,
            0x74, 0x5C,
        };

        std::string LowerAscii(const char* s)
        {
            std::string out;
            if (!s) return out;
            const std::size_t n = std::strlen(s);
            out.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                unsigned char c = static_cast<unsigned char>(s[i]);
                if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
                out.push_back(static_cast<char>(c));
            }
            return out;
        }

        IniSettingCacheCore& Core()
        {
            static auto* inst = new IniSettingCacheCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        void* Hook_IniGetSetting(void* self, const char* name)
        {
            return Core().GetSetting(self, name);
        }
    }  // namespace

    void IniSettingCacheCore::Configure(GetSettingFn origFn, std::size_t listOffset, const Config& cfg, LogFn logFn)
    {
        m_orig = origFn;
        m_listOffset = listOffset;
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
        m_logFn = std::move(logFn);
    }

    bool IniSettingCacheCore::ShouldSample(std::uint64_t n) const noexcept
    {
        if (n <= static_cast<std::uint64_t>(m_cfg.compareFirst)) return true;
        if (m_cfg.sampleEvery <= 0) return false;
        return m_samplePow2 ? ((n & m_sampleMask) == 0ull)
                            : ((n % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0ull);
    }

    void IniSettingCacheCore::BuildCacheLocked(void* self, CollCache& c)
    {
        c.map.clear();
        auto** node = reinterpret_cast<void**>(static_cast<std::uint8_t*>(self) + m_listOffset);
        c.headItem = node[0];
        c.headNext = node[1];
        std::size_t guard = 0;
        while (node && (node[0] || node[1]) && guard < 100000u) {
            ++guard;
            void* item = node[0];
            if (item) {
                const char* sname =
                    *reinterpret_cast<const char* const*>(static_cast<const std::uint8_t*>(item) + 0x10);
                if (sname) {
                    c.map.try_emplace(LowerAscii(sname), item);
                }
            }
            node = reinterpret_cast<void**>(node[1]);
        }
    }

    void* IniSettingCacheCore::GetSetting(void* self, const char* name)
    {
        if (!m_active.load(std::memory_order_acquire) || !self || !name) {
            return m_orig(self, name);
        }

        const std::uint64_t callN = m_calls.fetch_add(1, std::memory_order_relaxed) + 1u;
        const std::string key = LowerAscii(name);
        auto** head = reinterpret_cast<void**>(static_cast<std::uint8_t*>(self) + m_listOffset);
        void* curItem = head[0];
        void* curNext = head[1];

        void* fast = nullptr;
        bool inMap = false;

        AcquireSRWLockShared(&m_lock);
        if (!m_active.load(std::memory_order_relaxed)) {
            ReleaseSRWLockShared(&m_lock);
            return m_orig(self, name);
        }
        auto it = m_caches.find(self);
        if (it != m_caches.end() && it->second.headItem == curItem && it->second.headNext == curNext) {
            auto mit = it->second.map.find(key);
            if (mit != it->second.map.end()) {
                fast = mit->second;
                inMap = true;
            }
            ReleaseSRWLockShared(&m_lock);
        } else {
            ReleaseSRWLockShared(&m_lock);
            AcquireSRWLockExclusive(&m_lock);
            if (!m_active.load(std::memory_order_relaxed)) {
                ReleaseSRWLockExclusive(&m_lock);
                return m_orig(self, name);
            }
            CollCache& c = m_caches[self];
            if (c.headItem != curItem || c.headNext != curNext || c.map.empty()) {
                BuildCacheLocked(self, c);
            }
            auto mit = c.map.find(key);
            if (mit != c.map.end()) {
                fast = mit->second;
                inMap = true;
            }
            ReleaseSRWLockExclusive(&m_lock);
        }

        if (inMap) {
            m_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
            fast = m_orig(self, name);
            if (fast && m_active.load(std::memory_order_acquire)) {
                AcquireSRWLockExclusive(&m_lock);
                if (m_active.load(std::memory_order_relaxed)) {
                    m_caches[self].map.try_emplace(key, fast);
                }
                ReleaseSRWLockExclusive(&m_lock);
            }
            return fast;
        }

        if (ShouldSample(callN)) {
            m_checks.fetch_add(1, std::memory_order_relaxed);
            void* truth = m_orig(self, name);
            if (truth != fast) {
                m_mismatches.fetch_add(1, std::memory_order_relaxed);
                if (m_active.exchange(false, std::memory_order_acq_rel) && m_logFn) {
                    char buf[256]{};
                    std::snprintf(buf, sizeof(buf),
                                  "[IniSettingGetFast] MISMATCH name='%s' fast=%p truth=%p; disabling",
                                  name, fast, truth);
                    m_logFn(buf);
                }
                return truth;
            }
        }
        return fast;
    }

    void IniSettingCacheCore::Teardown()
    {
        AcquireSRWLockExclusive(&m_lock);
        m_active.store(false, std::memory_order_release);
        m_caches.clear();
        m_caches.rehash(0);
        ReleaseSRWLockExclusive(&m_lock);
    }

    StatsSnapshot IniSettingCacheCore::GetStats() const
    {
        StatsSnapshot s{};
        AcquireSRWLockShared(&m_lock);
        s.collections = m_caches.size();
        ReleaseSRWLockShared(&m_lock);
        s.active = m_active.load(std::memory_order_acquire);
        s.calls = m_calls.load(std::memory_order_relaxed);
        s.hits = m_hits.load(std::memory_order_relaxed);
        s.checks = m_checks.load(std::memory_order_relaxed);
        s.mismatches = m_mismatches.load(std::memory_order_relaxed);
        return s;
    }

    IniMatch FindAndVerifyIniGetSetting(const match::PeImageView& img)
    {
        IniMatch res;
        if (!img.text.data || img.pdata.empty()) {
            res.error = "missing PE sections";
            return res;
        }

        static constexpr std::uint8_t kSettingNameCall[] = {
            0x48, 0x8B, 0x4F, 0x10,  // mov rcx, [rdi+10h] (Setting::name)
            0xFF, 0x15,              // call qword ptr [rip+_stricmp]
        };

        std::vector<std::uintptr_t> hits;
        std::size_t pos = 0;
        while (pos + sizeof(kIniGetSettingSig) <= img.text.size) {
            const std::size_t off = match::FindBytes(
                img.text.data, img.text.size, pos, img.text.size,
                kIniGetSettingSig, sizeof(kIniGetSettingSig));
            if (off == match::kNotFound) break;
            const std::uintptr_t fnRva = img.text.rva + off;
            const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, fnRva);
            if (rng && rng->beginRva == fnRva && off + 0x50 <= img.text.size) {
                // Note: MSVC shrink-wraps the cold loop into a chained .pdata chunk after +0x1A,
                // so scan the full 0x50-byte function window for `mov rcx, [rdi+10h]; call [_stricmp]`.
                if (match::FindBytes(img.text.data + off, 0x50, 0x28, 0x50,
                                     kSettingNameCall, sizeof(kSettingNameCall)) != match::kNotFound) {
                    hits.push_back(fnRva);
                }
            }
            pos = off + 1;
        }

        if (hits.empty()) {
            res.error = "INISettingCollection::GetSetting signature not found";
            return res;
        }
        if (hits.size() > 1) {
            res.error = "ambiguous INISettingCollection::GetSetting candidates (" + std::to_string(hits.size()) + ")";
            return res;
        }

        res.found = true;
        res.getSettingRva = hits.front();
        res.listOffset = 0x118;
        return res;
    }

    void Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[IniSettingGetFast] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        const IniMatch m = FindAndVerifyIniGetSetting(img);
        if (!m.found) {
            Log("[IniSettingGetFast] [warn] structural verification failed (%s): disabled cleanly", m.error.c_str());
            return;
        }

        const auto base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        Core().Configure(nullptr, m.listOffset, cfg, [](const char* msg) { Log("%s", msg); });
        if (!hook::InstallPrologueDetour(
                "IniSettingGetFast", base + m.getSettingRva, &Hook_IniGetSetting, Core().MutableOrig())) {
            return;
        }

        Core().SetActive(true);
        g_installed.store(true, std::memory_order_release);
        Log("[IniSettingGetFast] installed: GetSetting +0x%llX (listOff +0x%zX)",
            static_cast<unsigned long long>(m.getSettingRva), m.listOffset);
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
        Log("[IniSettingGetFast] SUMMARY at %s: %s, calls %llu (hits %llu, collections %zu), checks %llu, MISMATCHES %llu",
            when, s.active ? "on" : "OFF",
            static_cast<unsigned long long>(s.calls),
            static_cast<unsigned long long>(s.hits),
            s.collections,
            static_cast<unsigned long long>(s.checks),
            static_cast<unsigned long long>(s.mismatches));
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::iniset
