#pragma once

#include "../common/pe_utils.h"

#include <cstring>
#include <string>
#include <vector>

namespace plo::pfm
{
    enum class ImportClass
    {
        Ignore,
        Hooked,
        AllowedNonStream,
        UnknownRisk,
    };

    struct ImportValidationResult
    {
        bool ok = false;
        std::string error;
        std::vector<pe::ImportEntry> hookable;
        std::size_t allowlistedCount = 0;
    };

    inline bool IsHookedStdioName(const std::string& name)
    {
        static const char* const kHooked[] = {
            "fopen_s",
            "_wfopen_s",
            "fopen",
            "_wfopen",
            "_fsopen",
            "_wfsopen",
            "freopen",
            "freopen_s",
            "_wfreopen",
            "_wfreopen_s",
            "fclose",
            "_fcloseall",
            "fread",
            "fread_s",
            "fseek",
            "_fseeki64",
            "ftell",
            "_ftelli64",
            "fgetpos",
            "fsetpos",
            "rewind",
            "feof",
            "ferror",
            "clearerr",
            "fgetc",
            "fgets",
            "ungetc",
            "fwrite",
            "fputc",
            "fputs",
            "fgetwc",
            "fgetws",
            "fputwc",
            "fputws",
            "ungetwc",
            "fflush",
            "setvbuf",
            "_get_stream_buffer_pointers",
            "_fileno",
            "_lock_file",
            "_unlock_file",
            "__stdio_common_vfprintf",
            "__stdio_common_vfprintf_s",
            "__stdio_common_vfprintf_p",
            "__stdio_common_vfwprintf",
            "__stdio_common_vfwprintf_s",
            "__stdio_common_vfwprintf_p",
            "__stdio_common_vfscanf",
            "__stdio_common_vfwscanf",
        };
        for (const char* s : kHooked) {
            if (name == s) return true;
        }
        return false;
    }

    inline bool IsAllowlistedNonStreamStdioName(const std::string& name)
    {
        static const char* const kAllowed[] = {
            "__stdio_common_vsprintf",
            "__stdio_common_vsprintf_s",
            "__stdio_common_vsprintf_p",
            "__stdio_common_vsnprintf_s",
            "__stdio_common_vswprintf",
            "__stdio_common_vswprintf_s",
            "__stdio_common_vswprintf_p",
            "__stdio_common_vsnwprintf_s",
            "__stdio_common_vsscanf",
            "__stdio_common_vswscanf",
            "_getcwd",
            "_wgetcwd",
            "_set_fmode",
            "_get_fmode",
            "__p__commode",
            "__acrt_iob_func",
            "remove",
            "_wremove",
            "rename",
            "_wrename",
            "sprintf",
            "swprintf",
            "sscanf",
            "swscanf",
            "puts",
            "_putws",
            "printf",
            "wprintf",
            "putchar",
            "getchar",
            "perror",
            "_wperror",
            "_setmaxstdio",
            "_getmaxstdio",
            "_flushall",
            "tmpnam",
            "tmpnam_s",
            "_tempnam",
        };
        for (const char* s : kAllowed) {
            if (name == s) return true;
        }
        return false;
    }

    inline bool LooksLikeUcrtStreamApi(const std::string& name)
    {
        // Conservative filter for direct ucrtbase.dll imports so non-stdio APIs (malloc/memcpy/etc.) are ignored,
        // while any unhandled stream-taking FILE* API is caught as UnknownRisk.
        static const char* const kStreamPrefixes[] = {
            "__stdio_common_vf",
            "__stdio_common_vfw",
            "_fseek",
            "_ftell",
            "_fread",
            "_fwrite",
            "_fgetc",
            "_fputc",
            "_fgetw",
            "_fputw",
            "_unget",
            "_fopen",
            "_wfopen",
            "_freopen",
            "_wfreopen",
            "_fclose",
            "_fflush",
            "_fileno",
            "_get_stream",
            "setbuf",
            "setvbuf",
            "tmpfile",
            "getc",
            "putc",
            "getw",
            "putw",
            "_getc",
            "_putc",
            "_getw",
            "_putw",
            "fprintf",
            "fwprintf",
            "fscanf",
            "fwscanf",
            "vfprintf",
            "vfwprintf",
            "vfscanf",
            "vfwscanf",
            "clearerr_s",
            "_clearerr",
            "_feof",
            "_ferror",
            "_fgetchar",
            "_fputchar",
            "_lock_file",
            "_unlock_file",
            "_filbuf",
            "_flsbuf",
            "_filwbuf",
            "_flswbuf",
            "fwide",
        };
        for (const char* p : kStreamPrefixes) {
            if (name.rfind(p, 0) == 0) return true;
        }
        return false;
    }

