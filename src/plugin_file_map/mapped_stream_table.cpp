#include "mapped_stream_table.h"

#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstring>
#include <cwctype>

namespace plo::pfm
{
    namespace
    {
        struct SrwSharedGuard
        {
            SRWLOCK* lock;
            explicit SrwSharedGuard(SRWLOCK& lk) noexcept : lock(&lk) { AcquireSRWLockShared(lock); }
            ~SrwSharedGuard() { if (lock) ReleaseSRWLockShared(lock); }
            void Release() noexcept { if (lock) { ReleaseSRWLockShared(lock); lock = nullptr; } }
            SrwSharedGuard(const SrwSharedGuard&) = delete;
            SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
        };

        struct SrwExclusiveGuard
        {
            SRWLOCK* lock;
            explicit SrwExclusiveGuard(SRWLOCK& lk) noexcept : lock(&lk) { AcquireSRWLockExclusive(lock); }
            ~SrwExclusiveGuard() { if (lock) ReleaseSRWLockExclusive(lock); }
            void Release() noexcept { if (lock) { ReleaseSRWLockExclusive(lock); lock = nullptr; } }
            SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
            SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
        };

        // Isolated from C++ stack unwinding so MSVC /EHsc permits SEH.
        bool SafeCopyMappedBytes(void* dst, const void* src, std::size_t len) noexcept
        {
            __try {
                if (len > 0) {
                    std::memcpy(dst, src, len);
                }
                return true;
            } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
                return false;
            }
        }

