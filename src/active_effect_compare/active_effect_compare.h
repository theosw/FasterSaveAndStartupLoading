#pragma once

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace plo::aecmp
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 1024;
    };

    struct MatchResult
    {
        bool found = false;
        std::uintptr_t compareRva = 0;
        std::uintptr_t effGetNameObjRva = 0;
        std::uintptr_t nameObjGetCStrRva = 0;
        std::size_t effectFieldOffset = 0x48;
    };

    struct Stats
    {
        std::uint64_t calls = 0;
        std::uint64_t fast = 0;
        std::uint64_t fallback = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
    };

    // Pure helper: compares up to 30 ASCII characters case-insensitively.
    // Returns true and sets outSign (-1 or +1) iff both strings have non-NUL, ASCII (< 0x80)
    // characters that differ before byte 30. Returns false on tie, prefix/NUL, or non-ASCII
    // so the caller falls back to ActiveEffect::CompareForSort (which appends float suffixes).
    bool FastCompareAsciiPrefix30(const char* sA, const char* sB, int& outSign) noexcept;

    class ActiveEffectCompareCore
    {
    public:
        using CompareFn = int (*)(const void* a, const void* b);
        using EffGetNameObjFn = const void* (*)(const void* effect);
        using NameObjGetCStrFn = const char* (*)(const void* obj);
        using LogFn = void (*)(const char* msg);

        struct Bindings
        {
            CompareFn origCompare = nullptr;
            EffGetNameObjFn effGetNameObj = nullptr;
            NameObjGetCStrFn nameObjGetCStr = nullptr;
            std::size_t effectFieldOffset = 0x48;
            LogFn logFn = nullptr;
        };

        void Configure(const Bindings& b, const Config& cfg);
        void SetActive(bool active) noexcept;
        bool IsActive() const noexcept;

        int Compare(const void* a, const void* b);
        Stats GetStats() const noexcept;

    private:
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        std::atomic<bool> m_active{ false };
        std::atomic<std::uint64_t> m_calls{ 0 };
        std::atomic<std::uint64_t> m_fast{ 0 };
        std::atomic<std::uint64_t> m_fallback{ 0 };
        std::atomic<std::uint64_t> m_checks{ 0 };
        std::atomic<std::uint64_t> m_mismatches{ 0 };
    };

    MatchResult FindAndVerifyActiveEffectCompare(const match::PeImageView& img);
    bool Install(const match::PeImageView& img, const Config& cfg);
    void LogSummary(const char* phase);
}  // namespace plo::aecmp
