#include "plugin_file_map.h"

#include "import_classifier.h"
#include "../common/logger.h"
#include "../common/pe_utils.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace plo::pfm
{
    namespace
    {
        Config g_cfg{};
        bool g_configured = false;
        std::atomic<bool> g_installed{ false };

        // Intentionally leaked singleton so ExitProcess never hangs on a destroyed SRWLOCK.
        MappedStreamTable& Table()
        {
            static auto* instance = new MappedStreamTable();
            return *instance;
        }

        using fpos64 = long long;
        using vf_t = int(unsigned long long, FILE*, const void*, void*, void*);

        // Real C runtime function pointers
        errno_t (*o_fopen_s)(FILE**, const char*, const char*) = nullptr;
        errno_t (*o_wfopen_s)(FILE**, const wchar_t*, const wchar_t*) = nullptr;
        FILE* (*o_fopen)(const char*, const char*) = nullptr;
        FILE* (*o_wfopen)(const wchar_t*, const wchar_t*) = nullptr;
        FILE* (*o_fsopen)(const char*, const char*, int) = nullptr;
        FILE* (*o_wfsopen)(const wchar_t*, const wchar_t*, int) = nullptr;
        FILE* (*o_freopen)(const char*, const char*, FILE*) = nullptr;
        errno_t (*o_freopen_s)(FILE**, const char*, const char*, FILE*) = nullptr;
        FILE* (*o_wfreopen)(const wchar_t*, const wchar_t*, FILE*) = nullptr;
        errno_t (*o_wfreopen_s)(FILE**, const wchar_t*, const wchar_t*, FILE*) = nullptr;
        int (*o_fclose)(FILE*) = nullptr;
        int (*o_fcloseall)() = nullptr;

        std::size_t (*o_fread)(void*, std::size_t, std::size_t, FILE*) = nullptr;
        std::size_t (*o_fread_s)(void*, std::size_t, std::size_t, std::size_t, FILE*) = nullptr;
        int (*o_fseek)(FILE*, long, int) = nullptr;
        int (*o_fseeki64)(FILE*, long long, int) = nullptr;
        long (*o_ftell)(FILE*) = nullptr;
        long long (*o_ftelli64)(FILE*) = nullptr;
        int (*o_fgetpos)(FILE*, fpos64*) = nullptr;
        int (*o_fsetpos)(FILE*, const fpos64*) = nullptr;
        void (*o_rewind)(FILE*) = nullptr;
        int (*o_feof)(FILE*) = nullptr;
        int (*o_ferror)(FILE*) = nullptr;
        void (*o_clearerr)(FILE*) = nullptr;
        int (*o_fgetc)(FILE*) = nullptr;
        char* (*o_fgets)(char*, int, FILE*) = nullptr;

        int (*o_ungetc)(int, FILE*) = nullptr;
        std::size_t (*o_fwrite)(const void*, std::size_t, std::size_t, FILE*) = nullptr;
        int (*o_fputc)(int, FILE*) = nullptr;
        int (*o_fputs)(const char*, FILE*) = nullptr;
        wint_t (*o_fgetwc)(FILE*) = nullptr;
        wchar_t* (*o_fgetws)(wchar_t*, int, FILE*) = nullptr;
        wint_t (*o_fputwc)(wchar_t, FILE*) = nullptr;
        int (*o_fputws)(const wchar_t*, FILE*) = nullptr;
        wint_t (*o_ungetwc)(wint_t, FILE*) = nullptr;
        int (*o_fflush)(FILE*) = nullptr;
        int (*o_setvbuf)(FILE*, char*, int, std::size_t) = nullptr;
        int (*o_bufptrs)(FILE*, char***, char***, int**) = nullptr;
        int (*o_fileno)(FILE*) = nullptr;
        void (*o_lock_file)(FILE*) = nullptr;
        void (*o_unlock_file)(FILE*) = nullptr;
        vf_t* o_vf[8]{};

        struct PatchedSlot
        {
            const char* name;
            void** iatSlot;
            void* hook;
            void* expectedOrig;
        };

        std::vector<PatchedSlot>& PatchedSlots()
        {
            static auto* slots = new std::vector<PatchedSlot>();
            return *slots;
        }

        // Serializes _fcloseall (exclusive) against concurrent opens (shared) so an open can never
        // register a FILE* that _fcloseall is simultaneously closing, and surviving reopened std streams
        // keep synchronized CRT cursors.
        SRWLOCK g_closeAllLock = SRWLOCK_INIT;

        struct CloseAllSharedGuard
        {
            CloseAllSharedGuard() noexcept { AcquireSRWLockShared(&g_closeAllLock); }
            ~CloseAllSharedGuard() { ReleaseSRWLockShared(&g_closeAllLock); }
            CloseAllSharedGuard(const CloseAllSharedGuard&) = delete;
            CloseAllSharedGuard& operator=(const CloseAllSharedGuard&) = delete;
        };

        struct CloseAllExclusiveGuard
        {
            CloseAllExclusiveGuard() noexcept { AcquireSRWLockExclusive(&g_closeAllLock); }
            ~CloseAllExclusiveGuard() { ReleaseSRWLockExclusive(&g_closeAllLock); }
            CloseAllExclusiveGuard(const CloseAllExclusiveGuard&) = delete;
            CloseAllExclusiveGuard& operator=(const CloseAllExclusiveGuard&) = delete;
        };

        constexpr DWORD kDefaultShareMode = FILE_SHARE_READ | FILE_SHARE_WRITE;

        bool MapFsopenShareFlag(int shflag, DWORD& outShare) noexcept
        {
            if (shflag == 0x40) {  // _SH_DENYNO
                outShare = FILE_SHARE_READ | FILE_SHARE_WRITE;
                return true;
            }
            if (shflag == 0x20) {  // _SH_DENYWR
                outShare = FILE_SHARE_READ;
                return true;
            }
            return false;
        }

        // ---- IAT hook trampolines ----
        errno_t h_fopen_s(FILE** pf, const char* name, const char* mode)
        {
            CloseAllSharedGuard closeGuard;
            if (pf) {
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualAnsi(name, mode, kDefaultShareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) {
                    *pf = vfp;
                    return 0;
                }
                if (st == VirtualOpenStatus::Error) {
                    *pf = nullptr;
                    return verr;
                }
            }
            const errno_t e = o_fopen_s(pf, name, mode);
            if (e == 0 && pf && *pf) Table().TrackOpenAnsi(*pf, name, mode);
            return e;
        }
        errno_t h_wfopen_s(FILE** pf, const wchar_t* name, const wchar_t* mode)
        {
            CloseAllSharedGuard closeGuard;
            if (pf) {
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualWide(name, mode, kDefaultShareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) {
                    *pf = vfp;
                    return 0;
                }
                if (st == VirtualOpenStatus::Error) {
                    *pf = nullptr;
                    return verr;
                }
            }
            const errno_t e = o_wfopen_s(pf, name, mode);
            if (e == 0 && pf && *pf) Table().TrackOpen(*pf, name, Table().IsReadOnlyBinary(mode));
            return e;
        }
        FILE* h_fopen(const char* name, const char* mode)
        {
            CloseAllSharedGuard closeGuard;
            FILE* vfp = nullptr;
            int verr = 0;
            const auto st = Table().TryOpenVirtualAnsi(name, mode, kDefaultShareMode, vfp, verr);
            if (st == VirtualOpenStatus::Opened) return vfp;
            if (st == VirtualOpenStatus::Error) return nullptr;
            FILE* fp = o_fopen(name, mode);
            if (fp) Table().TrackOpenAnsi(fp, name, mode);
            return fp;
        }
        FILE* h_wfopen(const wchar_t* name, const wchar_t* mode)
        {
            CloseAllSharedGuard closeGuard;
            FILE* vfp = nullptr;
            int verr = 0;
            const auto st = Table().TryOpenVirtualWide(name, mode, kDefaultShareMode, vfp, verr);
            if (st == VirtualOpenStatus::Opened) return vfp;
            if (st == VirtualOpenStatus::Error) return nullptr;
            FILE* fp = o_wfopen(name, mode);
            if (fp) Table().TrackOpen(fp, name, Table().IsReadOnlyBinary(mode));
            return fp;
        }
        FILE* h_fsopen(const char* name, const char* mode, int shflag)
        {
            CloseAllSharedGuard closeGuard;
            DWORD shareMode = 0;
            if (MapFsopenShareFlag(shflag, shareMode)) {
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualAnsi(name, mode, shareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) return vfp;
                if (st == VirtualOpenStatus::Error) return nullptr;
            }
            FILE* fp = o_fsopen(name, mode, shflag);
            if (fp) Table().TrackOpenAnsi(fp, name, mode);
            return fp;
        }
        FILE* h_wfsopen(const wchar_t* name, const wchar_t* mode, int shflag)
        {
            CloseAllSharedGuard closeGuard;
            DWORD shareMode = 0;
            if (MapFsopenShareFlag(shflag, shareMode)) {
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualWide(name, mode, shareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) return vfp;
                if (st == VirtualOpenStatus::Error) return nullptr;
            }
            FILE* fp = o_wfsopen(name, mode, shflag);
            if (fp) Table().TrackOpen(fp, name, Table().IsReadOnlyBinary(mode));
            return fp;
        }
        FILE* h_freopen(const char* name, const char* mode, FILE* fp)
        {
            CloseAllSharedGuard closeGuard;
            int closed = 0;
            if (Table().TryCloseVirtual(fp, closed)) {
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualAnsi(name, mode, kDefaultShareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) return vfp;
                if (st == VirtualOpenStatus::Error) return nullptr;
                if (o_fopen) {
                    FILE* out = o_fopen(name, mode);
                    if (out) Table().TrackOpenAnsi(out, name, mode);
                    return out;
                }
                if (o_fopen_s) {
                    FILE* out = nullptr;
                    if (o_fopen_s(&out, name, mode) == 0 && out) {
                        Table().TrackOpenAnsi(out, name, mode);
                        return out;
                    }
                }
                return nullptr;
            }
            Table().UntrackClose(fp);
            FILE* out = o_freopen(name, mode, fp);
            if (out) Table().TrackOpenAnsi(out, name, mode);
            return out;
        }
        errno_t h_freopen_s(FILE** pf, const char* name, const char* mode, FILE* fp)
        {
            CloseAllSharedGuard closeGuard;
            if (Table().IsVirtualStream(fp)) {
                if (!pf) return EINVAL;
                int closed = 0;
                (void)Table().TryCloseVirtual(fp, closed);
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualAnsi(name, mode, kDefaultShareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) {
                    *pf = vfp;
                    return 0;
                }
                if (st == VirtualOpenStatus::Error) {
                    *pf = nullptr;
                    return verr;
                }
                if (o_fopen_s) {
                    const errno_t e = o_fopen_s(pf, name, mode);
                    if (e == 0 && *pf) Table().TrackOpenAnsi(*pf, name, mode);
                    return e;
                }
                if (o_fopen) {
                    FILE* out = o_fopen(name, mode);
                    *pf = out;
                    if (out) {
                        Table().TrackOpenAnsi(out, name, mode);
                        return 0;
                    }
                    return errno ? errno : EIO;
                }
                *pf = nullptr;
                return EINVAL;
            }
            Table().UntrackClose(fp);
            const errno_t e = o_freopen_s(pf, name, mode, fp);
            if (e == 0 && pf && *pf) Table().TrackOpenAnsi(*pf, name, mode);
            return e;
        }
        FILE* h_wfreopen(const wchar_t* name, const wchar_t* mode, FILE* fp)
        {
            CloseAllSharedGuard closeGuard;
            int closed = 0;
            if (Table().TryCloseVirtual(fp, closed)) {
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualWide(name, mode, kDefaultShareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) return vfp;
                if (st == VirtualOpenStatus::Error) return nullptr;
                if (o_wfopen) {
                    FILE* out = o_wfopen(name, mode);
                    if (out) Table().TrackOpen(out, name, Table().IsReadOnlyBinary(mode));
                    return out;
                }
                if (o_wfopen_s) {
                    FILE* out = nullptr;
                    if (o_wfopen_s(&out, name, mode) == 0 && out) {
                        Table().TrackOpen(out, name, Table().IsReadOnlyBinary(mode));
                        return out;
                    }
                }
                return nullptr;
            }
            Table().UntrackClose(fp);
            FILE* out = o_wfreopen(name, mode, fp);
            if (out) Table().TrackOpen(out, name, Table().IsReadOnlyBinary(mode));
            return out;
        }
        errno_t h_wfreopen_s(FILE** pf, const wchar_t* name, const wchar_t* mode, FILE* fp)
        {
            CloseAllSharedGuard closeGuard;
            if (Table().IsVirtualStream(fp)) {
                if (!pf) return EINVAL;
                int closed = 0;
                (void)Table().TryCloseVirtual(fp, closed);
                FILE* vfp = nullptr;
                int verr = 0;
                const auto st = Table().TryOpenVirtualWide(name, mode, kDefaultShareMode, vfp, verr);
                if (st == VirtualOpenStatus::Opened) {
                    *pf = vfp;
                    return 0;
                }
                if (st == VirtualOpenStatus::Error) {
                    *pf = nullptr;
                    return verr;
                }
                if (o_wfopen_s) {
                    const errno_t e = o_wfopen_s(pf, name, mode);
                    if (e == 0 && *pf) Table().TrackOpen(*pf, name, Table().IsReadOnlyBinary(mode));
                    return e;
                }
                if (o_wfopen) {
                    FILE* out = o_wfopen(name, mode);
                    *pf = out;
                    if (out) {
                        Table().TrackOpen(out, name, Table().IsReadOnlyBinary(mode));
                        return 0;
                    }
                    return errno ? errno : EIO;
                }
                *pf = nullptr;
                return EINVAL;
            }
            Table().UntrackClose(fp);
            const errno_t e = o_wfreopen_s(pf, name, mode, fp);
            if (e == 0 && pf && *pf) Table().TrackOpen(*pf, name, Table().IsReadOnlyBinary(mode));
            return e;
        }
        int h_fclose(FILE* fp)
        {
            int out = 0;
            if (Table().TryCloseVirtual(fp, out)) return out;
            Table().UntrackClose(fp);
            return o_fclose(fp);
        }
        int h_fcloseall()
        {
            CloseAllExclusiveGuard closeGuard;
            const int vClosed = Table().CloseAllVirtual();
            Table().HandBackAll();
            const int crtClosed = o_fcloseall();
            return (crtClosed < 0) ? crtClosed : (crtClosed + vClosed);
        }

        std::size_t h_fread(void* buf, std::size_t size, std::size_t count, FILE* fp)
        {
            std::size_t out = 0;
            if (Table().TryFread(buf, size, count, fp, out)) return out;
            return o_fread(buf, size, count, fp);
        }
        std::size_t h_fread_s(void* buf, std::size_t bufSize, std::size_t size, std::size_t count, FILE* fp)
        {
            std::size_t out = 0;
            if (Table().TryFreadS(buf, bufSize, size, count, fp, out)) return out;
            return o_fread_s(buf, bufSize, size, count, fp);
        }
        int h_fseek(FILE* fp, long off, int whence)
        {
            int out = 0;
            if (Table().TrySeek(fp, off, whence, out)) return out;
            return o_fseek(fp, off, whence);
        }
        int h_fseeki64(FILE* fp, long long off, int whence)
        {
            int out = 0;
            if (Table().TrySeek(fp, off, whence, out)) return out;
            return o_fseeki64(fp, off, whence);
        }
        long h_ftell(FILE* fp)
        {
            long out = 0;
            if (Table().TryFtell(fp, out)) return out;
            return o_ftell(fp);
        }
        long long h_ftelli64(FILE* fp)
        {
            long long out = 0;
            if (Table().TryFtell64(fp, out)) return out;
            return o_ftelli64(fp);
        }
        int h_fgetpos(FILE* fp, fpos64* pos)
        {
            int out = 0;
            if (Table().TryFgetpos(fp, pos, out)) return out;
            return o_fgetpos(fp, pos);
        }
        int h_fsetpos(FILE* fp, const fpos64* pos)
        {
            int out = 0;
            if (Table().TryFsetpos(fp, pos, out)) return out;
            return o_fsetpos(fp, pos);
        }
        void h_rewind(FILE* fp)
        {
            if (Table().TryRewind(fp)) return;
            o_rewind(fp);
        }
        int h_feof(FILE* fp)
        {
            int out = 0;
            if (Table().TryFeof(fp, out)) return out;
            return o_feof(fp);
        }
        int h_ferror(FILE* fp)
        {
            int out = 0;
            if (Table().TryFerror(fp, out)) return out;
            return o_ferror(fp);
        }
        void h_clearerr(FILE* fp)
        {
            if (Table().TryClearerr(fp)) return;
            o_clearerr(fp);
        }
        int h_fgetc(FILE* fp)
        {
            int out = 0;
            if (Table().TryFgetc(fp, out)) return out;
            return o_fgetc(fp);
        }
        char* h_fgets(char* buf, int n, FILE* fp)
        {
            char* out = nullptr;
            if (Table().TryFgets(buf, n, fp, out)) return out;
            return o_fgets(buf, n, fp);
        }

        // Unemulated / read-only / wide stdio calls: handle virtual streams directly (NEVER forward to UCRT),
        // and hand UCRT-tracked streams back at exact position before calling UCRT.
        int h_ungetc(int c, FILE* fp)
        {
            int out = EOF;
            if (Table().TryUngetc(c, fp, out)) return out;
            Table().HandBack(fp);
            return o_ungetc(c, fp);
        }
        std::size_t h_fwrite(const void* b, std::size_t s, std::size_t c, FILE* fp)
        {
            if (Table().TryRejectWrite(fp)) return 0;
            Table().HandBack(fp);
            return o_fwrite(b, s, c, fp);
        }
        int h_fputc(int c, FILE* fp)
        {
            if (Table().TryRejectWrite(fp)) return EOF;
            Table().HandBack(fp);
            return o_fputc(c, fp);
        }
        int h_fputs(const char* str, FILE* fp)
        {
            if (Table().TryRejectWrite(fp)) return EOF;
            Table().HandBack(fp);
            return o_fputs(str, fp);
        }
        wint_t h_fgetwc(FILE* fp)
        {
            wint_t out = WEOF;
            if (Table().TryFgetwc(fp, out)) return out;
            Table().HandBack(fp);
            return o_fgetwc(fp);
        }
        wchar_t* h_fgetws(wchar_t* buf, int n, FILE* fp)
        {
            wchar_t* out = nullptr;
            if (Table().TryFgetws(buf, n, fp, out)) return out;
            Table().HandBack(fp);
            return o_fgetws(buf, n, fp);
        }
        wint_t h_fputwc(wchar_t c, FILE* fp)
        {
            if (Table().TryRejectWrite(fp)) return WEOF;
            Table().HandBack(fp);
            return o_fputwc(c, fp);
        }
        int h_fputws(const wchar_t* str, FILE* fp)
        {
            if (Table().TryRejectWrite(fp)) return EOF;
            Table().HandBack(fp);
            return o_fputws(str, fp);
        }
        wint_t h_ungetwc(wint_t c, FILE* fp)
        {
            wint_t out = WEOF;
            if (Table().TryUngetwc(c, fp, out)) return out;
            Table().HandBack(fp);
            return o_ungetwc(c, fp);
        }
        int h_fflush(FILE* fp)
        {
            if (fp) {
                int out = 0;
                if (Table().TryFflush(fp, out)) return out;
                Table().HandBack(fp);
            }
            return o_fflush(fp);
        }
        int h_setvbuf(FILE* fp, char* buf, int mode, std::size_t size)
        {
            int out = 0;
            if (Table().TrySetvbuf(fp, out)) return out;
            if (fp && !Table().IsTrackedAtStart(fp)) {
                Table().HandBack(fp);
            }
            return o_setvbuf(fp, buf, mode, size);
        }
        int h_bufptrs(FILE* fp, char*** a, char*** b, int** c)
        {
            int out = 0;
            if (Table().TryBufptrs(fp, a, b, c, out)) return out;
            Table().HandBack(fp);
            return o_bufptrs(fp, a, b, c);
        }
        int h_fileno(FILE* fp)
        {
            int out = -1;
            if (Table().TryFileno(fp, out)) return out;
            Table().HandBack(fp);
            return o_fileno(fp);
        }
        void h_lock_file(FILE* fp)
        {
            if (Table().TryLockFile(fp)) return;
            o_lock_file(fp);
        }
        void h_unlock_file(FILE* fp)
        {
            if (Table().TryUnlockFile(fp)) return;
            o_unlock_file(fp);
        }

        template <int I>
        int h_vf(unsigned long long opt, FILE* fp, const void* fmt, void* loc, void* args)
        {
            if (Table().TryRejectWrite(fp)) return -1;
            Table().HandBack(fp);
            return o_vf[I](opt, fp, fmt, loc, args);
        }

        bool IsOpenHookName(const char* name) noexcept
        {
            return std::strcmp(name, "fopen_s") == 0 ||
                   std::strcmp(name, "_wfopen_s") == 0 ||
                   std::strcmp(name, "fopen") == 0 ||
                   std::strcmp(name, "_wfopen") == 0 ||
                   std::strcmp(name, "_fsopen") == 0 ||
                   std::strcmp(name, "_wfsopen") == 0 ||
                   std::strcmp(name, "freopen") == 0 ||
                   std::strcmp(name, "freopen_s") == 0 ||
                   std::strcmp(name, "_wfreopen") == 0 ||
                   std::strcmp(name, "_wfreopen_s") == 0;
        }

        struct HookSpec
        {
            const char* name;
            void* hook;
            void** orig;
        };

#define HOOK_SPEC(name, fn, orig) { name, reinterpret_cast<void*>(fn), reinterpret_cast<void**>(&orig) }
        const HookSpec kHookSpecs[] = {
            HOOK_SPEC("fopen_s", &h_fopen_s, o_fopen_s),
            HOOK_SPEC("_wfopen_s", &h_wfopen_s, o_wfopen_s),
            HOOK_SPEC("fopen", &h_fopen, o_fopen),
            HOOK_SPEC("_wfopen", &h_wfopen, o_wfopen),
            HOOK_SPEC("_fsopen", &h_fsopen, o_fsopen),
            HOOK_SPEC("_wfsopen", &h_wfsopen, o_wfsopen),
            HOOK_SPEC("freopen", &h_freopen, o_freopen),
            HOOK_SPEC("freopen_s", &h_freopen_s, o_freopen_s),
            HOOK_SPEC("_wfreopen", &h_wfreopen, o_wfreopen),
            HOOK_SPEC("_wfreopen_s", &h_wfreopen_s, o_wfreopen_s),
            HOOK_SPEC("fclose", &h_fclose, o_fclose),
            HOOK_SPEC("_fcloseall", &h_fcloseall, o_fcloseall),
            HOOK_SPEC("fread", &h_fread, o_fread),
            HOOK_SPEC("fread_s", &h_fread_s, o_fread_s),
            HOOK_SPEC("fseek", &h_fseek, o_fseek),
            HOOK_SPEC("_fseeki64", &h_fseeki64, o_fseeki64),
            HOOK_SPEC("ftell", &h_ftell, o_ftell),
            HOOK_SPEC("_ftelli64", &h_ftelli64, o_ftelli64),
            HOOK_SPEC("fgetpos", &h_fgetpos, o_fgetpos),
            HOOK_SPEC("fsetpos", &h_fsetpos, o_fsetpos),
            HOOK_SPEC("rewind", &h_rewind, o_rewind),
            HOOK_SPEC("feof", &h_feof, o_feof),
            HOOK_SPEC("ferror", &h_ferror, o_ferror),
            HOOK_SPEC("clearerr", &h_clearerr, o_clearerr),
            HOOK_SPEC("fgetc", &h_fgetc, o_fgetc),
            HOOK_SPEC("fgets", &h_fgets, o_fgets),
            HOOK_SPEC("ungetc", &h_ungetc, o_ungetc),
            HOOK_SPEC("fwrite", &h_fwrite, o_fwrite),
            HOOK_SPEC("fputc", &h_fputc, o_fputc),
            HOOK_SPEC("fputs", &h_fputs, o_fputs),
            HOOK_SPEC("fgetwc", &h_fgetwc, o_fgetwc),
            HOOK_SPEC("fgetws", &h_fgetws, o_fgetws),
            HOOK_SPEC("fputwc", &h_fputwc, o_fputwc),
            HOOK_SPEC("fputws", &h_fputws, o_fputws),
            HOOK_SPEC("ungetwc", &h_ungetwc, o_ungetwc),
            HOOK_SPEC("fflush", &h_fflush, o_fflush),
            HOOK_SPEC("setvbuf", &h_setvbuf, o_setvbuf),
            HOOK_SPEC("_get_stream_buffer_pointers", &h_bufptrs, o_bufptrs),
            HOOK_SPEC("_fileno", &h_fileno, o_fileno),
            HOOK_SPEC("_lock_file", &h_lock_file, o_lock_file),
            HOOK_SPEC("_unlock_file", &h_unlock_file, o_unlock_file),
            HOOK_SPEC("__stdio_common_vfprintf", &h_vf<0>, o_vf[0]),
            HOOK_SPEC("__stdio_common_vfprintf_s", &h_vf<1>, o_vf[1]),
            HOOK_SPEC("__stdio_common_vfprintf_p", &h_vf<2>, o_vf[2]),
            HOOK_SPEC("__stdio_common_vfwprintf", &h_vf<3>, o_vf[3]),
            HOOK_SPEC("__stdio_common_vfwprintf_s", &h_vf<4>, o_vf[4]),
            HOOK_SPEC("__stdio_common_vfwprintf_p", &h_vf<5>, o_vf[5]),
            HOOK_SPEC("__stdio_common_vfscanf", &h_vf<6>, o_vf[6]),
            HOOK_SPEC("__stdio_common_vfwscanf", &h_vf<7>, o_vf[7]),
        };
#undef HOOK_SPEC

        const HookSpec* FindHookSpec(const std::string& name)
        {
            for (const auto& spec : kHookSpecs) {
                if (name == spec.name) return &spec;
            }
            return nullptr;
        }

        DWORD WritableProtectionFor(DWORD oldProtect) noexcept
        {
            const DWORD execMask = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
            return (oldProtect & execMask) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
        }

        bool AtomicPatchSlot(void** slot, void* newVal, void* expectedVal) noexcept
        {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(slot, &mbi, sizeof(mbi)) == 0) {
                return false;
            }
            const DWORD wantProtect = WritableProtectionFor(mbi.Protect);
            DWORD oldProtect = 0;
            if (!VirtualProtect(slot, sizeof(void*), wantProtect, &oldProtect)) {
                return false;
            }
            void* prev = InterlockedCompareExchangePointer(slot, newVal, expectedVal);
            DWORD ignored = 0;
            VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
            return prev == expectedVal;
        }

        void RollbackPatchedSlots(const std::vector<PatchedSlot>& patched) noexcept
        {
            for (auto it = patched.rbegin(); it != patched.rend(); ++it) {
                (void)AtomicPatchSlot(it->iatSlot, it->expectedOrig, it->hook);
            }
        }
        // Lock-free, allocation-free, non-reentrant check safe to call while MappedStreamTable holds SRW locks.
        bool IatSlotsIntact() noexcept
        {
            if (!g_installed.load(std::memory_order_acquire)) return true;
            const auto& slots = PatchedSlots();
            for (const auto& s : slots) {
                if (*s.iatSlot != s.hook) {
                    return false;
                }
            }
            return true;
        }

        // Invoked ONLY after MappedStreamTable has released all locks and handed back tracked streams.
        void LogFirstTamperedIatSlot()
        {
            if (!g_installed.load(std::memory_order_acquire)) return;
            for (const auto& s : PatchedSlots()) {
                void* cur = *s.iatSlot;
                if (cur != s.hook) {
                    const std::string owner = pe::DescribeAddressModule(cur);
                    Log("[PluginFileMap] [warn] IAT slot '%s' was overwritten mid-session by %s: "
                        "mapped reads disabled (UCRT-tracked streams handed back, open virtual streams switched to Win32 ReadFile fallback)",
                        s.name, owner.c_str());
                    return;
                }
            }
        }
    }  // namespace

    void Initialize(const Config& cfg)
    {
        g_cfg = cfg;
        g_configured = true;
        if (!g_cfg.enabled) {
            Log("[PluginFileMap] Enabled=0 in INI: nothing will be installed");
        }
    }

    // Safe to call only when no MappedStreamTable locks are held (e.g. SKSE lifecycle summaries).
    bool VerifyIatOwnership()
    {
        if (IatSlotsIntact()) return true;
        Table().SetActive(false);
        Table().SetVirtualOpensEnabled(false);
        Table().HandBackAll();
        LogFirstTamperedIatSlot();
        return false;
    }

    void OnPostPostLoad()
    {
        if (!g_configured || !g_cfg.enabled || g_installed.load(std::memory_order_acquire)) return;

        const HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
        if (!crt) {
            Log("[PluginFileMap] [error] ucrtbase.dll is not loaded: nothing installed");
            return;
        }

        auto* exeBase = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
        const pe::ImportScanResult scan = pe::ScanImports(exeBase);
        const ImportValidationResult val = ValidateStdioImports(scan);
        if (!val.ok) {
            Log("[PluginFileMap] [error] %s: nothing installed", val.error.c_str());
            return;
        }

        struct ResolvedSlot
        {
            const HookSpec* spec;
            void** iatSlot;
            void* expected;
        };

        std::vector<ResolvedSlot> resolved;
        resolved.reserve(val.hookable.size());
        for (const auto& imp : val.hookable) {
            const HookSpec* spec = FindHookSpec(imp.funcName);
            if (!spec) {
                Log("[PluginFileMap] [error] internal mismatch: no hook spec for '%s'", imp.funcName.c_str());
                return;
            }
            void* want = reinterpret_cast<void*>(GetProcAddress(crt, spec->name));
            void* now = *imp.iatSlot;
            if (!want || now != want) {
                const std::string owner = pe::DescribeAddressModule(now);
                Log("[PluginFileMap] import slot '%s' is already hooked by %s (e.g. SLOPPY/StreamCeilingFix or another plugin): "
                    "PluginFileMap disabled cleanly to avoid conflict",
                    spec->name, owner.c_str());
                return;
            }
            resolved.push_back({ spec, imp.iatSlot, want });
        }

        RealStdio realCrt{};
        realCrt.fseeki64 = reinterpret_cast<int (*)(FILE*, long long, int)>(GetProcAddress(crt, "_fseeki64"));
        realCrt.ftelli64 = reinterpret_cast<long long (*)(FILE*)>(GetProcAddress(crt, "_ftelli64"));
        realCrt.fread = reinterpret_cast<std::size_t (*)(void*, std::size_t, std::size_t, FILE*)>(GetProcAddress(crt, "fread"));
        realCrt.feof = reinterpret_cast<int (*)(FILE*)>(GetProcAddress(crt, "feof"));
        realCrt.ferror = reinterpret_cast<int (*)(FILE*)>(GetProcAddress(crt, "ferror"));
        realCrt.clearerr = reinterpret_cast<void (*)(FILE*)>(GetProcAddress(crt, "clearerr"));
        realCrt.get_fmode = reinterpret_cast<int (*)(int*)>(GetProcAddress(crt, "_get_fmode"));
        realCrt.fileno = reinterpret_cast<int (*)(FILE*)>(GetProcAddress(crt, "_fileno"));
        realCrt.get_osfhandle = reinterpret_cast<std::intptr_t (*)(int)>(GetProcAddress(crt, "_get_osfhandle"));
        realCrt.ucrt_errno = reinterpret_cast<int* (*)()>(GetProcAddress(crt, "_errno"));

        if (!realCrt.fseeki64 || !realCrt.fread || !realCrt.fileno || !realCrt.get_osfhandle) {
            Log("[PluginFileMap] [error] ucrtbase.dll missing required helpers (_fseeki64/fread/_fileno/_get_osfhandle): nothing installed");
            return;
        }

        for (const auto& r : resolved) {
            *r.spec->orig = r.expected;
        }

        // Ensure o_fopen / o_fopen_s / o_wfopen / o_wfopen_s have valid UCRT pointers even if the exe
        // only imports a subset, so freopen on a virtual stream can fall back cleanly to UCRT for non-plugins.
        if (!o_fopen) o_fopen = reinterpret_cast<decltype(o_fopen)>(GetProcAddress(crt, "fopen"));
        if (!o_fopen_s) o_fopen_s = reinterpret_cast<decltype(o_fopen_s)>(GetProcAddress(crt, "fopen_s"));
        if (!o_wfopen) o_wfopen = reinterpret_cast<decltype(o_wfopen)>(GetProcAddress(crt, "_wfopen"));
        if (!o_wfopen_s) o_wfopen_s = reinterpret_cast<decltype(o_wfopen_s)>(GetProcAddress(crt, "_wfopen_s"));

        // Pre-allocate all runtime singletons and vectors BEFORE patching any IAT slot so the commit
        // phase cannot throw and leave live hooks behind on allocation failure.
        auto& slots = PatchedSlots();
        slots.clear();
        slots.reserve(resolved.size());

        Table().Configure(
            realCrt, g_cfg,
            [](const char* msg) { Log("%s", msg); },
            []() noexcept { return IatSlotsIntact(); },
            []() { LogFirstTamperedIatSlot(); });

        // Commit in 2 passes (I/O & close slots first, open/reopen slots last) while m_on and
        // m_virtualOpensEnabled remain FALSE, so NO virtual FILE* or tracked stream can exist if
        // any slot fails and RollbackPatchedSlots() runs!
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& r : resolved) {
                const bool isOpen = IsOpenHookName(r.spec->name);
                if ((pass == 0) == isOpen) continue;
                if (!AtomicPatchSlot(r.iatSlot, r.spec->hook, r.expected)) {
                    Log("[PluginFileMap] [error] atomic IAT patch failed for '%s' (slot changed concurrently or VirtualProtect failed): rolling back",
                        r.spec->name);
                    RollbackPatchedSlots(slots);
                    slots.clear();
                    return;
                }
                slots.push_back({ r.spec->name, r.iatSlot, r.spec->hook, r.expected });
            }
        }

        // Only enable mapped tracking and virtual opens AFTER every single IAT slot is live!
        g_installed.store(true, std::memory_order_release);
        Table().SetActive(true);
        if (g_cfg.bypassStreamCeiling) {
            Table().SetVirtualOpensEnabled(true);
        }
        const StatsSnapshot initSnap = Table().GetStats();
        Log("[PluginFileMap] installed: %zu stdio import slots patched atomically (%zu non-stream imports allowlisted); "
            "BypassStreamCeiling=%d, first %d reads verified, then 1 in %d",
            slots.size(), val.allowlistedCount, initSnap.bypassStreamCeiling ? 1 : 0,
            g_cfg.compareFirst, g_cfg.sampleEvery);
    }

    void LogSummary(const char* when)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        VerifyIatOwnership();
        const StatsSnapshot s = Table().GetStats();
        Log("[PluginFileMap] SUMMARY at %s: %s (bypassCeiling=%d), files mapped %llu (%.2f GiB), "
            "opens %llu (mapped %llu, virtual %llu [openNow %zu, peak %zu], non-binary %llu, 0-byte %llu, failed %llu), "
            "reads %llu (%.2f GiB, fallback %llu), seeks %llu, checks %llu, MISMATCHES %llu, pageErrors %llu, "
            "iatTamper %llu, handedBack %llu, crtOpenNow %zu",
            when, s.active ? "on" : "OFF", s.bypassStreamCeiling ? 1 : 0,
            static_cast<unsigned long long>(s.files), static_cast<double>(s.fileBytes) / 1073741824.0,
            static_cast<unsigned long long>(s.opens), static_cast<unsigned long long>(s.mappedOpens),
            static_cast<unsigned long long>(s.virtualOpens), s.virtualOpenNow, s.virtualPeakOpen,
            static_cast<unsigned long long>(s.notBinary), static_cast<unsigned long long>(s.zeroByteFiles),
            static_cast<unsigned long long>(s.mapFailed), static_cast<unsigned long long>(s.reads),
            static_cast<double>(s.readBytes) / 1073741824.0, static_cast<unsigned long long>(s.virtualFallbackReads),
            static_cast<unsigned long long>(s.seeks), static_cast<unsigned long long>(s.checks),
            static_cast<unsigned long long>(s.mismatches), static_cast<unsigned long long>(s.pageErrors),
            static_cast<unsigned long long>(s.iatTamperDetected), static_cast<unsigned long long>(s.handedBack),
            s.openMappedStreams);
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::pfm
