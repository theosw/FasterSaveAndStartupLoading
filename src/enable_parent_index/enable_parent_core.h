#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace plo::epi
{
    inline constexpr std::uint32_t kExtraEnableStateChildren = 0x37;
    inline constexpr std::size_t kMaxTrackedCallSites = 4;

    struct Node
    {
        std::uint32_t handle;
        std::uint32_t pad;
        Node* next;
    };
    static_assert(sizeof(Node) == 0x10);
    static_assert(offsetof(Node, handle) == 0x00);
    static_assert(offsetof(Node, next) == 0x08);

    struct Config
    {
        bool enabled = true;
        int compareFirst = 4096;
        int sampleEvery = 64;
        // Default false: stop skipping and free hash sets at kDataLoaded so gameplay never sees tail-hiding.
        bool activeAfterDataLoad = false;
    };

    using AddChildFn = void (*)(void* list, std::uint32_t* handlePtr);
    using GetByTypeFn = void* (*)(void* list, std::uint64_t type);
    using LockFn = void (*)(void* lock);
    using LogFn = std::function<void(const char*)>;

    struct EngineBindings
    {
        AddChildFn addChild = nullptr;
        GetByTypeFn getByType = nullptr;
        LockFn lockWrite = nullptr;
        LockFn unlockWrite = nullptr;
        std::size_t listLockOffset = 0x18;
        std::size_t headOffset = 0x10;
    };

    struct StatsSnapshot
    {
        bool active = false;
        std::uint64_t calls = 0;
        std::uint64_t postDataLoadCalls = 0;
        std::array<std::uint64_t, kMaxTrackedCallSites> siteCalls{};
        std::uint64_t skipped = 0;
        std::uint64_t engineWalks = 0;
        std::uint64_t noExtra = 0;
        std::uint64_t emptyHead = 0;
        std::uint64_t rebuilds = 0;
        std::uint64_t rebuildSteps = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
        std::uint64_t largest = 0;
        std::size_t activeSets = 0;
        double secondsInWrapper = 0.0;
    };

    // Pure, testable core implementing O(1) duplicate filtering via tail-hiding.
    class EnableParentIndexCore
    {
    public:
        EnableParentIndexCore();

        void Configure(const EngineBindings& bindings, const Config& cfg, LogFn logFn = {});
        void SetActive(bool active) noexcept { m_on.store(active, std::memory_order_release); }
        bool IsActive() const noexcept { return m_on.load(std::memory_order_acquire); }

        // Main entry invoked by wrapped call sites (noexcept boundary).
        void AddChild(void* list, std::uint32_t* handlePtr, std::size_t callSiteIdx = 0) noexcept;

        // Called at SKSE kMessage_DataLoaded: disables skipping & frees hash sets when !activeAfterDataLoad.
        void OnDataLoaded() noexcept;

        // Purges cached per-list hash sets (called on PreLoadGame / NewGame).
        void ResetCache() noexcept;

        StatsSnapshot GetStats() const;

    private:
        struct State
        {
            std::unordered_set<std::uint32_t> set;
            void* owner = nullptr;
            std::uint32_t sigHandle = 0;
            Node* sigNext = nullptr;
            std::uint32_t sigSecondHandle = 0;
            Node* sigSecondNext = nullptr;
            bool valid = false;
        };

        static bool ListContains(const Node* head, std::uint32_t handle) noexcept;
        void EmitLog(const char* fmt, ...) const noexcept;

        EngineBindings m_engine{};
        Config m_cfg{};
        LogFn m_logFn;
        LARGE_INTEGER m_qpf{};

        mutable std::recursive_mutex m_mutex;
        std::unordered_map<void*, State> m_states;
        std::atomic<bool> m_on{ false };
        std::atomic<bool> m_dataLoaded{ false };
        std::atomic<std::uint64_t> m_postDataLoadCalls{ 0 };

        struct Counters
        {
            std::uint64_t calls = 0;
            std::array<std::uint64_t, kMaxTrackedCallSites> siteCalls{};
            std::uint64_t skipped = 0;
            std::uint64_t engineWalks = 0;
            std::uint64_t noExtra = 0;
            std::uint64_t emptyHead = 0;
            std::uint64_t rebuilds = 0;
            std::uint64_t rebuildSteps = 0;
            std::uint64_t checks = 0;
            std::uint64_t mismatches = 0;
            std::uint64_t largest = 0;
            std::int64_t ticks = 0;
        } m_stats;
    };
}  // namespace plo::epi
