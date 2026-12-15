#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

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
        bool bypassStreamCeiling = true;  // serve read-only binary plugin opens from virtual mapped pool (0 UCRT FILE* slots)
    };

    enum class VirtualOpenStatus
    {
        FallbackToCrt,  // not eligible (or mapping/pool unavailable); caller should invoke real UCRT open
        Opened,         // opened in virtual mapped pool; outFp is valid (must never be passed to UCRT)
        Error,          // Win32 CreateFile failed with genuine OS error (e.g. ENOENT/EACCES); host errno set
    };

    struct StatsSnapshot
    {
        bool active = false;
        bool bypassStreamCeiling = false;
        std::uint64_t opens = 0;
        std::uint64_t mappedOpens = 0;
        std::uint64_t virtualOpens = 0;
        std::size_t virtualOpenNow = 0;
        std::size_t virtualPeakOpen = 0;
        std::uint64_t virtualFallbackReads = 0;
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
    // Supports two modes:
    //  1. BypassStreamCeiling=true (default): opens read-only binary .esm/.esp/.esl files via Win32
    //     CreateFile + MapViewOfFile inside a contiguous 65,536-slot virtual FILE* pool, consuming
    //     zero UCRT FILE* slots (supersedes StreamCeilingFix while keeping full RAM-speed reads).
    //  2. BypassStreamCeiling=false: tracks UCRT FILE* streams with MapViewOfFile and hands back to UCRT.
    class MappedStreamTable
    {
    public:
        MappedStreamTable() = default;
        ~MappedStreamTable();

        MappedStreamTable(const MappedStreamTable&) = delete;
        MappedStreamTable& operator=(const MappedStreamTable&) = delete;

        // iatCheckFn MUST be lock-free, allocation-free, and non-reentrant (called while holding table/stream locks).
        // onIatTamperFn is invoked AFTER all locks are released and all UCRT-tracked streams have been handed back.
        void Configure(
            const RealStdio& crt,
            const Config& cfg,
            LogFn logFn = {},
            IatCheckFn iatCheckFn = {},
            IatTamperFn onIatTamperFn = {});
        void SetActive(bool active) noexcept { m_on.store(active, std::memory_order_release); }
        bool IsActive() const noexcept { return m_on.load(std::memory_order_acquire); }
        // Enables/disables opening new virtual streams independently of MapViewOfFile fast reads,
        // so a mid-session page error or verification mismatch degrades to Win32 ReadFile without
        // falling back into UCRT's 8,192 FILE* stream ceiling.
        void SetVirtualOpensEnabled(bool enabled) noexcept { m_virtualOpensEnabled.store(enabled, std::memory_order_release); }
        bool IsVirtualOpensEnabled() const noexcept { return m_virtualOpensEnabled.load(std::memory_order_acquire); }

        // Utilities exposed for unit tests
        static bool IsPluginName(const wchar_t* name) noexcept;
        static bool IsPluginNameAnsi(const char* name) noexcept;
        bool IsReadOnlyBinary(const char* mode) const noexcept;
        bool IsReadOnlyBinary(const wchar_t* mode) const noexcept;
        bool IsVirtualStream(const FILE* fp) const noexcept;
        static int MapWin32ErrorToErrno(DWORD err) noexcept;

        // Virtual stream pool open/close (BypassStreamCeiling=1)
        VirtualOpenStatus TryOpenVirtualAnsi(
            const char* name, const char* mode, DWORD shareMode, FILE*& outFp, int& outErrno) noexcept;
        VirtualOpenStatus TryOpenVirtualWide(
            const wchar_t* name, const wchar_t* mode, DWORD shareMode, FILE*& outFp, int& outErrno) noexcept;
        bool TryCloseVirtual(FILE* fp, int& outResult) noexcept;
        int CloseAllVirtual() noexcept;

        // UCRT-backed lifecycle & hand-back (BypassStreamCeiling=0 or fallback)
        void TrackOpen(FILE* fp, const wchar_t* name, bool readOnlyBinary) noexcept;
        void TrackOpenAnsi(FILE* fp, const char* name, const char* mode) noexcept;
        void UntrackClose(FILE* fp) noexcept;
        void UntrackAll() noexcept;
        bool HandBack(FILE* fp, bool* outWasEof = nullptr, bool* outSyncFailed = nullptr) noexcept;
        void HandBackAll() noexcept;
        bool IsTrackedAtStart(FILE* fp) noexcept;

        // Emulated operations. Each returns true if handled (virtual or mapped UCRT); false means caller invokes real CRT.
        // Guaranteed: when IsVirtualStream(fp) is true, these NEVER return false so a virtual FILE* can never reach UCRT.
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
        bool TryUngetc(int c, FILE* fp, int& outResult) noexcept;
        bool TryFgetwc(FILE* fp, wint_t& outChar) noexcept;
        bool TryFgetws(wchar_t* buf, int n, FILE* fp, wchar_t*& outResult) noexcept;
        bool TryUngetwc(wint_t c, FILE* fp, wint_t& outResult) noexcept;

        // Read-only / unsupported stdio operations on virtual streams (set EBADF/EINVAL without calling UCRT).
        bool TryRejectWrite(FILE* fp) noexcept;
        bool TryFflush(FILE* fp, int& outResult) noexcept;
        bool TrySetvbuf(FILE* fp, int& outResult) noexcept;
        bool TryFileno(FILE* fp, int& outFd) noexcept;
        bool TryBufptrs(FILE* fp, char*** a, char*** b, int** c, int& outResult) noexcept;
        bool TryLockFile(FILE* fp) noexcept;
        bool TryUnlockFile(FILE* fp) noexcept;

        StatsSnapshot GetStats() const;

        // Test helper: closes virtual streams, unmaps all views, and clears stats on teardown.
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
            HANDLE hFile = INVALID_HANDLE_VALUE;  // deduplicated Win32 handle (1 per unique file) for verify & fallback
            SRWLOCK ioLock = SRWLOCK_INIT;
        };

        // UCRT-backed tracked stream (legacy mode)
        struct Stream
        {
            const std::uint8_t* base = nullptr;
            long long size = 0;
            long long pos = 0;
            bool eof = false;
            bool handedOffDirect = false;  // CRT already holds exact post-read position/flags after mismatch
            SRWLOCK lock = SRWLOCK_INIT;
        };

        // Contiguous cacheline-sized virtual FILE* slot (BypassStreamCeiling=1)
        struct VirtualStream
        {
            Mapping* mapping = nullptr;         // 0..7
            const std::uint8_t* base = nullptr; // 8..15
            long long size = 0;                 // 16..23
            long long pos = 0;                  // 24..31
            SRWLOCK lock = SRWLOCK_INIT;        // 32..39
            std::int16_t pushback = -1;         // 40..41
            bool eof = false;                   // 42
            bool err = false;                   // 43
            std::atomic<bool> inUse{ false };   // 44
            std::uint8_t pad[19]{};             // 45..63
        };
        static_assert(sizeof(VirtualStream) == 64);

        static constexpr std::size_t kMaxVirtualStreams = 65536;
        static constexpr std::size_t kVirtualCommitChunkBytes = 65536;  // 1,024 slots per commit

        template <class CharT>
        bool IsReadOnlyBinaryImpl(const CharT* mode) const noexcept;

        void InitVirtualPool() noexcept;
        void ReleaseVirtualPool() noexcept;
        VirtualStream* AllocVirtualSlot() noexcept;
        void FreeVirtualSlot(VirtualStream* vs) noexcept;
        VirtualStream* AsVirtualStream(FILE* fp) const noexcept;

        // Opens/maps a Win32 handle into m_maps. Takes ownership of hFile when takeHandleOwnership is true
        // (closes hFile if already cached or on failure).
        bool ResolveOrMapWin32Handle(
            HANDLE hFile, bool takeHandleOwnership, Mapping*& outMapping, bool& outZeroByte) noexcept;
        bool ResolveOrMapByCrtFp(FILE* fp, Mapping*& outMapping) noexcept;
        VirtualOpenStatus FinishOpenVirtualHandle(HANDLE hFile, FILE*& outFp, int& outErrno) noexcept;

        static bool ReadFromMappingHandle(
            Mapping* mapping, long long offset, void* dst, std::uint64_t wantBytes, std::uint64_t& outGot) noexcept;
        bool VirtualReadBytesLocked(
            VirtualStream* vs, void* dst, std::uint64_t want, std::size_t itemSize,
            std::uint64_t& outBytesRead, bool& outTriggerIatTamper) noexcept;

        void TrackOpenCommon(FILE* fp, bool isPlugin, bool readOnlyBinary) noexcept;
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

        // Virtual stream pool state
        std::uintptr_t m_vpoolBase = 0;
        std::uintptr_t m_vpoolEnd = 0;
        std::atomic<std::size_t> m_vpoolCommittedBytes{ 0 };
        mutable SRWLOCK m_vpoolLock = SRWLOCK_INIT;
        std::size_t m_vpoolCommittedSlots = 0;
        std::size_t m_vpoolNextFresh = 0;
        std::vector<std::uint32_t> m_vpoolFreeList;
        std::atomic<bool> m_virtualOpensEnabled{ false };
        std::atomic<std::size_t> m_vopenCount{ 0 };
        std::atomic<std::size_t> m_vpeakOpen{ 0 };

        // Shared mapping cache + UCRT-tracked stream table
        mutable SRWLOCK m_table = SRWLOCK_INIT;
        std::unordered_map<FILE*, Stream*> m_streams;
        std::unordered_map<FileKey, std::unique_ptr<Mapping>, FileKeyHash> m_maps;
        std::atomic<bool> m_on{ false };
        std::atomic<std::size_t> m_trackedCount{ 0 };

        struct Counters
        {
            std::atomic<std::uint64_t> opens{ 0 };
            std::atomic<std::uint64_t> mappedOpens{ 0 };
            std::atomic<std::uint64_t> virtualOpens{ 0 };
            std::atomic<std::uint64_t> virtualFallbackReads{ 0 };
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