        // Returns 1 if equal, 0 if unequal, -1 on EXCEPTION_IN_PAGE_ERROR.
        int SafeCompareMappedBytes(const void* a, const void* b, std::size_t len) noexcept
        {
            __try {
                if (len == 0) return 1;
                return std::memcmp(a, b, len) == 0 ? 1 : 0;
            } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
                return -1;
            }
        }

        bool SafeReadMappedByte(const std::uint8_t* src, std::uint8_t& out) noexcept
        {
            __try {
                out = *src;
                return true;
            } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
                return false;
            }
        }

        bool CheckedAddI64(long long a, long long b, long long& out) noexcept
        {
            if ((b > 0 && a > LLONG_MAX - b) || (b < 0 && a < LLONG_MIN - b)) {
                return false;
            }
            out = a + b;
            return true;
        }

        std::atomic<std::uint64_t> g_globalStreamsGen{ 1 };

        struct TlsStreamSlot
        {
            const MappedStreamTable* table = nullptr;
            FILE* fp = nullptr;
            void* stream = nullptr;
            std::uint64_t gen = 0;
        };
        thread_local TlsStreamSlot t_streamCache{};
    }  // namespace

    int MappedStreamTable::MapWin32ErrorToErrno(DWORD err) noexcept
    {
        switch (err) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
            case ERROR_INVALID_DRIVE:
            case ERROR_BAD_NETPATH:
            case ERROR_BAD_NET_NAME:
            case ERROR_FILENAME_EXCED_RANGE:
                return ENOENT;
            case ERROR_TOO_MANY_OPEN_FILES:
                return EMFILE;
            case ERROR_ACCESS_DENIED:
            case ERROR_WRITE_PROTECT:
            case ERROR_SHARING_VIOLATION:
            case ERROR_LOCK_VIOLATION:
                return EACCES;
            case ERROR_NOT_ENOUGH_MEMORY:
            case ERROR_OUTOFMEMORY:
                return ENOMEM;
            case ERROR_INVALID_HANDLE:
                return EBADF;
            case ERROR_INVALID_PARAMETER:
            case ERROR_INVALID_NAME:
                return EINVAL;
            default:
                return EINVAL;
        }
    }

    void MappedStreamTable::InitVirtualPool() noexcept
    {
        SrwExclusiveGuard guard(m_vpoolLock);
        if (m_vpoolBase != 0) return;
        const std::size_t totalBytes = kMaxVirtualStreams * sizeof(VirtualStream);
        void* mem = VirtualAlloc(nullptr, totalBytes, MEM_RESERVE, PAGE_READWRITE);
        if (!mem) {
            EmitLog("[PluginFileMap] [warn] VirtualAlloc reserve (%zu bytes) failed (%lu); falling back to UCRT-backed mode",
                    totalBytes, GetLastError());
            return;
        }
        m_vpoolBase = reinterpret_cast<std::uintptr_t>(mem);
        m_vpoolEnd = m_vpoolBase + totalBytes;
        m_vpoolCommittedBytes.store(0, std::memory_order_release);
        m_vpoolCommittedSlots = 0;
        m_vpoolNextFresh = 0;
        m_vpoolFreeList.clear();
        m_vopenCount.store(0, std::memory_order_release);
        m_vpeakOpen.store(0, std::memory_order_release);
    }

    void MappedStreamTable::ReleaseVirtualPool() noexcept
    {
        SrwExclusiveGuard guard(m_vpoolLock);
        m_vpoolCommittedBytes.store(0, std::memory_order_release);
        if (m_vpoolBase != 0) {
            VirtualFree(reinterpret_cast<void*>(m_vpoolBase), 0, MEM_RELEASE);
            m_vpoolBase = 0;
            m_vpoolEnd = 0;
        }
        m_vpoolCommittedSlots = 0;
        m_vpoolNextFresh = 0;
        m_vpoolFreeList.clear();
        m_virtualOpensEnabled.store(false, std::memory_order_release);
        m_vopenCount.store(0, std::memory_order_release);
        m_vpeakOpen.store(0, std::memory_order_release);
    }

    bool MappedStreamTable::IsVirtualStream(const FILE* fp) const noexcept
    {
        if (!fp || m_vpoolBase == 0) return false;
        const std::size_t committed = m_vpoolCommittedBytes.load(std::memory_order_acquire);
        if (committed == 0) return false;
        const auto addr = reinterpret_cast<std::uintptr_t>(fp);
        return addr >= m_vpoolBase &&
               (addr - m_vpoolBase) < committed &&
               ((addr - m_vpoolBase) % sizeof(VirtualStream)) == 0;
    }

    MappedStreamTable::VirtualStream* MappedStreamTable::AsVirtualStream(FILE* fp) const noexcept
    {
        if (!IsVirtualStream(fp)) return nullptr;
        return reinterpret_cast<VirtualStream*>(fp);
    }

    MappedStreamTable::VirtualStream* MappedStreamTable::AllocVirtualSlot() noexcept
    {
        SrwExclusiveGuard guard(m_vpoolLock);
        if (m_vpoolBase == 0) return nullptr;

        std::size_t idx = 0;
        if (!m_vpoolFreeList.empty()) {
            idx = m_vpoolFreeList.back();
            m_vpoolFreeList.pop_back();
        } else {
            if (m_vpoolNextFresh >= kMaxVirtualStreams) return nullptr;
            if (m_vpoolNextFresh >= m_vpoolCommittedSlots) {
                const std::size_t slotsPerChunk = kVirtualCommitChunkBytes / sizeof(VirtualStream);
                const std::size_t remSlots = kMaxVirtualStreams - m_vpoolCommittedSlots;
                const std::size_t commitSlots = (remSlots < slotsPerChunk) ? remSlots : slotsPerChunk;
                void* chunkAddr = reinterpret_cast<void*>(m_vpoolBase + m_vpoolCommittedSlots * sizeof(VirtualStream));
                if (!VirtualAlloc(chunkAddr, commitSlots * sizeof(VirtualStream), MEM_COMMIT, PAGE_READWRITE)) {
                    return nullptr;
                }
                // Placement-construct each freshly committed VirtualStream slot so SRWLOCK/atomic are well-defined.
                auto* baseSlots = static_cast<VirtualStream*>(chunkAddr);
                for (std::size_t i = 0; i < commitSlots; ++i) {
                    new (&baseSlots[i]) VirtualStream();
                }
                m_vpoolCommittedSlots += commitSlots;
                m_vpoolCommittedBytes.store(m_vpoolCommittedSlots * sizeof(VirtualStream), std::memory_order_release);
            }
            idx = m_vpoolNextFresh++;
        }

        auto* vs = reinterpret_cast<VirtualStream*>(m_vpoolBase + idx * sizeof(VirtualStream));
        const std::size_t openNow = m_vopenCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        std::size_t peak = m_vpeakOpen.load(std::memory_order_relaxed);
        while (openNow > peak && !m_vpeakOpen.compare_exchange_weak(peak, openNow, std::memory_order_relaxed)) {
        }
        return vs;
    }

    void MappedStreamTable::FreeVirtualSlot(VirtualStream* vs) noexcept
    {
        if (!vs || m_vpoolBase == 0) return;
        const auto addr = reinterpret_cast<std::uintptr_t>(vs);
        if (addr < m_vpoolBase || addr >= m_vpoolEnd) return;
        const auto idx = static_cast<std::uint32_t>((addr - m_vpoolBase) / sizeof(VirtualStream));

        SrwExclusiveGuard guard(m_vpoolLock);
        m_vopenCount.fetch_sub(1, std::memory_order_acq_rel);
        try {
            m_vpoolFreeList.push_back(idx);
        } catch (...) {
            // If free-list growth throws OOM, slot stays leaked safely (inUse is already false).
        }
    }

    MappedStreamTable::Stream* MappedStreamTable::FindStreamSharedLocked(FILE* fp) const noexcept
    {
        const std::uint64_t gen = g_globalStreamsGen.load(std::memory_order_acquire);
        if (t_streamCache.table == this && t_streamCache.gen == gen && t_streamCache.fp == fp) {
            return static_cast<Stream*>(t_streamCache.stream);
        }
        auto it = m_streams.find(fp);
        if (it == m_streams.end()) return nullptr;
        t_streamCache = { this, fp, it->second, gen };
        return it->second;
    }

    MappedStreamTable::~MappedStreamTable()
    {
        {
            SrwExclusiveGuard tblGuard(m_table);
            for (auto& [fp, stream] : m_streams) {
                delete stream;
            }
            m_streams.clear();
            g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
            m_trackedCount.store(0, std::memory_order_release);
            for (auto& [key, mapPtr] : m_maps) {
                if (mapPtr) {
                    if (mapPtr->base) UnmapViewOfFile(mapPtr->base);
                    if (mapPtr->hFile != INVALID_HANDLE_VALUE) CloseHandle(mapPtr->hFile);
                }
            }
            m_maps.clear();
        }
        ReleaseVirtualPool();
    }

    void MappedStreamTable::ResetForTests()
    {
        m_on.store(false, std::memory_order_release);
        (void)CloseAllVirtual();
        ReleaseVirtualPool();
        {
            SrwExclusiveGuard tblGuard(m_table);
            for (auto& [fp, stream] : m_streams) {
                delete stream;
            }
            m_streams.clear();
            g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
            m_trackedCount.store(0, std::memory_order_release);
            for (auto& [key, mapPtr] : m_maps) {
                if (mapPtr) {
                    if (mapPtr->base) UnmapViewOfFile(mapPtr->base);
                    if (mapPtr->hFile != INVALID_HANDLE_VALUE) CloseHandle(mapPtr->hFile);
                }
            }
            m_maps.clear();
        }
        m_stats.opens.store(0);
        m_stats.mappedOpens.store(0);
        m_stats.virtualOpens.store(0);
        m_stats.virtualFallbackReads.store(0);
        m_stats.notBinary.store(0);
        m_stats.zeroByteFiles.store(0);
        m_stats.mapFailed.store(0);
        m_stats.reads.store(0);
        m_stats.readBytes.store(0);
        m_stats.seeks.store(0);
        m_stats.checks.store(0);
        m_stats.mismatches.store(0);
        m_stats.pageErrors.store(0);
        m_stats.iatTamperDetected.store(0);
        m_stats.handedBack.store(0);
        m_stats.files.store(0);
        m_stats.fileBytes.store(0);
    }

    void MappedStreamTable::Configure(
        const RealStdio& crt, const Config& cfg, LogFn logFn, IatCheckFn iatCheckFn, IatTamperFn onIatTamperFn)
    {
        m_crt = crt;
        m_cfg = cfg;
        if (m_cfg.compareFirst < 0) m_cfg.compareFirst = 0;
        if (m_cfg.sampleEvery < 0) m_cfg.sampleEvery = 0;
        if (m_cfg.sampleEvery > 0) {
            const auto s = static_cast<std::uint64_t>(m_cfg.sampleEvery);
            m_samplePow2 = (s & (s - 1ull)) == 0ull;
            m_sampleMask = s - 1ull;
        } else {
            m_samplePow2 = false;
            m_sampleMask = 0;
        }
        m_logFn = std::move(logFn);
        m_iatCheckFn = std::move(iatCheckFn);
        m_onIatTamperFn = std::move(onIatTamperFn);

        if (m_cfg.bypassStreamCeiling) {
            InitVirtualPool();
        }
    }

    void MappedStreamTable::EmitLog(const char* fmt, ...) const noexcept
    {
        if (!m_logFn) return;
        try {
            char buf[1024]{};
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            m_logFn(buf);
        } catch (...) {
        }
    }

    void MappedStreamTable::SetHostErrno(int code) const noexcept
    {
        if (m_crt.ucrt_errno) {
            if (int* ep = m_crt.ucrt_errno()) {
                *ep = code;
                return;
            }
        }
        _set_errno(code);
    }

    bool MappedStreamTable::IsPluginName(const wchar_t* name) noexcept
    {
        if (!name) return false;
        const std::size_t n = std::wcslen(name);
        if (n < 5) return false;
        const wchar_t* ext = name + n - 4;
        return _wcsicmp(ext, L".esp") == 0 || _wcsicmp(ext, L".esm") == 0 || _wcsicmp(ext, L".esl") == 0;
    }

    bool MappedStreamTable::IsPluginNameAnsi(const char* name) noexcept
    {
        if (!name) return false;
        const std::size_t n = std::strlen(name);
        if (n < 5) return false;
        const char* ext = name + n - 4;
        return _stricmp(ext, ".esp") == 0 || _stricmp(ext, ".esm") == 0 || _stricmp(ext, ".esl") == 0;
    }

    template <class CharT>
    bool MappedStreamTable::IsReadOnlyBinaryImpl(const CharT* mode) const noexcept
    {
        if (!mode || mode[0] != 'r') return false;
        bool b = false;
        bool t = false;
        for (const CharT* p = mode + 1; *p; ++p) {
            if (*p == 'b') b = true;
            else if (*p == 't') t = true;
            // Decline writable, delete-on-close ('D'), temporary ('T'), or ccs= encoding translation modes.
            else if (*p == '+' || *p == 'w' || *p == 'a' || *p == ',' || *p == 'D' || *p == 'T') return false;
        }
        if (t) return false;
        if (b) return true;
        int fm = 0;
        return m_crt.get_fmode && m_crt.get_fmode(&fm) == 0 && fm == 0x8000;  // _O_BINARY
    }

    bool MappedStreamTable::IsReadOnlyBinary(const char* mode) const noexcept
    {
        return IsReadOnlyBinaryImpl(mode);
    }

    bool MappedStreamTable::IsReadOnlyBinary(const wchar_t* mode) const noexcept
    {
        return IsReadOnlyBinaryImpl(mode);
    }

    bool MappedStreamTable::ResolveOrMapWin32Handle(
        HANDLE hFile, bool takeHandleOwnership, Mapping*& outMapping, bool& outZeroByte) noexcept
    {
        outMapping = nullptr;
        outZeroByte = false;
        auto releaseIfOwned = [&]() noexcept {
            if (takeHandleOwnership && hFile != INVALID_HANDLE_VALUE) {
                CloseHandle(hFile);
                hFile = INVALID_HANDLE_VALUE;
            }
        };

        if (hFile == INVALID_HANDLE_VALUE || hFile == nullptr) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        LARGE_INTEGER liSize{};
        if (!GetFileSizeEx(hFile, &liSize)) {
            releaseIfOwned();
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const long long fileSize = liSize.QuadPart;
        if (fileSize <= 0) {
            releaseIfOwned();
            outZeroByte = true;
            m_stats.zeroByteFiles.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        FileKey key{};
        key.fileSize = fileSize;
        FILE_ID_INFO idInfo{};
        if (GetFileInformationByHandleEx(hFile, FileIdInfo, &idInfo, sizeof(idInfo))) {
            key.volumeSerial = idInfo.VolumeSerialNumber;
            std::memcpy(&key.fileIdLow, idInfo.FileId.Identifier, 8);
            std::memcpy(&key.fileIdHigh, idInfo.FileId.Identifier + 8, 8);
        } else {
            BY_HANDLE_FILE_INFORMATION fi{};
            if (!GetFileInformationByHandle(hFile, &fi) ||
                (fi.nFileIndexHigh == 0 && fi.nFileIndexLow == 0)) {
                releaseIfOwned();
                m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            key.volumeSerial = fi.dwVolumeSerialNumber;
            key.fileIdLow =
                (static_cast<std::uint64_t>(fi.nFileIndexHigh) << 32) | static_cast<std::uint64_t>(fi.nFileIndexLow);
            key.fileIdHigh = 0;
        }

        // Fast path: check cache under shared lock.
        {
            SrwSharedGuard tblGuard(m_table);
            if (auto it = m_maps.find(key); it != m_maps.end() && it->second && it->second->base != nullptr) {
                // If an existing UCRT-mode mapping lacked a deduplicated handle, upgrade it under exclusive lock below.
                if (!takeHandleOwnership || it->second->hFile != INVALID_HANDLE_VALUE) {
                    releaseIfOwned();
                    outMapping = it->second.get();
                    return true;
                }
            }
        }

        // Cache miss (or handle upgrade): create read-only mapping OUTSIDE m_table lock.
        HANDLE sec = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!sec) {
            releaseIfOwned();
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        void* view = MapViewOfFile(sec, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(sec);
        if (!view) {
            releaseIfOwned();
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        try {
            auto created = std::make_unique<Mapping>();
            created->base = static_cast<const std::uint8_t*>(view);
            created->size = fileSize;
            created->hFile = takeHandleOwnership ? hFile : INVALID_HANDLE_VALUE;

            SrwExclusiveGuard tblGuard(m_table);
            auto [it, inserted] = m_maps.try_emplace(key, std::move(created));
            if (!inserted) {
                UnmapViewOfFile(view);
                if (takeHandleOwnership) {
                    if (it->second->hFile == INVALID_HANDLE_VALUE) {
                        it->second->hFile = hFile;
                    } else {
                        CloseHandle(hFile);
                    }
                }
                outMapping = it->second.get();
                return true;
            }
            m_stats.files.fetch_add(1, std::memory_order_relaxed);
            m_stats.fileBytes.fetch_add(static_cast<std::uint64_t>(fileSize), std::memory_order_relaxed);
            outMapping = it->second.get();
            return true;
        } catch (...) {
            UnmapViewOfFile(view);
            releaseIfOwned();
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    bool MappedStreamTable::ResolveOrMapByCrtFp(FILE* fp, Mapping*& outMapping) noexcept
    {
        if (!fp || !m_crt.fileno || !m_crt.get_osfhandle) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const int fd = m_crt.fileno(fp);
        if (fd < 0) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const std::intptr_t osf = m_crt.get_osfhandle(fd);
        if (osf == -1 || osf == 0) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        bool ignoredZero = false;
        return ResolveOrMapWin32Handle(reinterpret_cast<HANDLE>(osf), false, outMapping, ignoredZero);
    }

    VirtualOpenStatus MappedStreamTable::FinishOpenVirtualHandle(HANDLE hFile, FILE*& outFp, int& outErrno) noexcept
    {
        outFp = nullptr;
        outErrno = 0;

        if (GetFileType(hFile) != FILE_TYPE_DISK) {
            CloseHandle(hFile);
            return VirtualOpenStatus::FallbackToCrt;
        }

        Mapping* mapping = nullptr;
        bool isZeroByte = false;
        const bool mapped = ResolveOrMapWin32Handle(hFile, true, mapping, isZeroByte);
        if (!mapped && !isZeroByte) {
            return VirtualOpenStatus::FallbackToCrt;
        }

        VirtualStream* vs = AllocVirtualSlot();
        if (!vs) {
            EmitLog("[PluginFileMap] [warn] virtual stream pool exhausted (%zu slots); falling back to UCRT",
                    kMaxVirtualStreams);
            return VirtualOpenStatus::FallbackToCrt;
        }

        {
            SrwExclusiveGuard streamGuard(vs->lock);
            vs->mapping = mapped ? mapping : nullptr;
            vs->base = mapped ? mapping->base : nullptr;
            vs->size = mapped ? mapping->size : 0;
            vs->pos = 0;
            vs->pushback = -1;
            vs->eof = false;
            vs->err = false;
            vs->inUse.store(true, std::memory_order_release);
        }

        m_stats.opens.fetch_add(1, std::memory_order_relaxed);
        m_stats.mappedOpens.fetch_add(1, std::memory_order_relaxed);
        m_stats.virtualOpens.fetch_add(1, std::memory_order_relaxed);
        outFp = reinterpret_cast<FILE*>(vs);
        return VirtualOpenStatus::Opened;
    }

    VirtualOpenStatus MappedStreamTable::TryOpenVirtualAnsi(
        const char* name, const char* mode, DWORD shareMode, FILE*& outFp, int& outErrno) noexcept
    {
        outFp = nullptr;
        outErrno = 0;
        if (!m_cfg.bypassStreamCeiling || m_vpoolBase == 0 || !m_virtualOpensEnabled.load(std::memory_order_acquire)) {
            return VirtualOpenStatus::FallbackToCrt;
        }
        if (!name || !IsPluginNameAnsi(name)) return VirtualOpenStatus::FallbackToCrt;
        if (!IsReadOnlyBinary(mode)) {
            m_stats.notBinary.fetch_add(1, std::memory_order_relaxed);
            return VirtualOpenStatus::FallbackToCrt;
        }

        // Check if path contains non-ASCII bytes (e.g. UTF-8 locale under setlocale(".UTF8")).
        bool pureAscii = true;
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p; ++p) {
            if (*p >= 0x80u) {
                pureAscii = false;
                break;
            }
        }

        HANDLE hFile = CreateFileA(
            name, GENERIC_READ, shareMode, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            const DWORD winErr = GetLastError();
            if (!pureAscii) {
                // Retry as UTF-8 in case an SKSE plugin enabled CRT UTF-8 locale; if still missing, defer to UCRT.
                const int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, nullptr, 0);
                if (wlen > 0) {
                    std::vector<wchar_t> wbuf(static_cast<std::size_t>(wlen));
                    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wbuf.data(), wlen) > 0) {
                        hFile = CreateFileW(
                            wbuf.data(), GENERIC_READ, shareMode, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    }
                }
                if (hFile == INVALID_HANDLE_VALUE) {
                    return VirtualOpenStatus::FallbackToCrt;
                }
            } else {
                outErrno = MapWin32ErrorToErrno(winErr);
                SetHostErrno(outErrno);
                return VirtualOpenStatus::Error;
            }
        }
        return FinishOpenVirtualHandle(hFile, outFp, outErrno);
    }

    VirtualOpenStatus MappedStreamTable::TryOpenVirtualWide(
        const wchar_t* name, const wchar_t* mode, DWORD shareMode, FILE*& outFp, int& outErrno) noexcept
    {
        outFp = nullptr;
        outErrno = 0;
        if (!m_cfg.bypassStreamCeiling || m_vpoolBase == 0 || !m_virtualOpensEnabled.load(std::memory_order_acquire)) {
            return VirtualOpenStatus::FallbackToCrt;
        }
        if (!name || !IsPluginName(name)) return VirtualOpenStatus::FallbackToCrt;
        if (!IsReadOnlyBinary(mode)) {
            m_stats.notBinary.fetch_add(1, std::memory_order_relaxed);
            return VirtualOpenStatus::FallbackToCrt;
        }

        HANDLE hFile = CreateFileW(
            name, GENERIC_READ, shareMode, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            outErrno = MapWin32ErrorToErrno(GetLastError());
            SetHostErrno(outErrno);
            return VirtualOpenStatus::Error;
        }
        return FinishOpenVirtualHandle(hFile, outFp, outErrno);
    }

    bool MappedStreamTable::TryCloseVirtual(FILE* fp, int& outResult) noexcept
    {
        VirtualStream* vs = AsVirtualStream(fp);
        if (!vs) return false;
        {
            SrwExclusiveGuard streamGuard(vs->lock);
            if (!vs->inUse.exchange(false, std::memory_order_acq_rel)) {
                outResult = EOF;
                return true;
            }
            vs->mapping = nullptr;
            vs->base = nullptr;
            vs->size = 0;
            vs->pos = 0;
            vs->pushback = -1;
            vs->eof = false;
            vs->err = false;
        }
        FreeVirtualSlot(vs);
        outResult = 0;
        return true;
    }

    int MappedStreamTable::CloseAllVirtual() noexcept
    {
        if (m_vpoolBase == 0 || m_vopenCount.load(std::memory_order_acquire) == 0) return 0;
        std::size_t committed = 0;
        {
            SrwSharedGuard guard(m_vpoolLock);
            committed = m_vpoolCommittedSlots;
        }
        int closed = 0;
        auto* slots = reinterpret_cast<VirtualStream*>(m_vpoolBase);
        for (std::size_t i = 0; i < committed; ++i) {
            VirtualStream* vs = &slots[i];
            if (!vs->inUse.load(std::memory_order_acquire)) continue;
            bool didClose = false;
            {
                SrwExclusiveGuard streamGuard(vs->lock);
                if (vs->inUse.exchange(false, std::memory_order_acq_rel)) {
                    vs->mapping = nullptr;
                    vs->base = nullptr;
                    vs->size = 0;
                    vs->pos = 0;
                    vs->pushback = -1;
                    vs->eof = false;
                    vs->err = false;
                    didClose = true;
                }
            }
            if (didClose) {
                FreeVirtualSlot(vs);
                ++closed;
            }
        }
        return closed;
    }

    bool MappedStreamTable::ReadFromMappingHandle(
        Mapping* mapping, long long offset, void* dst, std::uint64_t wantBytes, std::uint64_t& outGot) noexcept
    {
        outGot = 0;
        if (!mapping || mapping->hFile == INVALID_HANDLE_VALUE) return false;
        if (wantBytes == 0) return true;

        SrwExclusiveGuard ioGuard(mapping->ioLock);
        LARGE_INTEGER li{};
        li.QuadPart = offset;
        if (!SetFilePointerEx(mapping->hFile, li, nullptr, FILE_BEGIN)) {
            return false;
        }
        auto* out = static_cast<std::uint8_t*>(dst);
        std::uint64_t rem = wantBytes;
        while (rem > 0) {
            const DWORD chunk = (rem > 0x7FFF0000ull) ? 0x7FFF0000u : static_cast<DWORD>(rem);
            DWORD got = 0;
            if (!ReadFile(mapping->hFile, out, chunk, &got, nullptr)) {
                return false;
            }
            out += got;
            outGot += got;
            rem -= got;
            if (got < chunk) break;  // EOF reached
        }
        return true;
    }

    bool MappedStreamTable::VirtualReadBytesLocked(
        VirtualStream* vs, void* dst, std::uint64_t want, std::size_t itemSize,
        std::uint64_t& outBytesRead, bool& outTriggerIatTamper) noexcept
    {
        outBytesRead = 0;
        outTriggerIatTamper = false;
        if (want == 0) return true;

        auto* out = static_cast<std::uint8_t*>(dst);
        std::uint64_t done = 0;
        if (vs->pushback >= 0) {
            out[0] = static_cast<std::uint8_t>(vs->pushback);
            vs->pushback = -1;
            done = 1;
            if (done == want) {
                outBytesRead = 1;
                return true;
            }
        }

        const std::uint64_t remWant = want - done;
        const long long start = vs->pos;
        const std::uint64_t avail =
            (start >= 0 && start < vs->size) ? static_cast<std::uint64_t>(vs->size - start) : 0;
        const std::uint64_t n = remWant < avail ? remWant : avail;

        const std::uint64_t k = m_stats.reads.fetch_add(1, std::memory_order_relaxed);
        const bool active = m_on.load(std::memory_order_acquire);

        if (!active || vs->base == nullptr) {
            // Degraded / 0-byte mode: serve directly from deduplicated Win32 handle (never touch UCRT!).
            if (vs->size == 0 || !vs->mapping) {
                vs->eof = true;
                outBytesRead = done;
                return true;
            }
            std::uint64_t got = 0;
            m_stats.virtualFallbackReads.fetch_add(1, std::memory_order_relaxed);
            if (!ReadFromMappingHandle(vs->mapping, start, out + done, remWant, got)) {
                vs->err = true;
                SetHostErrno(EIO);
                outBytesRead = done;
                return true;
            }
            vs->pos = start + static_cast<long long>(got);
            if (got < remWant) vs->eof = true;
            m_stats.readBytes.fetch_add(got, std::memory_order_relaxed);
            outBytesRead = done + got;
            return true;
        }

        const bool shouldCheck =
            (k < static_cast<std::uint64_t>(m_cfg.compareFirst) ||
             (m_cfg.sampleEvery > 0 &&
              (m_samplePow2 ? ((k & m_sampleMask) == 0ull)
                            : ((k % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0ull))));

        if (shouldCheck && m_iatCheckFn && !m_iatCheckFn()) {
            m_stats.iatTamperDetected.fetch_add(1, std::memory_order_relaxed);
            m_on.store(false, std::memory_order_release);
            m_virtualOpensEnabled.store(false, std::memory_order_release);
            outTriggerIatTamper = true;
            std::uint64_t got = 0;
            m_stats.virtualFallbackReads.fetch_add(1, std::memory_order_relaxed);
            if (vs->mapping && ReadFromMappingHandle(vs->mapping, start, out + done, remWant, got)) {
                vs->pos = start + static_cast<long long>(got);
                if (got < remWant) vs->eof = true;
                m_stats.readBytes.fetch_add(got, std::memory_order_relaxed);
                outBytesRead = done + got;
            } else {
                vs->err = true;
                SetHostErrno(EIO);
                outBytesRead = done;
            }
            return true;
        }

        if (shouldCheck && vs->mapping && vs->mapping->hFile != INVALID_HANDLE_VALUE) {
            // Single-read verified path: read directly from Win32 handle into caller buffer, compare against mapping.
            m_stats.checks.fetch_add(1, std::memory_order_relaxed);
            std::uint64_t realGot = 0;
            if (!ReadFromMappingHandle(vs->mapping, start, out + done, remWant, realGot)) {
                m_stats.mismatches.fetch_add(1, std::memory_order_relaxed);
                m_on.store(false, std::memory_order_release);
                vs->err = true;
                SetHostErrno(EIO);
                EmitLog("[PluginFileMap] MISMATCH at virtual read %llu: verification ReadFile at offset %lld failed; "
                        "switching virtual streams to ReadFile fallback",
                        static_cast<unsigned long long>(k), start);
                outBytesRead = done;
                return true;
            }
            const int cmp = (n == 0) ? 1 : SafeCompareMappedBytes(out + done, vs->base + start, static_cast<std::size_t>(n));
            if (cmp < 0) {
                m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                m_on.store(false, std::memory_order_release);
                EmitLog("[PluginFileMap] IN_PAGE_ERROR during virtual verification at offset %lld; "
                        "returning authentic ReadFile data and switching to ReadFile fallback", start);
            } else if (realGot != n || cmp == 0) {
                m_stats.mismatches.fetch_add(1, std::memory_order_relaxed);
                m_on.store(false, std::memory_order_release);
                EmitLog("[PluginFileMap] MISMATCH at virtual read %llu: offset %lld, %llu bytes wanted (itemSize %zu), "
                        "mapped expected %llu bytes, Win32 gave %llu; returning ReadFile data and disabling mapping",
                        static_cast<unsigned long long>(k), start, static_cast<unsigned long long>(remWant),
                        itemSize, static_cast<unsigned long long>(n), static_cast<unsigned long long>(realGot));
            }
            vs->pos = start + static_cast<long long>(realGot);
            if (realGot < remWant) vs->eof = true;
            m_stats.readBytes.fetch_add(realGot, std::memory_order_relaxed);
            outBytesRead = done + realGot;
            return true;
        }

        // Fast unchecked mapped path (never form base + start when n == 0).
        if (n > 0 && !SafeCopyMappedBytes(out + done, vs->base + start, static_cast<std::size_t>(n))) {
            m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
            m_on.store(false, std::memory_order_release);
            EmitLog("[PluginFileMap] IN_PAGE_ERROR on virtual stream at offset %lld (%llu bytes wanted); "
                    "switching to ReadFile fallback", start, static_cast<unsigned long long>(remWant));
            std::uint64_t got = 0;
            m_stats.virtualFallbackReads.fetch_add(1, std::memory_order_relaxed);
            if (vs->mapping && ReadFromMappingHandle(vs->mapping, start, out + done, remWant, got)) {
                vs->pos = start + static_cast<long long>(got);
                if (got < remWant) vs->eof = true;
                m_stats.readBytes.fetch_add(got, std::memory_order_relaxed);
                outBytesRead = done + got;
            } else {
                vs->err = true;
                SetHostErrno(EIO);
                outBytesRead = done;
            }
            return true;
        }

        vs->pos = start + static_cast<long long>(n);
        if (n < remWant) vs->eof = true;
        m_stats.readBytes.fetch_add(n, std::memory_order_relaxed);
        outBytesRead = done + n;
        return true;
    }

    void MappedStreamTable::TrackOpenCommon(FILE* fp, bool isPlugin, bool readOnlyBinary) noexcept
    {
        m_stats.opens.fetch_add(1, std::memory_order_relaxed);
        if (!fp || IsVirtualStream(fp)) return;

        // Unconditionally wipe any stale entry for a recycled FILE* BEFORE deciding whether to track the new open.
        if (m_trackedCount.load(std::memory_order_acquire) > 0) {
            UntrackClose(fp);
        }

        if (!m_on.load(std::memory_order_acquire) || !isPlugin) return;
        if (!readOnlyBinary) {
            m_stats.notBinary.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        Mapping* mapping = nullptr;
        if (!ResolveOrMapByCrtFp(fp, mapping) || !mapping) return;

        if (!m_on.load(std::memory_order_acquire)) return;

        try {
            auto s = std::make_unique<Stream>(Stream{ mapping->base, mapping->size, 0, false, false, SRWLOCK_INIT });
            SrwExclusiveGuard tblGuard(m_table);
            if (!m_on.load(std::memory_order_acquire)) {
                return;
            }
            auto [it, fresh] = m_streams.emplace(fp, s.get());
            Stream* raw = s.release();
            if (fresh) {
                m_trackedCount.fetch_add(1, std::memory_order_release);
            } else {
                delete it->second;
                it->second = raw;
            }
            g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
            m_stats.mappedOpens.fetch_add(1, std::memory_order_relaxed);
        } catch (...) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void MappedStreamTable::TrackOpen(FILE* fp, const wchar_t* name, bool readOnlyBinary) noexcept
    {
        TrackOpenCommon(fp, IsPluginName(name), readOnlyBinary);
    }

    void MappedStreamTable::TrackOpenAnsi(FILE* fp, const char* name, const char* mode) noexcept
    {
        TrackOpenCommon(fp, IsPluginNameAnsi(name), IsReadOnlyBinary(mode));
    }

    void MappedStreamTable::UntrackClose(FILE* fp) noexcept
    {
        if (!fp || IsVirtualStream(fp) || m_trackedCount.load(std::memory_order_acquire) == 0) return;
        {
            SrwSharedGuard probe(m_table);
            if (m_streams.find(fp) == m_streams.end()) return;
        }
        SrwExclusiveGuard tblGuard(m_table);
        if (auto it = m_streams.find(fp); it != m_streams.end()) {
            Stream* s = it->second;
            m_streams.erase(it);
            g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
            m_trackedCount.fetch_sub(1, std::memory_order_release);
            delete s;
        }
    }

    void MappedStreamTable::UntrackAll() noexcept
    {
        if (m_trackedCount.load(std::memory_order_acquire) == 0) return;
        SrwExclusiveGuard tblGuard(m_table);
        for (auto& [fp, s] : m_streams) {
            delete s;
        }
        m_streams.clear();
        g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
        m_trackedCount.store(0, std::memory_order_release);
    }

    bool MappedStreamTable::SyncCrtFromStreamLocked(FILE* fp, const Stream* s) const noexcept
    {
        if (!fp || !s || s->handedOffDirect) return true;
        if (m_crt.clearerr) {
            m_crt.clearerr(fp);
        }
        if (m_crt.fseeki64) {
            const int rc = m_crt.fseeki64(fp, s->pos, SEEK_SET);
            if (rc != 0) {
                EmitLog("[PluginFileMap] [warn] HandBack fseeki64(%lld) failed (rc=%d)", s->pos, rc);
                return false;
            }
        }
        if (s->eof && s->pos >= s->size && m_crt.fread) {
            unsigned char probe = 0;
            (void)m_crt.fread(&probe, 1, 1, fp);
        }
        return true;
    }

    bool MappedStreamTable::HandBack(FILE* fp, bool* outWasEof, bool* outSyncFailed) noexcept
    {
        if (outWasEof) *outWasEof = false;
        if (outSyncFailed) *outSyncFailed = false;
        if (!fp || IsVirtualStream(fp) || m_trackedCount.load(std::memory_order_acquire) == 0) return false;

        {
            SrwSharedGuard probe(m_table);
            if (m_streams.find(fp) == m_streams.end()) return false;
        }

        SrwExclusiveGuard tblGuard(m_table);
        auto it = m_streams.find(fp);
        if (it == m_streams.end()) return false;
        Stream* s = it->second;
        bool syncOk = true;
        {
            SrwExclusiveGuard streamGuard(s->lock);
            if (outWasEof) *outWasEof = s->eof;
            syncOk = SyncCrtFromStreamLocked(fp, s);
        }
        if (outSyncFailed) *outSyncFailed = !syncOk;
        m_streams.erase(it);
        g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
        m_trackedCount.fetch_sub(1, std::memory_order_release);
        delete s;
        m_stats.handedBack.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void MappedStreamTable::HandBackAll() noexcept
    {
        if (m_trackedCount.load(std::memory_order_acquire) == 0) return;
        SrwExclusiveGuard tblGuard(m_table);
        for (auto& [fp, s] : m_streams) {
            {
                SrwExclusiveGuard streamGuard(s->lock);
                (void)SyncCrtFromStreamLocked(fp, s);
            }
            delete s;
            m_stats.handedBack.fetch_add(1, std::memory_order_relaxed);
        }
        m_streams.clear();
        g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
        m_trackedCount.store(0, std::memory_order_release);
    }

    void MappedStreamTable::EraseStreamAfterDirectHandoff(FILE* fp, Stream* expectedStream) noexcept
    {
        SrwExclusiveGuard tblGuard(m_table);
        auto it = m_streams.find(fp);
        if (it != m_streams.end() && it->second == expectedStream) {
            m_streams.erase(it);
            g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
            m_trackedCount.fetch_sub(1, std::memory_order_release);
            delete expectedStream;
            m_stats.handedBack.fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool MappedStreamTable::IsTrackedAtStart(FILE* fp) noexcept
    {
        if (!fp) return false;
        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwSharedGuard guard(vs->lock);
            return vs->pos == 0 && !vs->eof && vs->pushback < 0;
        }
        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        SrwSharedGuard tblGuard(m_table);
        auto it = m_streams.find(fp);
        if (it == m_streams.end()) return false;
        Stream* s = it->second;
        SrwSharedGuard streamGuard(s->lock);
        return s->pos == 0 && !s->eof && !s->handedOffDirect;
    }

    bool MappedStreamTable::TryFread(void* buf, std::size_t size, std::size_t count, FILE* fp, std::size_t& outItems) noexcept
    {
        if (!fp) return false;

        // O(1) lock-free virtual stream fast path (NEVER returns false to UCRT).
        if (VirtualStream* vs = AsVirtualStream(fp)) {
            if (size == 0 || count == 0) {
                outItems = 0;
                return true;
            }
            if (!buf || size > (UINT64_MAX / count)) {
                SetHostErrno(EINVAL);
                outItems = 0;
                return true;
            }
            const std::uint64_t want = static_cast<std::uint64_t>(size) * static_cast<std::uint64_t>(count);
            std::uint64_t gotBytes = 0;
            bool triggerTamper = false;
            {
                SrwExclusiveGuard streamGuard(vs->lock);
                if (!vs->inUse.load(std::memory_order_acquire)) {
                    SetHostErrno(EBADF);
                    outItems = 0;
                    return true;
                }
                VirtualReadBytesLocked(vs, buf, want, size, gotBytes, triggerTamper);
            }
            if (triggerTamper) {
                HandBackAll();
                if (m_onIatTamperFn) {
                    try {
                        m_onIatTamperFn();
                    } catch (...) {
                    }
                }
            }
            outItems = static_cast<std::size_t>(gotBytes / size);
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outItems = 0;
                return true;
            }
            return false;
        }

        if (size == 0 || count == 0) {
            SrwSharedGuard tblGuard(m_table);
            if (!FindStreamSharedLocked(fp)) return false;
            outItems = 0;
            return true;
        }
        if (!buf || size > (UINT64_MAX / count)) {
            HandBack(fp);
            return false;
        }

        const std::uint64_t want = static_cast<std::uint64_t>(size) * static_cast<std::uint64_t>(count);

        bool needDirectErase = false;
        bool needHandBackFallback = false;
        bool needHandBackAll = false;
        bool needCheckedSeekError = false;
        Stream* directEraseTarget = nullptr;

        {
            SrwSharedGuard tblGuard(m_table);
            Stream* s = FindStreamSharedLocked(fp);
            if (!s) return false;

            SrwExclusiveGuard streamGuard(s->lock);
            if (s->handedOffDirect || !m_on.load(std::memory_order_acquire)) {
                needHandBackFallback = true;
            } else {
                const long long start = s->pos;
                const std::uint64_t avail =
                    (start >= 0 && start < s->size) ? static_cast<std::uint64_t>(s->size - start) : 0;
                const std::uint64_t n = want < avail ? want : avail;
                const std::size_t expectedItems = static_cast<std::size_t>(n / size);
                const std::uint64_t k = m_stats.reads.fetch_add(1, std::memory_order_relaxed);

                const bool shouldCheck =
                    (k < static_cast<std::uint64_t>(m_cfg.compareFirst) ||
                     (m_cfg.sampleEvery > 0 &&
                      (m_samplePow2 ? ((k & m_sampleMask) == 0ull)
                                    : ((k % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0ull))));

                if (shouldCheck && m_iatCheckFn && !m_iatCheckFn()) {
                    m_stats.iatTamperDetected.fetch_add(1, std::memory_order_relaxed);
                    m_on.store(false, std::memory_order_release);
                    needHandBackAll = true;
                } else if (shouldCheck && m_crt.fseeki64 && m_crt.fread) {
                    m_stats.checks.fetch_add(1, std::memory_order_relaxed);
                    if (m_crt.clearerr) m_crt.clearerr(fp);
                    const int seekRc = m_crt.fseeki64(fp, start, SEEK_SET);
                    if (seekRc != 0) {
                        m_stats.mismatches.fetch_add(1, std::memory_order_relaxed);
                        m_on.store(false, std::memory_order_release);
                        s->handedOffDirect = true;
                        directEraseTarget = s;
                        needCheckedSeekError = true;
                        EmitLog("[PluginFileMap] MISMATCH at read %llu: verification fseeki64(%lld) failed (rc=%d); "
                                "disabling mapping and returning read error without stale-offset fallback",
                                static_cast<unsigned long long>(k), start, seekRc);
                    } else {
                        const std::size_t real = m_crt.fread(buf, size, count, fp);
                        const int cmp = (n == 0) ? 1 : SafeCompareMappedBytes(buf, s->base + start, static_cast<std::size_t>(n));
                        if (cmp < 0) {
                            m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                            m_on.store(false, std::memory_order_release);
                            s->handedOffDirect = true;
                            directEraseTarget = s;
                            needDirectErase = true;
                            outItems = real;
                            EmitLog("[PluginFileMap] IN_PAGE_ERROR during verification at offset %lld; "
                                    "returning authentic UCRT data and disabling mapping", start);
                        } else if (real != expectedItems || cmp == 0) {
                            m_stats.mismatches.fetch_add(1, std::memory_order_relaxed);
                            m_on.store(false, std::memory_order_release);
                            s->handedOffDirect = true;
                            directEraseTarget = s;
                            needDirectErase = true;
                            outItems = real;
                            EmitLog("[PluginFileMap] MISMATCH at read %llu: offset %lld, %llu bytes wanted, "
                                    "mapped expected %zu items, C runtime gave %zu; returning UCRT data and disabling mapping",
                                    static_cast<unsigned long long>(k), start, static_cast<unsigned long long>(want),
                                    expectedItems, real);
                        } else {
                            s->pos = start + static_cast<long long>(n);
                            if (n < want) s->eof = true;
                            m_stats.readBytes.fetch_add(n, std::memory_order_relaxed);
                            outItems = expectedItems;
                        }
                    }
                } else {
                    if (n > 0 && !SafeCopyMappedBytes(buf, s->base + start, static_cast<std::size_t>(n))) {
                        m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                        m_on.store(false, std::memory_order_release);
                        EmitLog("[PluginFileMap] IN_PAGE_ERROR at offset %lld (%llu bytes wanted); "
                                "switching all streams back to C runtime",
                                start, static_cast<unsigned long long>(want));
                        needHandBackFallback = true;
                    } else {
                        s->pos = start + static_cast<long long>(n);
                        if (n < want) s->eof = true;
                        m_stats.readBytes.fetch_add(n, std::memory_order_relaxed);
                        outItems = expectedItems;
                    }
                }
            }
        }

        if (needHandBackAll) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            HandBackAll();
            if (m_onIatTamperFn) {
                try {
                    m_onIatTamperFn();
                } catch (...) {
                }
            }
            if (syncFailed) {
                SetHostErrno(EIO);
                outItems = 0;
                return true;
            }
            return false;
        }
        if (needCheckedSeekError) {
            EraseStreamAfterDirectHandoff(fp, directEraseTarget);
            SetHostErrno(EIO);
            outItems = 0;
            return true;
        }
        if (needHandBackFallback) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outItems = 0;
                return true;
            }
            return false;
        }
        if (needDirectErase) {
            EraseStreamAfterDirectHandoff(fp, directEraseTarget);
            return true;
        }
        return true;
    }

    bool MappedStreamTable::TryFreadS(
        void* buf, std::size_t bufSize, std::size_t size, std::size_t count, FILE* fp, std::size_t& outItems) noexcept
    {
        if (VirtualStream* vs = AsVirtualStream(fp)) {
            if (size == 0 || count == 0) {
                outItems = 0;
                return true;
            }
            if (!buf) {
                SetHostErrno(EINVAL);
                outItems = 0;
                return true;
            }
            // Match UCRT fread_s: only fail with ERANGE if the bytes actually available to read exceed bufSize.
            const std::size_t maxItemsFit = bufSize / size;
            if (count > maxItemsFit) {
                std::uint64_t availBytes = 0;
                {
                    SrwSharedGuard streamGuard(vs->lock);
                    if (!vs->inUse.load(std::memory_order_acquire)) {
                        SetHostErrno(EBADF);
                        outItems = 0;
                        return true;
                    }
                    const std::uint64_t pb = (vs->pushback >= 0) ? 1ull : 0ull;
                    const std::uint64_t rem =
                        (vs->pos >= 0 && vs->pos < vs->size) ? static_cast<std::uint64_t>(vs->size - vs->pos) : 0ull;
                    availBytes = pb + rem;
                }
                if (availBytes > bufSize) {
                    if (bufSize > 0) std::memset(buf, 0, bufSize);
                    SetHostErrno(ERANGE);
                    outItems = 0;
                    return true;
                }
                return TryFread(buf, size, maxItemsFit, fp, outItems);
            }
            return TryFread(buf, size, count, fp, outItems);
        }
        if (size > 0 && count > (bufSize / size)) {
            HandBack(fp);
            return false;
        }
        return TryFread(buf, size, count, fp, outItems);
    }

    bool MappedStreamTable::TrySeek(FILE* fp, long long off, int whence, int& outResult) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwExclusiveGuard streamGuard(vs->lock);
            if (!vs->inUse.load(std::memory_order_acquire)) {
                SetHostErrno(EBADF);
                outResult = -1;
                return true;
            }
            long long base = -1;
            if (whence == SEEK_SET) base = 0;
            else if (whence == SEEK_CUR) base = (vs->pushback >= 0 && vs->pos > 0) ? (vs->pos - 1) : vs->pos;
            else if (whence == SEEK_END) base = vs->size;

            long long target = -1;
            int r = -1;
            if (base >= 0 && CheckedAddI64(base, off, target) && target >= 0) {
                vs->pos = target;
                vs->eof = false;
                vs->pushback = -1;
                r = 0;
            } else {
                SetHostErrno(EINVAL);
            }
            m_stats.seeks.fetch_add(1, std::memory_order_relaxed);
            outResult = r;
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed && whence == SEEK_CUR) {
                SetHostErrno(EIO);
                outResult = -1;
                return true;
            }
            return false;
        }

        SrwSharedGuard tblGuard(m_table);
        Stream* s = FindStreamSharedLocked(fp);
        if (!s) return false;

        SrwExclusiveGuard streamGuard(s->lock);
        if (s->handedOffDirect) {
            streamGuard.Release();
            tblGuard.Release();
            HandBack(fp);
            return false;
        }

        long long base = -1;
        if (whence == SEEK_SET) base = 0;
        else if (whence == SEEK_CUR) base = s->pos;
        else if (whence == SEEK_END) base = s->size;

        long long target = -1;
        int r = -1;
        if (base >= 0 && CheckedAddI64(base, off, target) && target >= 0) {
            s->pos = target;
            s->eof = false;
            r = 0;
        } else {
            SetHostErrno(EINVAL);
        }

        m_stats.seeks.fetch_add(1, std::memory_order_relaxed);
        outResult = r;
        return true;
    }

    bool MappedStreamTable::TryFtell(FILE* fp, long& outPos) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwSharedGuard streamGuard(vs->lock);
            if (!vs->inUse.load(std::memory_order_acquire)) {
                SetHostErrno(EBADF);
                outPos = -1L;
                return true;
            }
            const long long logicalPos = (vs->pushback >= 0 && vs->pos > 0) ? (vs->pos - 1) : vs->pos;
            if (logicalPos > LONG_MAX) {
                SetHostErrno(EINVAL);
                outPos = -1L;
            } else {
                outPos = static_cast<long>(logicalPos);
            }
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outPos = -1L;
                return true;
            }
            return false;
        }

        SrwSharedGuard tblGuard(m_table);
        Stream* s = FindStreamSharedLocked(fp);
        if (!s) return false;
        SrwSharedGuard streamGuard(s->lock);
        if (s->handedOffDirect) {
            streamGuard.Release();
            tblGuard.Release();
            HandBack(fp);
            return false;
        }

        if (s->pos > LONG_MAX) {
            SetHostErrno(EINVAL);
            outPos = -1L;
        } else {
            outPos = static_cast<long>(s->pos);
        }
        return true;
    }

    bool MappedStreamTable::TryFtell64(FILE* fp, long long& outPos) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwSharedGuard streamGuard(vs->lock);
            if (!vs->inUse.load(std::memory_order_acquire)) {
                SetHostErrno(EBADF);
                outPos = -1LL;
                return true;
            }
            outPos = (vs->pushback >= 0 && vs->pos > 0) ? (vs->pos - 1) : vs->pos;
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outPos = -1LL;
                return true;
            }
            return false;
        }

        SrwSharedGuard tblGuard(m_table);
        Stream* s = FindStreamSharedLocked(fp);
        if (!s) return false;
        SrwSharedGuard streamGuard(s->lock);
        if (s->handedOffDirect) {
            streamGuard.Release();
            tblGuard.Release();
            HandBack(fp);
            return false;
        }
        outPos = s->pos;
        return true;
    }

    bool MappedStreamTable::TryFgetpos(FILE* fp, long long* outPos, int& outResult) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            if (!outPos) {
                SetHostErrno(EINVAL);
                outResult = -1;
                return true;
            }
            SrwSharedGuard streamGuard(vs->lock);
            if (!vs->inUse.load(std::memory_order_acquire)) {
                SetHostErrno(EBADF);
                outResult = -1;
                return true;
            }
            *outPos = (vs->pushback >= 0 && vs->pos > 0) ? (vs->pos - 1) : vs->pos;
            outResult = 0;
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outResult = -1;
                return true;
            }
            return false;
        }

        SrwSharedGuard tblGuard(m_table);
        Stream* s = FindStreamSharedLocked(fp);
        if (!s) return false;
        if (!outPos) {
            SetHostErrno(EINVAL);
            outResult = -1;
            return true;
        }
        SrwSharedGuard streamGuard(s->lock);
        if (s->handedOffDirect) {
            streamGuard.Release();
            tblGuard.Release();
            HandBack(fp);
            return false;
        }
        *outPos = s->pos;
        outResult = 0;
        return true;
    }

    bool MappedStreamTable::TryFsetpos(FILE* fp, const long long* inPos, int& outResult) noexcept
    {
        if (IsVirtualStream(fp)) {
            if (!inPos) {
                SetHostErrno(EINVAL);
                outResult = -1;
                return true;
            }
            return TrySeek(fp, *inPos, SEEK_SET, outResult);
        }
        if (!inPos) {
            HandBack(fp);
            return false;
        }
        return TrySeek(fp, *inPos, SEEK_SET, outResult);
    }

    bool MappedStreamTable::TryRewind(FILE* fp) noexcept
    {
        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwExclusiveGuard streamGuard(vs->lock);
            if (vs->inUse.load(std::memory_order_acquire)) {
                vs->pos = 0;
                vs->eof = false;
                vs->err = false;
                vs->pushback = -1;
                m_stats.seeks.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }
        int ignored = 0;
        if (!TrySeek(fp, 0, SEEK_SET, ignored)) return false;
        if (m_crt.clearerr) m_crt.clearerr(fp);
        return true;
    }

    bool MappedStreamTable::TryFeof(FILE* fp, int& outEof) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwSharedGuard streamGuard(vs->lock);
            outEof = (vs->inUse.load(std::memory_order_acquire) && vs->eof) ? 1 : 0;
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool wasEof = false;
            HandBack(fp, &wasEof);
            if (wasEof) {
                outEof = 1;
                return true;
            }
            return false;
        }

        SrwSharedGuard tblGuard(m_table);
        Stream* s = FindStreamSharedLocked(fp);
        if (!s) return false;
        SrwSharedGuard streamGuard(s->lock);
        if (s->handedOffDirect) {
            streamGuard.Release();
            tblGuard.Release();
            HandBack(fp);
            return false;
        }
        outEof = s->eof ? 1 : 0;
        return true;
    }

    bool MappedStreamTable::TryFerror(FILE* fp, int& outErr) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwSharedGuard streamGuard(vs->lock);
            outErr = (vs->inUse.load(std::memory_order_acquire) && vs->err) ? 1 : 0;
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            HandBack(fp);
            return false;
        }
        SrwSharedGuard tblGuard(m_table);
        if (!FindStreamSharedLocked(fp)) return false;
        outErr = m_crt.ferror ? m_crt.ferror(fp) : 0;
        return true;
    }

    bool MappedStreamTable::TryClearerr(FILE* fp) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwExclusiveGuard streamGuard(vs->lock);
            if (vs->inUse.load(std::memory_order_acquire)) {
                vs->eof = false;
                vs->err = false;
            }
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            HandBack(fp);
            return false;
        }

        SrwSharedGuard tblGuard(m_table);
        Stream* s = FindStreamSharedLocked(fp);
        if (!s) return false;
        SrwExclusiveGuard streamGuard(s->lock);
        s->eof = false;
        if (m_crt.clearerr) m_crt.clearerr(fp);
        return true;
    }

    bool MappedStreamTable::TryFgetc(FILE* fp, int& outChar) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            SrwExclusiveGuard streamGuard(vs->lock);
            if (!vs->inUse.load(std::memory_order_acquire)) {
                SetHostErrno(EBADF);
                outChar = EOF;
                return true;
            }
            if (vs->pushback >= 0) {
                outChar = static_cast<int>(vs->pushback);
                vs->pushback = -1;
                return true;
            }
            if (vs->pos >= vs->size) {
                vs->eof = true;
                outChar = EOF;
                return true;
            }
            std::uint8_t byte = 0;
            if (m_on.load(std::memory_order_acquire) && vs->base != nullptr) {
                if (SafeReadMappedByte(vs->base + vs->pos, byte)) {
                    ++vs->pos;
                    outChar = static_cast<int>(byte);
                    return true;
                }
                m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                m_on.store(false, std::memory_order_release);
            }
            std::uint64_t got = 0;
            m_stats.virtualFallbackReads.fetch_add(1, std::memory_order_relaxed);
            if (vs->mapping && ReadFromMappingHandle(vs->mapping, vs->pos, &byte, 1, got)) {
                if (got == 1) {
                    ++vs->pos;
                    outChar = static_cast<int>(byte);
                } else {
                    vs->eof = true;
                    outChar = EOF;
                }
            } else {
                vs->err = true;
                SetHostErrno(EIO);
                outChar = EOF;
            }
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outChar = EOF;
                return true;
            }
            return false;
        }

        bool needHandBack = false;
        {
            SrwSharedGuard tblGuard(m_table);
            Stream* s = FindStreamSharedLocked(fp);
            if (!s) return false;

            SrwExclusiveGuard streamGuard(s->lock);
            if (s->handedOffDirect) {
                needHandBack = true;
            } else if (s->pos >= s->size) {
                s->eof = true;
                outChar = EOF;
            } else {
                std::uint8_t byte = 0;
                if (!SafeReadMappedByte(s->base + s->pos, byte)) {
                    m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                    m_on.store(false, std::memory_order_release);
                    needHandBack = true;
                } else {
                    ++s->pos;
                    outChar = static_cast<int>(byte);
                }
            }
        }
        if (needHandBack) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outChar = EOF;
                return true;
            }
            return false;
        }
        return true;
    }

    bool MappedStreamTable::TryFgets(char* buf, int n, FILE* fp, char*& outResult) noexcept
    {
        if (!fp) return false;

        if (VirtualStream* vs = AsVirtualStream(fp)) {
            if (!buf || n <= 0) {
                SetHostErrno(EINVAL);
                outResult = nullptr;
                return true;
            }
            SrwExclusiveGuard streamGuard(vs->lock);
            if (!vs->inUse.load(std::memory_order_acquire)) {
                SetHostErrno(EBADF);
                outResult = nullptr;
                return true;
            }
            int i = 0;
            bool sawNewline = false;
            if (i < n - 1 && vs->pushback >= 0) {
                const auto b = static_cast<std::uint8_t>(vs->pushback);
                vs->pushback = -1;
                buf[i++] = static_cast<char>(b);
                if (b == '\n') sawNewline = true;
            }
            while (!sawNewline && i < n - 1 && vs->pos < vs->size) {
                std::uint8_t byte = 0;
                bool ok = false;
                if (m_on.load(std::memory_order_acquire) && vs->base != nullptr) {
                    if (SafeReadMappedByte(vs->base + vs->pos, byte)) {
                        ok = true;
                    } else {
                        m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                        m_on.store(false, std::memory_order_release);
                    }
                }
                if (!ok) {
                    std::uint64_t got = 0;
                    m_stats.virtualFallbackReads.fetch_add(1, std::memory_order_relaxed);
                    if (!vs->mapping || !ReadFromMappingHandle(vs->mapping, vs->pos, &byte, 1, got)) {
                        vs->err = true;
                        SetHostErrno(EIO);
                        outResult = nullptr;
                        return true;
                    }
                    if (got == 0) {
                        vs->eof = true;
                        break;
                    }
                }
                ++vs->pos;
                buf[i++] = static_cast<char>(byte);
                if (byte == '\n') {
                    sawNewline = true;
                    break;
                }
            }
            if (!sawNewline && i < n - 1 && vs->pos >= vs->size) {
                vs->eof = true;
            }
            if (i == 0 && n > 1) {
                outResult = nullptr;
            } else {
                buf[i] = '\0';
                outResult = buf;
            }
            return true;
        }

        if (m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        if (!m_on.load(std::memory_order_acquire)) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outResult = nullptr;
                return true;
            }
            return false;
        }

        bool needHandBack = false;
        {
            SrwSharedGuard tblGuard(m_table);
            Stream* s = FindStreamSharedLocked(fp);
            if (!s) return false;
            if (!buf || n <= 0) {
                outResult = nullptr;
                return true;
            }
            SrwExclusiveGuard streamGuard(s->lock);
            if (s->handedOffDirect) {
                needHandBack = true;
            } else {
                const long long start = s->pos;
                int i = 0;
                bool sawNewline = false;
                while (i < n - 1 && s->pos < s->size) {
                    std::uint8_t byte = 0;
                    if (!SafeReadMappedByte(s->base + s->pos, byte)) {
                        s->pos = start;
                        m_stats.pageErrors.fetch_add(1, std::memory_order_relaxed);
                        m_on.store(false, std::memory_order_release);
                        needHandBack = true;
                        break;
                    }
                    ++s->pos;
                    buf[i++] = static_cast<char>(byte);
                    if (byte == '\n') {
                        sawNewline = true;
                        break;
                    }
                }
                if (!needHandBack) {
                    if (!sawNewline && i < n - 1 && s->pos >= s->size) {
                        s->eof = true;
                    }
                    if (i == 0 && n > 1) {
                        outResult = nullptr;
                    } else {
                        buf[i] = '\0';
                        outResult = buf;
                    }
                }
            }
        }
        if (needHandBack) {
            bool syncFailed = false;
            HandBack(fp, nullptr, &syncFailed);
            if (syncFailed) {
                SetHostErrno(EIO);
                outResult = nullptr;
                return true;
            }
            return false;
        }
        return true;
    }

    bool MappedStreamTable::TryUngetc(int c, FILE* fp, int& outResult) noexcept
    {
        VirtualStream* vs = AsVirtualStream(fp);
        if (!vs) return false;
        if (c == EOF) {
            outResult = EOF;
            return true;
        }
        SrwExclusiveGuard streamGuard(vs->lock);
        if (!vs->inUse.load(std::memory_order_acquire) || vs->pushback >= 0) {
            outResult = EOF;
            return true;
        }
        vs->pushback = static_cast<std::int16_t>(static_cast<unsigned char>(c));
        vs->eof = false;
        outResult = static_cast<int>(static_cast<unsigned char>(c));
        return true;
    }

    bool MappedStreamTable::TryFgetwc(FILE* fp, wint_t& outChar) noexcept
    {
        VirtualStream* vs = AsVirtualStream(fp);
        if (!vs) return false;
        std::uint16_t w = 0;
        std::size_t items = 0;
        (void)TryFread(&w, sizeof(w), 1, fp, items);
        outChar = (items == 1) ? static_cast<wint_t>(w) : WEOF;
        return true;
    }

    bool MappedStreamTable::TryFgetws(wchar_t* buf, int n, FILE* fp, wchar_t*& outResult) noexcept
    {
        VirtualStream* vs = AsVirtualStream(fp);
        if (!vs) return false;
        if (!buf || n <= 0) {
            SetHostErrno(EINVAL);
            outResult = nullptr;
            return true;
        }
        int i = 0;
        while (i < n - 1) {
            wint_t wc = WEOF;
            (void)TryFgetwc(fp, wc);
            if (wc == WEOF) break;
            buf[i++] = static_cast<wchar_t>(wc);
            if (wc == L'\n') break;
        }
        if (i == 0 && n > 1) {
            outResult = nullptr;
        } else {
            buf[i] = L'\0';
            outResult = buf;
        }
        return true;
    }

    bool MappedStreamTable::TryUngetwc(wint_t, FILE* fp, wint_t& outResult) noexcept
    {
        if (!IsVirtualStream(fp)) return false;
        outResult = WEOF;
        return true;
    }

    bool MappedStreamTable::TryRejectWrite(FILE* fp) noexcept
    {
        VirtualStream* vs = AsVirtualStream(fp);
        if (!vs) return false;
        SrwExclusiveGuard streamGuard(vs->lock);
        vs->err = true;
        SetHostErrno(EBADF);
        return true;
    }

    bool MappedStreamTable::TryFflush(FILE* fp, int& outResult) noexcept
    {
        if (!IsVirtualStream(fp)) return false;
        outResult = 0;
        return true;
    }

    bool MappedStreamTable::TrySetvbuf(FILE* fp, int& outResult) noexcept
    {
        if (!IsVirtualStream(fp)) return false;
        outResult = 0;
        return true;
    }

    bool MappedStreamTable::TryFileno(FILE* fp, int& outFd) noexcept
    {
        if (!IsVirtualStream(fp)) return false;
        SetHostErrno(EINVAL);
        outFd = -1;
        return true;
    }

    bool MappedStreamTable::TryBufptrs(FILE* fp, char*** a, char*** b, int** c, int& outResult) noexcept
    {
        if (!IsVirtualStream(fp)) return false;
        // MSVC STL basic_filebuf::_Init ignores the return value and reads *a/*b/*c unconditionally;
        // zeroing them tells basic_filebuf the stream is unbuffered so it uses fgetc/fread cleanly.
        if (a) *a = nullptr;
        if (b) *b = nullptr;
        if (c) *c = nullptr;
        outResult = 0;
        return true;
    }

    bool MappedStreamTable::TryLockFile(FILE* fp) noexcept
    {
        return IsVirtualStream(fp);
    }

    bool MappedStreamTable::TryUnlockFile(FILE* fp) noexcept
    {
        return IsVirtualStream(fp);
    }

    StatsSnapshot MappedStreamTable::GetStats() const
    {
        StatsSnapshot snap;
        snap.active = m_on.load(std::memory_order_acquire);
        snap.bypassStreamCeiling = m_cfg.bypassStreamCeiling && (m_vpoolBase != 0);
        snap.opens = m_stats.opens.load(std::memory_order_relaxed);
        snap.mappedOpens = m_stats.mappedOpens.load(std::memory_order_relaxed);
        snap.virtualOpens = m_stats.virtualOpens.load(std::memory_order_relaxed);
        snap.virtualOpenNow = m_vopenCount.load(std::memory_order_acquire);
        snap.virtualPeakOpen = m_vpeakOpen.load(std::memory_order_relaxed);
        snap.virtualFallbackReads = m_stats.virtualFallbackReads.load(std::memory_order_relaxed);
        snap.notBinary = m_stats.notBinary.load(std::memory_order_relaxed);
        snap.zeroByteFiles = m_stats.zeroByteFiles.load(std::memory_order_relaxed);
        snap.mapFailed = m_stats.mapFailed.load(std::memory_order_relaxed);
        snap.reads = m_stats.reads.load(std::memory_order_relaxed);
        snap.readBytes = m_stats.readBytes.load(std::memory_order_relaxed);
        snap.seeks = m_stats.seeks.load(std::memory_order_relaxed);
        snap.checks = m_stats.checks.load(std::memory_order_relaxed);
        snap.mismatches = m_stats.mismatches.load(std::memory_order_relaxed);
        snap.pageErrors = m_stats.pageErrors.load(std::memory_order_relaxed);
        snap.iatTamperDetected = m_stats.iatTamperDetected.load(std::memory_order_relaxed);
        snap.handedBack = m_stats.handedBack.load(std::memory_order_relaxed);
        snap.files = m_stats.files.load(std::memory_order_relaxed);
        snap.fileBytes = m_stats.fileBytes.load(std::memory_order_relaxed);
        snap.openMappedStreams = m_trackedCount.load(std::memory_order_acquire);
        return snap;
    }
}  // namespace plo::pfm
