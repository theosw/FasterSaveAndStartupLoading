#pragma once

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

namespace plo::iniset
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 256;
    };

    struct IniMatch
    {
        bool found = false;
        std::uintptr_t getSettingRva = 0;
        std::size_t listOffset = 0x118;
        std::string error;
    };

    using GetSettingFn = void* (*)(void* self, const char* name);
    using LogFn = std::function<void(const char*)>;

    struct StatsSnapshot
    {
        bool active = false;
        std::uint64_t calls = 0;
        std::uint64_t hits = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
        std::size_t collections = 0;
    };

    // Pure, testable cache core for INISettingCollection::GetSetting.
    class IniSettingCacheCore
    {
    public:
        void Configure(GetSettingFn origFn, std::size_t listOffset, const Config& cfg, LogFn logFn = {});
        GetSettingFn& MutableOrig() noexcept { return m_orig; }
        void SetActive(bool active) noexcept { m_active.store(active, std::memory_order_release); }
        bool IsActive() const noexcept { return m_active.load(std::memory_order_acquire); }

        void* GetSetting(void* self, const char* name);
        void Teardown();
        StatsSnapshot GetStats() const;

    private:
        struct CollCache
        {
            void* headItem = nullptr;
            void* headNext = nullptr;
            std::unordered_map<std::string, void*> map;
        };

        void BuildCacheLocked(void* self, CollCache& c);
        bool ShouldSample(std::uint64_t n) const noexcept;

        GetSettingFn m_orig = nullptr;
        std::size_t m_listOffset = 0x118;
        Config m_cfg{};
        bool m_samplePow2 = true;
        std::uint64_t m_sampleMask = 255;
        LogFn m_logFn;

        mutable SRWLOCK m_lock = SRWLOCK_INIT;
        std::atomic<bool> m_active{ false };
        std::unordered_map<void*, CollCache> m_caches;
        std::atomic<std::uint64_t> m_calls{ 0 };
        std::atomic<std::uint64_t> m_hits{ 0 };
        std::atomic<std::uint64_t> m_checks{ 0 };
        std::atomic<std::uint64_t> m_mismatches{ 0 };
    };

    IniMatch FindAndVerifyIniGetSetting(const match::PeImageView& img);

    void Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::iniset
