#pragma once

#include <cstdint>

namespace plo::dyncast
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 128;
        int sampleEvery = 1024;
        bool activeAfterDataLoad = false;
    };

    // Exposed for CTest SEH verification.
    bool TryReadVtable(const void* inptr, const void** outVtable) noexcept;

    void Install(const Config& cfg);
    void OnDataLoaded();
    void LogSummary(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::dyncast
