#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <unordered_map>

namespace plo::pfm
{
    struct RealStdio
    {
        int (*fseeki64)(FILE*, long long, int) = nullptr;
        long long (*ftelli64)(FILE*) = nullptr;
        std::size_t (*fread)(void*, std::size_t, std::size_t, FILE*) = nullptr;
        int (*feof)(FILE*) = nullptr;
        int (*ferror)(FILE*) = nullptr;
        void (*clearerr)(FILE*) = nullptr;
        int (*get_fmode)(int*) = nullptr;
        int (*fileno)(FILE*) = nullptr;
        std::intptr_t (*get_osfhandle)(int) = nullptr;
        int* (*ucrt_errno)() = nullptr;
    };

    struct Config
    {
        bool enabled = true;
        int compareFirst = 4096;
        int sampleEvery = 256;
    };

    struct StatsSnapshot
    {
        bool active = false;
        std::uint64_t opens = 0;
        std::uint64_t mappedOpens = 0;
        std::uint64_t notBinary = 0;
        std::uint64_t zeroByteFiles = 0;
        std::uint64_t mapFailed = 0;
        std::uint64_t reads = 0;
        std::uint64_t readBytes = 0;
        std::uint64_t seeks = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
        std::uint64_t pageErrors = 0;
        std::uint64_t iatTamperDetected = 0;
        std::uint64_t handedBack = 0;
        std::uint64_t files = 0;
        std::uint64_t fileBytes = 0;
        std::size_t openMappedStreams = 0;
    };

    using LogFn = std::function<void(const char*)>;
    using IatCheckFn = std::function<bool()>;
    using IatTamperFn = std::function<void()>;

    // Pure, testable stream-mapping engine used by the IAT hooks.
    class MappedStreamTable
    {
    public:
        MappedStreamTable() = default;
        ~MappedStreamTable();

        MappedStreamTable(const MappedStreamTable&) = delete;
        MappedStreamTable& operator=(const MappedStreamTable&) = delete;

        // iatCheckFn MUST be lock-free, allocation-free, and non-reentrant (called while holding table/stream locks).
        // onIatTamperFn is invoked AFTER all locks are released and all tracked streams have been handed back.
        void Configure(
            const RealStdio& crt,
            const Config& cfg,
            LogFn logFn = {},
            IatCheckFn iatCheckFn = {},
            IatTamperFn onIatTamperFn = {});
        void SetActive(bool active) noexcept { m_on.store(active, std::memory_order_release); }
        bool IsActive() const noexcept { return m_on.load(std::memory_order_acquire); }

        // Utilities exposed for unit tests
        static bool IsPluginName(const wchar_t* name) noexcept;
        static bool IsPluginNameAnsi(const char* name) noexcept;
        bool IsReadOnlyBinary(const char* mode) const noexcept;
        bool IsReadOnlyBinary(const wchar_t* mode) const noexcept;

        // Lifecycle & hand-back
        void TrackOpen(FILE* fp, const wchar_t* name, bool readOnlyBinary) noexcept;
        void TrackOpenAnsi(FILE* fp, const char* name, const char* mode) noexcept;
        void UntrackClose(FILE* fp) noexcept;
        void UntrackAll() noexcept;
        bool HandBack(FILE* fp, bool* outWasEof = nullptr, bool* outSyncFailed = nullptr) noexcept;
        void HandBackAll() noexcept;
        bool IsTrackedAtStart(FILE* fp) noexcept;

        // Emulated operations. Each returns true if handled by the mapping; false means caller must invoke real CRT.
        bool TryFread(void* buf, std::size_t size, std::size_t count, FILE* fp, std::size_t& outItems) noexcept;
        bool TryFreadS(void* buf, std::size_t bufSize, std::size_t size, std::size_t count, FILE* fp, std::size_t& outItems) noexcept;
        bool TrySeek(FILE* fp, long long off, int whence, int& outResult) noexcept;
        bool TryFtell(FILE* fp, long& outPos) noexcept;
        bool TryFtell64(FILE* fp, long long& outPos) noexcept;
        bool TryFgetpos(FILE* fp, long long* outPos, int& outResult) noexcept;
        bool TryFsetpos(FILE* fp, const long long* inPos, int& outResult) noexcept;
        bool TryRewind(FILE* fp) noexcept;
        bool TryFeof(FILE* fp, int& outEof) noexcept;
        bool TryFerror(FILE* fp, int& outErr) noexcept;
        bool TryClearerr(FILE* fp) noexcept;
        bool TryFgetc(FILE* fp, int& outChar) noexcept;
        bool TryFgets(char* buf, int n, FILE* fp, char*& outResult) noexcept;

