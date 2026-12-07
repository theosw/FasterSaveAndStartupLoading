#pragma once

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace plo::modlist
{
    struct Config
    {
        bool enabled = true;
        bool checkMastersChanged = true;
        bool lookupModByName = true;
        bool resolveMasters = true;
        int compareFirst = 64;
        int sampleEvery = 256;
    };

    struct SimpleListNode
    {
        void* item = nullptr;
        SimpleListNode* next = nullptr;
    };

    struct ModListMatch
    {
        bool foundCheckMasters = false;
        std::uintptr_t checkMastersRva = 0;

        bool foundAddFiles = false;
        std::uintptr_t addFilesRva = 0;

        bool foundLookupMod = false;
        std::uintptr_t lookupModRva = 0;

        bool foundResolveMasters = false;
        std::uintptr_t resolveMastersRva = 0;
        std::uintptr_t tlsIndexRva = 0;
        std::uintptr_t mmStateRva = 0;
        std::uintptr_t mmObjRva = 0;
        std::uintptr_t mmInitRva = 0;
        std::uintptr_t mmAllocRva = 0;
        std::uintptr_t mmDeallocRva = 0;

        std::string error;
    };

    struct MasterStat
    {
        bool found = false;
        std::uint32_t sizeLow = 0;
        std::uint32_t sizeHigh = 0;
    };

    using CheckMastersFn = std::uint8_t (*)(void* tesFile);
    using LookupModFn = void* (*)(void* dataHandler, const char* modName);
    using ResolveMastersFn = std::uint8_t (*)(void* tesFile, SimpleListNode* filesList);
    using AddFilesFn = std::uint32_t (*)(void* dataHandler, const char* dir, const char* ext);
    using QueryMasterStatFn = std::function<MasterStat(const char*)>;
    using LogFn = std::function<void(const char*)>;

    struct StatsSnapshot
    {
        bool checkMastersActive = false;
        bool lookupActive = false;
        bool resolveActive = false;
        std::uint64_t mcCalls = 0;
        std::uint64_t mcPairs = 0;
        std::uint64_t mcHits = 0;
        std::uint64_t mcMisses = 0;
        std::uint64_t mcChecks = 0;
        std::uint64_t mcMismatches = 0;
        std::size_t mcUnique = 0;

        std::uint64_t addFilesCalls = 0;
        std::uint64_t bypassInAddFiles = 0;
        std::uint64_t lookupCalls = 0;
        std::uint64_t lookupHits = 0;
        std::uint64_t lookupMisses = 0;
        std::uint64_t lookupChecks = 0;
        std::uint64_t lookupMismatches = 0;
        std::uint64_t resolveCalls = 0;
        std::uint64_t resolveFast = 0;
        std::uint64_t resolveFallback = 0;
        std::uint64_t resolveMastersCount = 0;
        std::uint64_t resolveChecks = 0;
        std::uint64_t resolveMismatches = 0;
        std::uint64_t rebuilds = 0;
        std::uint64_t incrementalAppends = 0;
    };

    // Pure, testable core for CheckMastersChanged + AddFiles/LookupModByName/ResolveMasters.
    class ModListIndexCore
    {
    public:
        struct Bindings
        {
            CheckMastersFn origCheckMasters = nullptr;
            AddFilesFn origAddFiles = nullptr;
            LookupModFn origLookupMod = nullptr;
            ResolveMastersFn origResolveMasters = nullptr;
            QueryMasterStatFn queryMasterStat;
            std::function<void*(std::size_t)> allocMasterArray;
            std::function<void(void*)> freeMasterArray;
            LogFn logFn;
        };

        void Configure(const Bindings& b, const Config& cfg);
        Bindings& MutableBindings() noexcept { return m_b; }
        void SetCheckMastersActive(bool on) noexcept { m_mcActive.store(on, std::memory_order_release); }
        void SetLookupActive(bool on) noexcept { m_modActive.store(on, std::memory_order_release); }
        void SetResolveActive(bool on) noexcept { m_rmActive.store(on, std::memory_order_release); }

        std::uint8_t CheckMastersChanged(void* tesFile);
        std::uint32_t AddFiles(void* dataHandler, const char* dir, const char* ext);
        void* LookupModByName(void* dataHandler, const char* modName);
        std::uint8_t ResolveMasters(void* tesFile, SimpleListNode* filesList);

        void Teardown();
        StatsSnapshot GetStats() const;

    private:
        struct TransparentHash
        {
            using is_transparent = void;
            std::size_t operator()(std::string_view sv) const noexcept
            {
                return std::hash<std::string_view>{}(sv);
            }
        };
        struct TransparentEq
        {
            using is_transparent = void;
            bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
        };

        struct ListIndex
        {
            SimpleListNode* listHead = nullptr;
            void* headItem = nullptr;
            SimpleListNode* tailNode = nullptr;
            void* tailItem = nullptr;
            std::size_t count = 0;
            std::unordered_map<std::string, void*, TransparentHash, TransparentEq> byName;
        };

        static const char* TesFileName(void* tesFile) noexcept;
        static void* LinearLookupMod(SimpleListNode* head, const char* name) noexcept;
        static std::string LowerAscii(const char* s);
        bool ShouldSample(std::uint64_t n) const noexcept;
        void SyncListLocked(SimpleListNode* listHead, ListIndex& idx);
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        bool m_samplePow2 = true;
        std::uint64_t m_sampleMask = 255;

        mutable SRWLOCK m_mcLock = SRWLOCK_INIT;
        std::atomic<bool> m_mcActive{ false };
        std::unordered_map<std::string, MasterStat> m_mcCache;

        mutable SRWLOCK m_modLock = SRWLOCK_INIT;
        std::atomic<bool> m_modActive{ false };
        std::atomic<bool> m_rmActive{ false };
        std::atomic<int> m_inAddFiles{ 0 };
        std::atomic<SimpleListNode*> m_knownFilesList{ nullptr };
        SimpleListNode* m_addFilesTail = nullptr;
        std::unordered_map<SimpleListNode*, ListIndex> m_indexes;
        std::unordered_map<std::string, void*, TransparentHash, TransparentEq> m_addFilesMap;

        StatsSnapshot m_stats{};
    };

    ModListMatch FindAndVerifyModList(const match::PeImageView& img);

    void Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::modlist
