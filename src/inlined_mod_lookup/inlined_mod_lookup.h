#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "../common/matcher_utils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace plo::inlinedmod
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
        std::uintptr_t funcRva = 0;
        std::uintptr_t loopStartRva = 0;
        std::uintptr_t loopEndRva = 0;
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

    class InlinedModLookupCore
    {
    public:
        using LogFn = void (*)(const char* msg);

        struct Bindings
        {
            std::size_t fileNameOffset = 0x58;
            LogFn logFn = nullptr;
        };

        void Configure(const Bindings& b, const Config& cfg);
        void SetActive(bool active) noexcept;
        bool IsActive() const noexcept;

        void* Lookup(SimpleListNode* listHead, const char* modName);
        void Teardown();
        Stats GetStats() const noexcept;

        static void* LinearLookup(SimpleListNode* head, const char* name, std::size_t nameOffset) noexcept;
        static std::string LowerAscii(const char* s);

    private:
        void SyncLocked(SimpleListNode* head);
        void EmitLog(const char* fmt, ...) const noexcept;

        Bindings m_b{};
        Config m_cfg{};
        std::atomic<bool> m_active{ false };
        SRWLOCK m_lock = SRWLOCK_INIT;

        SimpleListNode* m_head = nullptr;
        void* m_headItem = nullptr;
        SimpleListNode* m_headNext = nullptr;
        SimpleListNode* m_prevTail = nullptr;
        SimpleListNode* m_tail = nullptr;
        bool m_hasNonAscii = false;
        std::unordered_map<std::string, void*> m_byName;

        std::atomic<std::uint64_t> m_calls{ 0 };
        std::atomic<std::uint64_t> m_hits{ 0 };
        std::atomic<std::uint64_t> m_misses{ 0 };
        std::atomic<std::uint64_t> m_rebuilds{ 0 };
        std::atomic<std::uint64_t> m_checks{ 0 };
        std::atomic<std::uint64_t> m_mismatches{ 0 };
    };

    MatchResult FindAndVerifyInlinedModLookup(const match::PeImageView& img);
    bool Install(const match::PeImageView& img, const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* phase);
}  // namespace plo::inlinedmod
