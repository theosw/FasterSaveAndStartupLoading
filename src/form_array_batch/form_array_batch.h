#pragma once

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace plo::formbatch
{
    struct Config
    {
        bool enabled = true;
    };

    struct BstPtrArray
    {
        void** data = nullptr;       // +0x00
        std::uint32_t cap = 0;       // +0x08
        std::uint32_t pad = 0;       // +0x0C
        std::uint32_t size = 0;      // +0x10
    };
    static_assert(offsetof(BstPtrArray, size) == 0x10);

    struct MatchResult
    {
        bool found = false;
        std::uintptr_t constructObjRva = 0;
        std::uintptr_t idxSiteRva = 0;
        std::uintptr_t constructObjListRva = 0;
        std::uintptr_t loadFilesRva = 0;
        std::uintptr_t callSite1Rva = 0;
        std::uintptr_t callSite2Rva = 0;
        std::size_t arrayOffset = 0x718;
    };

    struct Stats
    {
        std::uint64_t calls = 0;
        std::uint64_t batched = 0;
        std::uint64_t rotates = 0;
        std::uint64_t anomalies = 0;
    };

    // Pure helper: converts a batch of items appended at [preCount, newCount) into the exact order
    // produced by inserting each item at index 0 sequentially:
    //   reverse [preCount, newCount), then rotate [0, preCount, newCount).
    void BatchReverseAndRotate(void** data, std::uint32_t preCount, std::uint32_t newCount) noexcept;

    class FormArrayBatchCore
    {
    public:
        using ConstructObjListFn = std::uintptr_t (*)(void* dataHandler, void* tesFile, std::uint8_t isFirst);
        using LogFn = void (*)(const char* msg);

        struct Bindings
        {
            ConstructObjListFn origConstructObjList = nullptr;
            std::uint8_t* appendFlag = nullptr;
            std::size_t arrayOffset = 0x718;
            LogFn logFn = nullptr;
        };

        void Configure(const Bindings& b, const Config& cfg);
        void SetActive(bool active) noexcept;
        bool IsActive() const noexcept;

        std::uintptr_t ConstructObjectList(void* dataHandler, void* tesFile, std::uint8_t isFirst);
        void Teardown() noexcept;
        Stats GetStats() const noexcept;

    private:
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        std::atomic<bool> m_active{ false };
        std::atomic<bool> m_inCall{ false };
        std::atomic<std::uint64_t> m_calls{ 0 };
        std::atomic<std::uint64_t> m_batched{ 0 };
        std::atomic<std::uint64_t> m_rotates{ 0 };
        std::atomic<std::uint64_t> m_anomalies{ 0 };
    };

    MatchResult FindAndVerifyFormArrayBatch(const match::PeImageView& img);
    bool Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* phase);
}  // namespace plo::formbatch