        StatsSnapshot GetStats() const;

        // Test helper: unmaps all views and clears stats on teardown.
        void ResetForTests();

    private:
        struct FileKey
        {
            std::uint64_t volumeSerial = 0;
            std::uint64_t fileIdLow = 0;
            std::uint64_t fileIdHigh = 0;
            long long fileSize = 0;

            bool operator==(const FileKey& o) const noexcept
            {
                return volumeSerial == o.volumeSerial &&
                       fileIdLow == o.fileIdLow &&
                       fileIdHigh == o.fileIdHigh &&
                       fileSize == o.fileSize;
            }
        };

        struct FileKeyHash
        {
            std::size_t operator()(const FileKey& k) const noexcept
            {
                std::size_t h = std::hash<std::uint64_t>{}(k.fileIdLow);
                h ^= std::hash<std::uint64_t>{}(k.fileIdHigh) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
                h ^= std::hash<std::uint64_t>{}(k.volumeSerial) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
                h ^= std::hash<long long>{}(k.fileSize) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
                return h;
            }
        };

        struct Mapping
        {
            const std::uint8_t* base = nullptr;
            long long size = 0;
        };

        struct Stream
        {
            const std::uint8_t* base = nullptr;
            long long size = 0;
            long long pos = 0;
            bool eof = false;
            bool handedOffDirect = false;  // CRT already holds exact post-read position/flags after mismatch
            SRWLOCK lock = SRWLOCK_INIT;
        };

        template <class CharT>
        bool IsReadOnlyBinaryImpl(const CharT* mode) const noexcept;

        void TrackOpenCommon(FILE* fp, bool isPlugin, bool readOnlyBinary) noexcept;
        bool ResolveOrMapByHandle(FILE* fp, Mapping& outMapping) noexcept;
        void SetHostErrno(int code) const noexcept;
        bool SyncCrtFromStreamLocked(FILE* fp, const Stream* s) const noexcept;
        void EraseStreamAfterDirectHandoff(FILE* fp, Stream* expectedStream) noexcept;
        Stream* FindStreamSharedLocked(FILE* fp) const noexcept;

        void EmitLog(const char* fmt, ...) const noexcept;

        RealStdio m_crt{};
        Config m_cfg{};
        bool m_samplePow2 = true;
        std::uint64_t m_sampleMask = 255;
        LogFn m_logFn;
        IatCheckFn m_iatCheckFn;
        IatTamperFn m_onIatTamperFn;

        mutable SRWLOCK m_table = SRWLOCK_INIT;
        std::unordered_map<FILE*, Stream*> m_streams;
        std::unordered_map<FileKey, Mapping, FileKeyHash> m_maps;
        std::atomic<bool> m_on{ false };
        std::atomic<std::size_t> m_trackedCount{ 0 };

        struct Counters
        {
            std::atomic<std::uint64_t> opens{ 0 };
            std::atomic<std::uint64_t> mappedOpens{ 0 };
            std::atomic<std::uint64_t> notBinary{ 0 };
            std::atomic<std::uint64_t> zeroByteFiles{ 0 };
            std::atomic<std::uint64_t> mapFailed{ 0 };
            std::atomic<std::uint64_t> reads{ 0 };
            std::atomic<std::uint64_t> readBytes{ 0 };
            std::atomic<std::uint64_t> seeks{ 0 };
            std::atomic<std::uint64_t> checks{ 0 };
            std::atomic<std::uint64_t> mismatches{ 0 };
            std::atomic<std::uint64_t> pageErrors{ 0 };
            std::atomic<std::uint64_t> iatTamperDetected{ 0 };
            std::atomic<std::uint64_t> handedBack{ 0 };
            std::atomic<std::uint64_t> files{ 0 };
            std::atomic<std::uint64_t> fileBytes{ 0 };
        } m_stats;
    };
}  // namespace plo::pfm
