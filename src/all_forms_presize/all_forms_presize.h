#pragma once

#include "../common/matcher_utils.h"

#include <cstddef>
#include <cstdint>

namespace plo::allforms
{
    struct Config
    {
        bool enabled = true;
        int minPlugins = 500;
        std::uint32_t targetCapacity = 2097152u;  // 2^21 buckets (~52% load on ~1.1M forms)
    };

    struct SimpleListNode
    {
        void* item = nullptr;
        SimpleListNode* next = nullptr;
    };

    struct MatchResult
    {
        bool found = false;
        bool usedTuFallback = false;
        const char* failReason = nullptr;
        std::uintptr_t loadFilesRva = 0;
        std::uintptr_t allFormsPtrRva = 0;
        std::uintptr_t allFormsGrowRva = 0;
        std::size_t filesListOffset = 0xD60;
        std::size_t hashMapOffset = 0x08;
    };

    struct PresizeOutcome
    {
        bool ran = false;
        bool skippedLowPlugins = false;
        std::uint32_t pluginCount = 0;
        std::uint32_t oldCap = 0;
        std::uint32_t finalCap = 0;
        int steps = 0;
    };

    using GrowFn = void (*)(void* hashMap);

    // Pure testable helpers.
    std::uint32_t ClampTargetCapacity(std::uint32_t requested) noexcept;
    std::uint32_t CountPlugins(const SimpleListNode* head, std::uint32_t maxWalk = 65536u) noexcept;
    PresizeOutcome RunPresize(
        void* hashMap,
        std::uint32_t pluginCount,
        const Config& cfg,
        GrowFn growFn) noexcept;

    MatchResult FindAndVerifyAllFormsPresize(const match::PeImageView& img);
    bool Install(const match::PeImageView& img, const Config& cfg);
    void LogSummary(const char* phase);
}  // namespace plo::allforms
