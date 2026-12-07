#pragma once

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace plo::largeref
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 256;
    };

    struct LargeRefBucket
    {
        std::uint32_t key = 0;
        std::uint32_t pad = 0;
        std::uint32_t* arr = nullptr;
        LargeRefBucket* next = nullptr;
    };
    static_assert(sizeof(LargeRefBucket) == 0x18);

    struct LargeRefMap
    {
        std::uint32_t pad00 = 0;
        std::uint32_t capacity = 0;
        std::uint32_t freeCount = 0;
        std::uint32_t freeIdx = 0;
        LargeRefBucket* sentinel = nullptr;
        std::uint64_t pad18 = 0;
        LargeRefBucket* entries = nullptr;
    };

    struct LargeRefMatch
    {
        bool found = false;
        std::uintptr_t clearRva = 0;
        std::uintptr_t loadRnamRva = 0;
        std::uintptr_t appendRva = 0;
        std::uintptr_t removeRva = 0;
        std::uintptr_t hashU32Rva = 0;
        std::string error;
    };

    using ClearFn = void (*)(void* self);
    using LoadRnamFn = void (*)(void* self, void* file);
    using AppendFn = void (*)(void* self, std::uint32_t refID, std::uint32_t a3, std::uint32_t cellKey);
    using RemoveFn = void (*)(void* self, std::uint32_t refID);
    using HashU32Fn = void (*)(std::uint32_t* outHash, std::uint32_t key);
    using LogFn = std::function<void(const char*)>;

    struct StatsSnapshot
    {
        bool active = false;
        std::uint64_t removeCalls = 0;
        std::uint64_t fastErases = 0;
        std::uint64_t cellsTouched = 0;
        std::uint64_t slotsCleared = 0;
        std::uint64_t builds = 0;
        std::uint64_t appendUpdates = 0;
        std::uint64_t rnamInvalidations = 0;
        std::uint64_t clearInvalidations = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
    };

    // Pure, testable core implementing O(1) per-worldspace inverted index for LargeRefData::RemoveFormID.
    class LargeRefIndexCore
    {
    public:
        struct Bindings
        {
            ClearFn origClear = nullptr;
            LoadRnamFn origLoadRnam = nullptr;
            AppendFn origAppend = nullptr;
            RemoveFn origRemove = nullptr;
            HashU32Fn hashU32 = nullptr;
            LogFn logFn;
        };

        LargeRefIndexCore() noexcept { InitializeCriticalSectionAndSpinCount(&m_lock, 4000); }
        ~LargeRefIndexCore() noexcept { DeleteCriticalSection(&m_lock); }
        LargeRefIndexCore(const LargeRefIndexCore&) = delete;
        LargeRefIndexCore& operator=(const LargeRefIndexCore&) = delete;

        void Configure(const Bindings& b, const Config& cfg);
        Bindings& MutableBindings() noexcept { return m_b; }
        void SetActive(bool active) noexcept { m_active.store(active, std::memory_order_release); }
        bool IsActive() const noexcept { return m_active.load(std::memory_order_acquire); }

        void Clear(void* self);
        void LoadRnam(void* self, void* file);
        void Append(void* self, std::uint32_t refID, std::uint32_t a3, std::uint32_t cellKey);
        void RemoveFormID(void* self, std::uint32_t refID);

        void Teardown();
        StatsSnapshot GetStats() const;

        // Exposed for unit testing exact swap-zero semantics.
        static std::uint32_t EraseFromArrayExact(std::uint32_t* arr, std::uint32_t refID) noexcept;

    private:
        struct WorldIndex
        {
            std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> map68;
            std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> map08;
        };

        static LargeRefMap* Map68(void* self) noexcept
        {
            return reinterpret_cast<LargeRefMap*>(static_cast<std::uint8_t*>(self) + 0x68);
        }
        static LargeRefMap* Map08(void* self) noexcept
        {
            return reinterpret_cast<LargeRefMap*>(static_cast<std::uint8_t*>(self) + 0x08);
        }

        std::uint32_t* FindCellArray(const LargeRefMap* m, std::uint32_t cellKey) const noexcept;
        static void PushUniqueKey(std::vector<std::uint32_t>& v, std::uint32_t key);
        static void IndexOneMap(const LargeRefMap* m, std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& out);
        static bool VerifyAbsentInMap(const LargeRefMap* m, std::uint32_t refID) noexcept;
        bool ShouldSample(std::uint64_t n) const noexcept;
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        bool m_samplePow2 = true;
        std::uint64_t m_sampleMask = 255;

        mutable CRITICAL_SECTION m_lock{};
        std::atomic<bool> m_active{ false };
        std::unordered_map<void*, WorldIndex> m_indexes;
        StatsSnapshot m_stats{};
    };

    LargeRefMatch FindAndVerifyLargeRef(const match::PeImageView& img);

    void Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::largeref
