#include "mapped_stream_table.h"

#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstring>
#include <cwctype>
#include <memory>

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
        SrwExclusiveGuard tblGuard(m_table);
        for (auto& [fp, stream] : m_streams) {
            delete stream;
        }
        m_streams.clear();
        g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
        m_trackedCount.store(0, std::memory_order_release);
    }

    void MappedStreamTable::ResetForTests()
    {
        m_on.store(false, std::memory_order_release);
        SrwExclusiveGuard tblGuard(m_table);
        for (auto& [fp, stream] : m_streams) {
            delete stream;
        }
        m_streams.clear();
        g_globalStreamsGen.fetch_add(1, std::memory_order_acq_rel);
        m_trackedCount.store(0, std::memory_order_release);
        for (auto& [key, map] : m_maps) {
            if (map.base) {
                UnmapViewOfFile(map.base);
            }
        }
        m_maps.clear();
        m_stats.opens.store(0);
        m_stats.mappedOpens.store(0);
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
        if (!mode) return false;
        bool r = false;
        bool b = false;
        bool t = false;
        for (const CharT* p = mode; *p; ++p) {
            if (*p == 'r') r = true;
            else if (*p == 'b') b = true;
            else if (*p == 't') t = true;
            // Decline any writable mode AND any ccs= encoding translation (e.g. "r,ccs=UTF-8").
            else if (*p == '+' || *p == 'w' || *p == 'a' || *p == ',') return false;
        }
        if (!r || t) return false;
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

    bool MappedStreamTable::ResolveOrMapByHandle(FILE* fp, Mapping& outMapping) noexcept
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
        HANDLE hFile = reinterpret_cast<HANDLE>(osf);

        // Identify the exact opened file by (volumeSerial, 128-bit fileId, currentSize) — immune to relative paths,
        // CWD changes, code-page differences, file-size modifications, and ReFS 64-bit file-index collisions.
        LARGE_INTEGER liSize{};
        if (!GetFileSizeEx(hFile, &liSize)) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const long long fileSize = liSize.QuadPart;
        if (fileSize <= 0) {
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
            // Fallback for legacy filesystems (e.g. FAT32/exFAT/network shares) that do not support FileIdInfo.
            // ReFS and NTFS always support FileIdInfo on Windows 8+.
            BY_HANDLE_FILE_INFORMATION fi{};
            if (!GetFileInformationByHandle(hFile, &fi) ||
                (fi.nFileIndexHigh == 0 && fi.nFileIndexLow == 0)) {
                m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            key.volumeSerial = fi.dwVolumeSerialNumber;
            key.fileIdLow =
                (static_cast<std::uint64_t>(fi.nFileIndexHigh) << 32) | static_cast<std::uint64_t>(fi.nFileIndexLow);
            key.fileIdHigh = 0;
        }

        // Fast path: check cache under shared lock (zero exclusive contention on repeated opens).
        {
            SrwSharedGuard tblGuard(m_table);
            if (auto it = m_maps.find(key); it != m_maps.end()) {
                outMapping = it->second;
                return outMapping.base != nullptr;
            }
        }

        // Cache miss: create read-only mapping OUTSIDE m_table lock so other stdio threads never stall.
        HANDLE sec = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!sec) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        void* view = MapViewOfFile(sec, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(sec);
        if (!view) {
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        const Mapping created{ static_cast<const std::uint8_t*>(view), fileSize };
        try {
            SrwExclusiveGuard tblGuard(m_table);
            auto [it, inserted] = m_maps.try_emplace(key, created);
            if (!inserted) {
                // Another thread mapped the same file concurrently; discard our duplicate view.
                UnmapViewOfFile(view);
                outMapping = it->second;
                return true;
            }
            m_stats.files.fetch_add(1, std::memory_order_relaxed);
            m_stats.fileBytes.fetch_add(static_cast<std::uint64_t>(fileSize), std::memory_order_relaxed);
            outMapping = created;
            return true;
        } catch (...) {
            UnmapViewOfFile(view);
            m_stats.mapFailed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    void MappedStreamTable::TrackOpenCommon(FILE* fp, bool isPlugin, bool readOnlyBinary) noexcept
    {
        m_stats.opens.fetch_add(1, std::memory_order_relaxed);
        if (!fp) return;

        // Unconditionally wipe any stale entry for a recycled FILE* BEFORE deciding whether to track the new open.
        if (m_trackedCount.load(std::memory_order_acquire) > 0) {
            UntrackClose(fp);
        }

        if (!m_on.load(std::memory_order_acquire) || !isPlugin) return;
        if (!readOnlyBinary) {
            m_stats.notBinary.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        Mapping mapping{};
        if (!ResolveOrMapByHandle(fp, mapping)) return;

        // Re-check m_on in case emulation switched off while mapping.
        if (!m_on.load(std::memory_order_acquire)) return;

        try {
            auto s = std::make_unique<Stream>(Stream{ mapping.base, mapping.size, 0, false, false, SRWLOCK_INIT });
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return;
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
        // Preserve UCRT EOF indicator if the stream had already hit EOF before hand-back.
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;

        // Shared-lock fast probe avoids exclusive contention on non-plugin streams.
        {
            SrwSharedGuard probe(m_table);
            if (m_streams.find(fp) == m_streams.end()) return false;
        }

        // Perform CRT seek + EOF sync WHILE holding m_table exclusive so no concurrent reader or fclose
        // can observe fp in UCRT with a stale cursor.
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
        SrwSharedGuard tblGuard(m_table);
        auto it = m_streams.find(fp);
        if (it == m_streams.end()) return false;
        Stream* s = it->second;
        SrwSharedGuard streamGuard(s->lock);
        return s->pos == 0 && !s->eof && !s->handedOffDirect;
    }

    bool MappedStreamTable::TryFread(void* buf, std::size_t size, std::size_t count, FILE* fp, std::size_t& outItems) noexcept
    {
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
                    // Single-read checked path: read directly from UCRT into caller's buf ONCE, then compare
                    // against the mapping via SEH-guarded memcmp (zero heap allocation, zero buffer suffix corruption).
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
                            // Mapped view raised EXCEPTION_IN_PAGE_ERROR, but buf already has valid UCRT data!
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
                    // Fast unchecked mapped path (never form base + start when n == 0).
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
        if (size > 0 && count > (bufSize / size)) {
            HandBack(fp);
            return false;
        }
        return TryFread(buf, size, count, fp, outItems);
    }

    bool MappedStreamTable::TrySeek(FILE* fp, long long off, int whence, int& outResult) noexcept
    {
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
            SetHostErrno(EINVAL);  // matches Windows UCRT ftell() overflow errno
            outPos = -1L;
        } else {
            outPos = static_cast<long>(s->pos);
        }
        return true;
    }

    bool MappedStreamTable::TryFtell64(FILE* fp, long long& outPos) noexcept
    {
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!inPos) {
            HandBack(fp);
            return false;
        }
        return TrySeek(fp, *inPos, SEEK_SET, outResult);
    }

    bool MappedStreamTable::TryRewind(FILE* fp) noexcept
    {
        int ignored = 0;
        if (!TrySeek(fp, 0, SEEK_SET, ignored)) return false;
        if (m_crt.clearerr) m_crt.clearerr(fp);
        return true;
    }

    bool MappedStreamTable::TryFeof(FILE* fp, int& outEof) noexcept
    {
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
        if (!fp || m_trackedCount.load(std::memory_order_acquire) == 0) return false;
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
                    // Match UCRT fgets: set EOF whenever reading stopped by hitting end-of-file before filling n-1 or '\n'.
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

    StatsSnapshot MappedStreamTable::GetStats() const
    {
        StatsSnapshot snap;
        snap.active = m_on.load(std::memory_order_acquire);
        snap.opens = m_stats.opens.load(std::memory_order_relaxed);
        snap.mappedOpens = m_stats.mappedOpens.load(std::memory_order_relaxed);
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
