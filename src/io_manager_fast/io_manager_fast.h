#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <unordered_map>

namespace plo::iomgr
{
    struct Config
    {
        bool enabled = true;
        int sampleEvery = 4096;
    };

    struct IoIter
    {
        std::uint64_t pad00 = 0;
        std::uint32_t bucket = 0;
        std::uint32_t pad0C = 0;
        std::int64_t curKey = 0;
        std::uint8_t flags = 0;
    };
    static_assert(offsetof(IoIter, bucket) == 0x08);
    static_assert(offsetof(IoIter, curKey) == 0x10);
    static_assert(offsetof(IoIter, flags) == 0x18);

    struct MatchResult
    {
        bool found = false;
        std::uintptr_t hashKeyRva = 0;
        std::uintptr_t vtableRva = 0;
        std::uintptr_t ctorRva = 0;
        std::uintptr_t ioMgrPtrRva = 0;
        std::uintptr_t vtFindRva = 0;
        std::uintptr_t vtInsBktRva = 0;
        std::uintptr_t vtInsRva = 0;
        std::uintptr_t vtRemKeyRva = 0;
        std::uintptr_t vtRemValRva = 0;
        std::uintptr_t clearRva = 0;
        std::uintptr_t getNextRva = 0;
    };

    struct Stats
    {
        std::uint64_t inserts = 0;
        std::uint64_t finds = 0;
        std::uint64_t remKeys = 0;
        std::uint64_t remVals = 0;
        std::uint64_t iters = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
        std::uint32_t liveCount = 0;
        std::uint32_t maxBucketCount = 0;
    };

    // Exact mathematical equivalent of IOManager::HashKey (vt[8]) verified by FindAndVerifyIoManagerFastMap.
    inline std::uint32_t HashBucket(std::int64_t key) noexcept
    {
        const auto hi = static_cast<std::uint8_t>(static_cast<std::uint64_t>(key) >> 56);
        const auto mid = static_cast<std::uint8_t>(static_cast<std::uint64_t>(key) >> 16);
        return static_cast<std::uint32_t>(hi) + 4u * static_cast<std::uint32_t>(mid);
    }

    class IoManagerMapCore
    {
    public:
        using FindFn = bool (*)(void* self, std::int64_t key, void** outTask);
        using InsBktFn = bool (*)(void* self, std::uint32_t bucket, std::int64_t key, void** valPtr, bool replace);
        using InsFn = bool (*)(void* self, std::int64_t key, void** valPtr, bool replace);
        using RemKeyFn = bool (*)(void* self, std::int64_t key);
        using RemValFn = bool (*)(void* self, std::uint32_t bucket, void** valPtr);
        using ClearFn = void (*)(void* self, bool arg);
        using GetNextFn = bool (*)(void* self, IoIter* iter, std::int64_t* outKey, void** outTask, bool advanceBucket);
        using TaskRefFn = void (*)(void* task);

        struct Bindings
        {
            FindFn origFind = nullptr;
            InsBktFn origInsBkt = nullptr;
            InsFn origIns = nullptr;
            RemKeyFn origRemKey = nullptr;
            RemValFn origRemVal = nullptr;
            ClearFn origClear = nullptr;
            GetNextFn origGetNext = nullptr;
            TaskRefFn incRef = nullptr;
            TaskRefFn decRef = nullptr;
            void* const volatile* singletonPtrSlot = nullptr;
            std::size_t numBucketsOffset = 0x10;
            std::size_t countOffset = 0x30;
        };

        void Configure(const Bindings& b, const Config& cfg);
        void SetOwnedSelf(void* self) noexcept;
        void SetActive(bool active) noexcept;
        bool IsActive() const noexcept;

        bool Find(void* self, std::int64_t key, void** outTask);
        bool InsertInBucket(void* self, std::uint32_t bucket, std::int64_t key, void** valPtr, bool replace);
        bool Insert(void* self, std::int64_t key, void** valPtr, bool replace);
        bool RemoveByKey(void* self, std::int64_t key);
        bool RemoveByValueInBucket(void* self, std::uint32_t bucket, void** valPtr);
        bool GetNext(void* self, IoIter* iter, std::int64_t* outKey, void** outTask, bool advanceBucket);
        void Clear(void* self, bool arg);

        Stats GetStats() const noexcept;

    private:
        using BucketMap = std::map<std::int64_t, void*>;

        bool ClaimOrMatchSelf(void* self) noexcept;
        BucketMap& GetBucketLocked(std::uint32_t bucket);
        void AssignOutTask(void** outTask, void* foundVal) const;

        Bindings m_b{};
        Config m_cfg{};
        std::atomic<bool> m_active{ false };
        std::atomic<void*> m_self{ nullptr };
        SRWLOCK m_lock = SRWLOCK_INIT;

        BucketMap m_buckets[24];
        std::unordered_map<std::uint32_t, BucketMap> m_extraBuckets;
        std::uint32_t m_totalCount = 0;
        std::uint32_t m_maxBucketCount = 0;

        std::atomic<std::uint64_t> m_finds{ 0 };
        std::atomic<std::uint64_t> m_inserts{ 0 };
        std::atomic<std::uint64_t> m_remKeys{ 0 };
        std::atomic<std::uint64_t> m_remVals{ 0 };
        std::atomic<std::uint64_t> m_iters{ 0 };
        std::atomic<std::uint64_t> m_checks{ 0 };
        std::atomic<std::uint64_t> m_mismatches{ 0 };
    };

    MatchResult FindAndVerifyIoManagerFastMap(const match::PeImageView& img);
    bool Install(const match::PeImageView& img, const Config& cfg);
    void LogSummary(const char* phase);
}  // namespace plo::iomgr
