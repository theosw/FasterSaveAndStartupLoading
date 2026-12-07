#include "audio_file_found.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace plo::audio
{
    namespace
    {
        constexpr std::uint8_t kExpectedPrologue[] = {
            0x40, 0x53,
            0x48, 0x81, 0xEC, 0x80, 0x04, 0x00, 0x00,
        };

        inline char ToLowerAscii(char ch) noexcept
        {
            return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
        }

        inline bool AsciiIeqN(const char* a, const char* b, std::size_t n) noexcept
        {
            for (std::size_t i = 0; i < n; ++i) {
                if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) return false;
            }
            return true;
        }

        using AudioFileFoundFn = std::uint32_t (*)(void* self, const void* ev, void* src);
        using BsResOpenStreamFn = int (*)(const char* path, void** outStream, std::uint8_t a3, void* a4);
        using BsResRewritePathFn = const char* (*)(char* buf, std::uint32_t bufSize, const char* path, const char* prefix);
        using BsResRegAliasFn = bool (*)(const char* aliasPath, void** pStream);

        AudioFileFoundFn o_AudioFileFound = nullptr;
        BsResOpenStreamFn e_BsResOpenStream = nullptr;
        BsResRewritePathFn e_BsResRewritePath = nullptr;
        BsResRegAliasFn e_BsResRegAlias = nullptr;
        std::size_t g_streamRefCountOffset = 0;

        Config g_cfg{};
        bool g_samplePow2 = true;
        std::uint64_t g_sampleMask = 1023;
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_active{ false };

        struct Stats
        {
            std::atomic<std::uint64_t> calls{ 0 };
            std::atomic<std::uint64_t> nonAudio{ 0 };
            std::atomic<std::uint64_t> audio{ 0 };
            std::atomic<std::uint64_t> fastAlias{ 0 };
            std::atomic<std::uint64_t> rewriteFallback{ 0 };
            std::atomic<std::uint64_t> fullFallback{ 0 };
            std::atomic<std::uint64_t> checks{ 0 };
            std::atomic<std::uint64_t> mismatches{ 0 };
        } g_stats;

        inline bool ShouldSample(std::uint64_t callIdx) noexcept
        {
            if (callIdx <= static_cast<std::uint64_t>(g_cfg.compareFirst)) return true;
            if (g_cfg.sampleEvery <= 0) return false;
            return g_samplePow2 ? ((callIdx & g_sampleMask) == 0ull)
                                : ((callIdx % static_cast<std::uint64_t>(g_cfg.sampleEvery)) == 0ull);
        }

        std::uint32_t Hook_AudioFileFound(void* self, const void* ev, void* src)
        {
            if (!g_active.load(std::memory_order_acquire) || !ev) {
                return o_AudioFileFound(self, ev, src);
            }
            const char* path = *reinterpret_cast<const char* const*>(ev);
            char aliasBuf[0x104]{};
            const AliasResult cls = ClassifyAndAliasAudioPath(path, aliasBuf, sizeof(aliasBuf));

            if (cls.kind == AliasKind::FullFallback) {
                g_stats.calls.fetch_add(1, std::memory_order_relaxed);
                g_stats.fullFallback.fetch_add(1, std::memory_order_relaxed);
                return o_AudioFileFound(self, ev, src);
            }

            const std::uint64_t callIdx = g_stats.calls.fetch_add(1, std::memory_order_relaxed) + 1;
            const bool doCheck = ShouldSample(callIdx);

            if (cls.kind == AliasKind::NonAudio) {
                g_stats.nonAudio.fetch_add(1, std::memory_order_relaxed);
                if (doCheck) {
                    char dirBuf[0x100]{};
                    char extBuf[0x100]{};
                    _splitpath_s(path, nullptr, 0, dirBuf, sizeof(dirBuf), nullptr, 0, extBuf, sizeof(extBuf));
                    const bool truthAudio =
                        (_strnicmp(extBuf, ".wav", 4) == 0) ||
                        (_strnicmp(extBuf, ".xwm", 4) == 0) ||
                        (_strnicmp(extBuf, ".fuz", 4) == 0);
                    g_stats.checks.fetch_add(1, std::memory_order_relaxed);
                    if (truthAudio) {
                        g_stats.mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (g_active.exchange(false, std::memory_order_acq_rel)) {
                            Log("[AudioFileFoundFast] MISMATCH (nonAudio) path='%s' ext='%s'; disabling", path, extBuf);
                        }
                        return o_AudioFileFound(self, ev, src);
                    }
                }
                return 0u;
            }

            g_stats.audio.fetch_add(1, std::memory_order_relaxed);
            void* stream = nullptr;
            if (e_BsResOpenStream(path, &stream, 0, nullptr) == 0) {
                char truthBuf[0x104]{};  // kept alive through e_BsResRegAlias on mismatch
                const char* aliasPath = cls.aliasPath;
                if (cls.kind == AliasKind::FastAlias) {
                    g_stats.fastAlias.fetch_add(1, std::memory_order_relaxed);
                } else {
                    aliasPath = e_BsResRewritePath(aliasBuf, 0x104u, path, "music\\");
                    g_stats.rewriteFallback.fetch_add(1, std::memory_order_relaxed);
                }

                if (doCheck) {
                    char dirBuf[0x100]{};
                    char extBuf[0x100]{};
                    _splitpath_s(path, nullptr, 0, dirBuf, sizeof(dirBuf), nullptr, 0, extBuf, sizeof(extBuf));
                    const bool truthSound = (_strnicmp(dirBuf, "data\\sound\\", 11) == 0);
                    const char* truthAlias =
                        e_BsResRewritePath(truthBuf, 0x104u, path, truthSound ? "sound\\" : "music\\");
                    const bool match = (truthSound == cls.isDataSound) && (std::strcmp(aliasPath, truthAlias) == 0);
                    g_stats.checks.fetch_add(1, std::memory_order_relaxed);
                    if (!match) {
                        g_stats.mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (g_active.exchange(false, std::memory_order_acq_rel)) {
                            Log("[AudioFileFoundFast] MISMATCH (audio) path='%s' fast='%s' truth='%s'; disabling",
                                path, aliasPath, truthAlias);
                        }
                        aliasPath = truthAlias;
                    }
                }

                e_BsResRegAlias(aliasPath, &stream);
            }

            if (stream) {
                auto* refCnt = reinterpret_cast<volatile LONG*>(
                    static_cast<std::uint8_t*>(stream) + g_streamRefCountOffset);
                LONG cur = *refCnt;
                while (true) {
                    const LONG next = cur - 0x1000;
                    const LONG prev = InterlockedCompareExchange(refCnt, next, cur);
                    if (prev == cur) {
                        if ((static_cast<std::uint32_t>(next) & 0xFFFFF000u) == 0u) {
                            using DtorFn = void (*)(void*, std::uint32_t);
                            auto** vtbl = *reinterpret_cast<DtorFn**>(stream);
                            vtbl[0](stream, 1u);
                        }
                        break;
                    }
                    cur = prev;
                }
            }
            return 0u;
        }
    }  // namespace

    AliasResult ClassifyAndAliasAudioPath(const char* path, char* aliasBuf, std::size_t aliasBufSize) noexcept
    {
        AliasResult out{};
        if (!path || !path[0] || path[1] == ':') {
            out.kind = AliasKind::FullFallback;
            return out;
        }

        const char* lastSlash = nullptr;
        const char* lastDot = nullptr;
        std::size_t len = 0;
        for (const char* p = path; *p; ++p, ++len) {
            const char c = *p;
            if (c == '\\' || c == '/') {
                lastSlash = p;
                lastDot = nullptr;
            } else if (c == '.') {
                lastDot = p;
            }
        }
        if (len >= 255) {
            out.kind = AliasKind::FullFallback;
            return out;
        }

        bool isAudio = false;
        if (lastDot && lastDot[1] && lastDot[2] && lastDot[3]) {
            const char c1 = ToLowerAscii(lastDot[1]);
            const char c2 = ToLowerAscii(lastDot[2]);
            const char c3 = ToLowerAscii(lastDot[3]);
            if ((c1 == 'f' && c2 == 'u' && c3 == 'z') ||
                (c1 == 'w' && c2 == 'a' && c3 == 'v') ||
                (c1 == 'x' && c2 == 'w' && c3 == 'm')) {
                isAudio = true;
            }
        }
        if (!isAudio) {
            out.kind = AliasKind::NonAudio;
            return out;
        }

        const std::size_t dirLen = lastSlash ? static_cast<std::size_t>(lastSlash - path + 1) : 0;
        out.isDataSound = (dirLen >= 11) && AsciiIeqN(path, "data\\sound\\", 11);
        if (out.isDataSound) {
            out.kind = AliasKind::FastAlias;
            out.aliasPath = path + 5;
            return out;
        }
        if (dirLen >= 6 && AsciiIeqN(path, "music\\", 6)) {
            out.kind = AliasKind::FastAlias;
            out.aliasPath = path;
            return out;
        }
        if (dirLen >= 11 && AsciiIeqN(path, "data\\music\\", 11)) {
            out.kind = AliasKind::FastAlias;
            out.aliasPath = path + 5;
            return out;
        }
        if (dirLen >= 6 && AsciiIeqN(path, "sound\\", 6) && aliasBuf && len + 7 <= aliasBufSize) {
            bool hasMusicSeg = false;
            for (const char* q = path; *q; ++q) {
                if ((*q == '\\' || *q == '/') && q[1] &&
                    ToLowerAscii(q[1]) == 'm' &&
                    AsciiIeqN(q + 1, "music", 5) &&
                    (q[6] == '\\' || q[6] == '/')) {
                    hasMusicSeg = true;
                    break;
                }
            }
            if (!hasMusicSeg) {
                std::memcpy(aliasBuf, "music\\", 6);
                std::memcpy(aliasBuf + 6, path, len + 1);
                out.kind = AliasKind::FastAlias;
                out.aliasPath = aliasBuf;
                return out;
            }
        }

        out.kind = AliasKind::RewriteFallback;
        return out;
    }

    AudioMatch FindAndVerifyAudioFileFound(const match::PeImageView& img)
    {
        AudioMatch res;
        if (!img.text.data || !img.rdata.data || img.pdata.empty()) {
            res.error = "missing PE sections";
            return res;
        }

        static constexpr char kNeedle[] = "data\\sound\\";
        const std::size_t strOff = match::FindBytes(
            img.rdata.data, img.rdata.size, 0, img.rdata.size,
            reinterpret_cast<const std::uint8_t*>(kNeedle), sizeof(kNeedle));
        if (strOff == match::kNotFound) {
            res.error = "data\\sound\\ string not found in .rdata";
            return res;
        }
        const std::uintptr_t strRva = img.rdata.rva + strOff;

        const auto refs = match::FindRipRefs(img.text.data, img.text.rva, img.text.size, strRva);
        if (refs.size() != 1) {
            res.error = "expected exactly 1 RIP ref to data\\sound\\ (found " + std::to_string(refs.size()) + ")";
            return res;
        }

        const pe::RuntimeFuncRange* fnRange = pe::FindRuntimeFunction(img.pdata, refs[0]);
        if (!fnRange) {
            res.error = "AudioFileFound not covered by .pdata";
            return res;
        }
        const std::uintptr_t fnRva = fnRange->beginRva;
        const std::size_t fnLen = static_cast<std::size_t>(fnRange->endRva - fnRange->beginRva);
        if (!match::InRange(fnRva, img.text.rva, img.text.size) || fnLen < 0x160 || fnLen > 0x220) {
            res.error = "AudioFileFound function size out of bounds";
            return res;
        }

        const std::uint8_t* fn = img.text.data + (fnRva - img.text.rva);
        if (std::memcmp(fn, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
            res.error = "AudioFileFound prologue mismatch";
            return res;
        }

        // Expect exactly 4 direct E8 calls inside the function:
        // [0] BsResOpenStream, [1] BsResRewritePath, [2] BsResRewritePath (same target), [3] BsResRegAlias
        const auto calls = match::CollectDirectCalls(fn, fnRva, fnLen, img.text.rva, img.text.size, &img.pdata);
        if (calls.size() != 4 || calls[1].targetRva != calls[2].targetRva) {
            res.error = "AudioFileFound direct call structure mismatch";
            return res;
        }

        // Decode and verify the stream refcount offset from the release loop after BsResRegAlias:
        //   mov eax, dword ptr [rcx + disp8]         (8B 41 <off>)
        //   ...
        //   lea r8d, [rax - 1000h]                   (44 8D 80 00 F0 FF FF)
        //   lock cmpxchg dword ptr [rcx + disp8], r8d (F0 44 0F B1 41 <off>)
        static constexpr std::uint8_t kLockCmpxchgPrefix[] = {
            0x44, 0x8D, 0x80, 0x00, 0xF0, 0xFF, 0xFF,
            0xF0, 0x44, 0x0F, 0xB1, 0x41,
        };
        const std::size_t relLoopPos = match::FindBytes(
            fn, fnLen, calls[3].offset + 5, fnLen, kLockCmpxchgPrefix, sizeof(kLockCmpxchgPrefix));
        if (relLoopPos == match::kNotFound || relLoopPos + sizeof(kLockCmpxchgPrefix) >= fnLen) {
            res.error = "AudioFileFound stream release loop not matched";
            return res;
        }
        const std::size_t refOff = fn[relLoopPos + sizeof(kLockCmpxchgPrefix)];
        if (refOff != 0x0C && refOff != 0x10) {
            res.error = "unexpected AudioFileFound stream refcount offset";
            return res;
        }
        const std::uint8_t movRefSeq[3] = { 0x8B, 0x41, static_cast<std::uint8_t>(refOff) };
        if (match::FindBytes(fn, fnLen, calls[3].offset + 5, relLoopPos, movRefSeq, sizeof(movRefSeq)) == match::kNotFound) {
            res.error = "AudioFileFound stream refcount load offset mismatch";
            return res;
        }

        res.found = true;
        res.sinkRva = fnRva;
        res.sinkLen = fnLen;
        res.openStreamRva = calls[0].targetRva;
        res.rewritePathRva = calls[1].targetRva;
        res.regAliasRva = calls[3].targetRva;
        res.streamRefCountOffset = refOff;
        return res;
    }

    void Install(const match::PeImageView& img, const Config& cfg)
    {
        g_cfg = cfg;
        if (g_cfg.compareFirst < 0) g_cfg.compareFirst = 0;
        if (g_cfg.sampleEvery < 0) g_cfg.sampleEvery = 0;
        if (g_cfg.sampleEvery > 0) {
            const auto s = static_cast<std::uint64_t>(g_cfg.sampleEvery);
            g_samplePow2 = (s & (s - 1ull)) == 0ull;
            g_sampleMask = s - 1ull;
        } else {
            g_samplePow2 = false;
            g_sampleMask = 0;
        }

        if (!g_cfg.enabled) {
            Log("[AudioFileFoundFast] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        const AudioMatch m = FindAndVerifyAudioFileFound(img);
        if (!m.found) {
            Log("[AudioFileFoundFast] [warn] structural verification failed (%s): disabled cleanly", m.error.c_str());
            return;
        }

        const auto base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        e_BsResOpenStream = reinterpret_cast<BsResOpenStreamFn>(base + m.openStreamRva);
        e_BsResRewritePath = reinterpret_cast<BsResRewritePathFn>(base + m.rewritePathRva);
        e_BsResRegAlias = reinterpret_cast<BsResRegAliasFn>(base + m.regAliasRva);
        g_streamRefCountOffset = m.streamRefCountOffset;

        if (!hook::InstallPrologueDetour(
                "AudioFileFoundFast", base + m.sinkRva, &Hook_AudioFileFound, o_AudioFileFound)) {
            return;
        }

        g_active.store(true, std::memory_order_release);
        g_installed.store(true, std::memory_order_release);
        Log("[AudioFileFoundFast] installed: sink +0x%llX (open +0x%llX, rewrite +0x%llX, alias +0x%llX, streamRefOff +0x%zX)",
            static_cast<unsigned long long>(m.sinkRva),
            static_cast<unsigned long long>(m.openStreamRva),
            static_cast<unsigned long long>(m.rewritePathRva),
            static_cast<unsigned long long>(m.regAliasRva),
            m.streamRefCountOffset);
    }

    void LogSummary(const char* when)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        Log("[AudioFileFoundFast] SUMMARY at %s: %s, calls %llu (nonAudio %llu, audio %llu, fastAlias %llu, rewriteFb %llu, fullFb %llu), checks %llu, MISMATCHES %llu",
            when, g_active.load(std::memory_order_acquire) ? "on" : "OFF",
            static_cast<unsigned long long>(g_stats.calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.nonAudio.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.audio.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.fastAlias.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.rewriteFallback.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.fullFallback.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.checks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.mismatches.load(std::memory_order_relaxed)));
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::audio
