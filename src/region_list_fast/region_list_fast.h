#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace plo::regionlist
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 256;
    };

    struct SimpleListNode
    {
        void* item = nullptr;
        SimpleListNode* next = nullptr;
    };

    struct MatchResult
    {
        bool found = false;
        std::uintptr_t lookupRva = 0;
        std::uintptr_t callSiteRva = 0;
        std::size_t listOffset = 0x08;
        std::size_t formIdOffset = 0x14;
    };

    struct Stats
    {
        std::uint64_t calls = 0;
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t rebuilds = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
    };

    class RegionListCacheCore
    {
    public:
        using LookupFn = void* (*)(void* regionList, std::uint32_t formID);
        using LogFn = void (*)(const char* msg);

        struct Bindings
        {
            LookupFn origLookup = nullptr;
            std::size_t listOffset = 0x08;
            std::size_t formIdOffset = 0x14;
            LogFn logFn = nullptr;
        };

        void Configure(const Bindings& b, const Config& cfg);
        void SetActive(bool active) noexcept;
        bool IsActive() const noexcept;

        void* LookupById(void* regionList, std::uint32_t formID);
        void Teardown();
        Stats GetStats() const noexcept;

    private:
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        std::atomic<bool> m_active{ false };
        SRWLOCK m_lock = SRWLOCK_INIT;

        void* m_listPtr = nullptr;
        void* m_headItem = nullptr;
        SimpleListNode* m_headNext = nullptr;
        SimpleListNode* m_prevTailNode = nullptr;
        SimpleListNode* m_tailNode = nullptr;
        std::unordered_map<std::uint32_t, void*> m_map;

        std::uint64_t m_calls = 0;
        std::uint64_t m_hits = 0;
        std::uint64_t m_misses = 0;
        std::uint64_t m_rebuilds = 0;
        std::uint64_t m_checks = 0;
        std::uint64_t m_mismatches = 0;
    };

    MatchResult FindAndVerifyRegionListLookup(const match::PeImageView& img);
    bool Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* phase);
}  // namespace plo::regionlist
