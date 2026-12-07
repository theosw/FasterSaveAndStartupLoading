#pragma once

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

namespace plo::sourcelist
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 256;
    };

    struct SourceList
    {
        const void** data = nullptr;
        std::uint32_t count = 0;
        std::uint32_t pad = 0;
    };
    static_assert(sizeof(SourceList) == 16);

    struct AllocDesc
    {
        std::uintptr_t vtable = 0;
        std::uintptr_t tableDataAddr = 0;
    };

    struct SourceListMatch
    {
        bool found = false;
        std::uintptr_t internAppendRva = 0;
        std::uintptr_t ctorRva = 0;
        std::uintptr_t appendSlotRva = 0;
        std::uintptr_t mmInitRva = 0;
        std::uintptr_t mmAllocRva = 0;
        std::uintptr_t mmStateRva = 0;
        std::uintptr_t mmObjRva = 0;
        std::uintptr_t allocVtableRva = 0;
        std::uintptr_t tableDataRva = 0;
        std::uintptr_t tableCapRva = 0;
        std::uintptr_t tableCountRva = 0;
        std::string error;
    };

    using InternAppendFn = SourceList* (*)(SourceList*, const void*);
    using AppendNewFn = std::function<SourceList*(SourceList*, const void*, std::int32_t& outIdx)>;
    using LogFn = std::function<void(const char*)>;

    struct StatsSnapshot
    {
        bool active = false;
        std::uint64_t calls = 0;
        std::uint64_t alreadyPresent = 0;
        std::uint64_t hits = 0;
        std::uint64_t fastMisses = 0;
        std::uint64_t fallback = 0;
        std::uint64_t externalSync = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
        std::uint32_t tableCount = 0;
    };

    // Pure, testable core indexing TESForm source-file lists.
    class SourceListIndexCore
    {
    public:
        struct Bindings
        {
            InternAppendFn origInternAppend = nullptr;
            SourceList*** tableDataPtr = nullptr;
            std::uint32_t* tableCountPtr = nullptr;
            AppendNewFn appendNew;
            LogFn logFn;
        };

        void Configure(const Bindings& b, const Config& cfg);
        Bindings& MutableBindings() noexcept { return m_b; }
        void SetActive(bool active) noexcept { m_active.store(active, std::memory_order_release); }
        bool IsActive() const noexcept { return m_active.load(std::memory_order_acquire); }

        SourceList* InternAppend(SourceList* existing, const void* additional);
        void Teardown();
        StatsSnapshot GetStats() const;

    private:
        struct ListKey
        {
            const void* const* prefix = nullptr;
            std::uint32_t prefixCount = 0;
            const void* last = nullptr;
            std::uint64_t hash = 0;

            std::uint32_t TotalCount() const noexcept { return prefixCount + (last ? 1u : 0u); }
            const void* At(std::uint32_t i) const noexcept { return (i < prefixCount) ? prefix[i] : last; }
            bool operator==(const ListKey& o) const noexcept
            {
                const std::uint32_t n = TotalCount();
                if (n != o.TotalCount()) return false;
                for (std::uint32_t i = 0; i < n; ++i) {
                    if (At(i) != o.At(i)) return false;
                }
                return true;
            }
        };
        struct ListKeyHash
        {
            std::size_t operator()(const ListKey& k) const noexcept { return static_cast<std::size_t>(k.hash); }
        };

        static std::uint64_t HashList(const void* const* p, std::uint32_t n, const void* last) noexcept;
        bool SyncLocked();
        SourceList* LinearScanReadOnly(const SourceList* existing, const void* additional) const noexcept;
        bool ShouldSample(std::uint64_t n) const noexcept;
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        bool m_samplePow2 = true;
        std::uint64_t m_sampleMask = 255;

        mutable SRWLOCK m_lock = SRWLOCK_INIT;
        std::atomic<bool> m_active{ false };
        std::unordered_map<ListKey, SourceList*, ListKeyHash> m_index;
        std::uint32_t m_indexedCount = 0;
        StatsSnapshot m_stats{};
    };

    SourceListMatch FindAndVerifySourceList(const match::PeImageView& img);

    void Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::sourcelist