    inline ImportClass ClassifyImport(const std::string& dllName, const std::string& funcName)
    {
        const std::string dll = pe::ToLowerAscii(dllName);
        const bool isStdioApiSet = (dll.rfind("api-ms-win-crt-stdio-", 0) == 0);
        const bool isFilesystemApiSet = (dll.rfind("api-ms-win-crt-filesystem-", 0) == 0);
        const bool isUcrt = (dll == "ucrtbase.dll");

        // AE 1.6+/1.7+ imports _lock_file/_unlock_file (which take FILE*) via api-ms-win-crt-filesystem-l1-1-0.dll.
        if (isFilesystemApiSet) {
            if (funcName == "_lock_file" || funcName == "_unlock_file") {
                return ImportClass::Hooked;
            }
            return ImportClass::Ignore;
        }
        if (!isStdioApiSet && !isUcrt) return ImportClass::Ignore;

        if (IsHookedStdioName(funcName)) return ImportClass::Hooked;
        if (IsAllowlistedNonStreamStdioName(funcName)) return ImportClass::AllowedNonStream;
        if (isStdioApiSet || LooksLikeUcrtStreamApi(funcName)) return ImportClass::UnknownRisk;
        return ImportClass::Ignore;
    }

    inline ImportValidationResult ValidateStdioImports(const pe::ImportScanResult& scan)
    {
        ImportValidationResult out;
        if (!scan.ok) {
            out.error = "PE import scan failed: " + scan.diagnostic;
            return out;
        }
        if (scan.hasMissingOftStdio) {
            out.error = "unsupported PE import descriptor without OriginalFirstThunk: " + scan.diagnostic;
            return out;
        }
        if (scan.hasOrdinalStdio) {
            out.error = "unsupported ordinal stdio import: " + scan.diagnostic;
            return out;
        }
        if (scan.hasDelayLoadStdio) {
            out.error = "unsupported delay-loaded stdio import: " + scan.diagnostic;
            return out;
        }

        bool hasOpen = false;
        bool hasClose = false;
        bool hasRead = false;
        bool hasSeek = false;

        for (const auto& imp : scan.entries) {
            const ImportClass cls = ClassifyImport(imp.dllName, imp.funcName);
            if (cls == ImportClass::Ignore) continue;
            if (cls == ImportClass::AllowedNonStream) {
                ++out.allowlistedCount;
                continue;
            }
            if (cls == ImportClass::UnknownRisk) {
                out.error = "unrecognized stdio import '" + imp.funcName + "' in " + imp.dllName;
                return out;
            }
            if (imp.funcName == "fopen" || imp.funcName == "fopen_s" || imp.funcName == "_wfopen" || imp.funcName == "_wfopen_s") {
                hasOpen = true;
            } else if (imp.funcName == "fclose") {
                hasClose = true;
            } else if (imp.funcName == "fread") {
                hasRead = true;
            } else if (imp.funcName == "fseek" || imp.funcName == "_fseeki64") {
                hasSeek = true;
            }
            out.hookable.push_back(imp);
        }

        if (!hasOpen || !hasClose || !hasRead || !hasSeek) {
            out.error = "executable missing required stdio imports (open/close/read/seek)";
            return out;
        }

        out.ok = true;
        return out;
    }
}  // namespace plo::pfm
