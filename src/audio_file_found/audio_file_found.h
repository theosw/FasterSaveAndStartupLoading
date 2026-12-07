#pragma once

#include "../common/matcher_utils.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace plo::audio
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 1024;
    };

    struct AudioMatch
    {
        bool found = false;
        std::uintptr_t sinkRva = 0;
        std::size_t sinkLen = 0;
        std::uintptr_t openStreamRva = 0;
        std::uintptr_t rewritePathRva = 0;
        std::uintptr_t regAliasRva = 0;
        std::size_t streamRefCountOffset = 0;
        std::string error;
    };

    enum class AliasKind
    {
        NonAudio,
        FullFallback,
        FastAlias,
        RewriteFallback,
    };

    struct AliasResult
    {
        AliasKind kind = AliasKind::NonAudio;
        bool isDataSound = false;
        const char* aliasPath = nullptr;  // points into input path or caller's aliasBuf
    };

    // Pure, testable path classifier matching Skyrim's BSResourceFileFoundEvent audio sink.
    AliasResult ClassifyAndAliasAudioPath(const char* path, char* aliasBuf, std::size_t aliasBufSize) noexcept;

    // Pure, testable structural matcher across SE 1.5.97, AE 1.6.x, and AE 1.7.x.
    AudioMatch FindAndVerifyAudioFileFound(const match::PeImageView& img);

    void Install(const match::PeImageView& img, const Config& cfg);
    void LogSummary(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::audio
