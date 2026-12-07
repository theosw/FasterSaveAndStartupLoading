#pragma once

#include <cstdint>

namespace plo::prefetch
{
    struct Config
    {
        bool enabled = true;
        int maxPrefetchMB = 2048;
        int minFreeRamMB = 4096;
        bool includeCoreBsas = true;
    };

    void Configure(const Config& cfg);
    void OnInputLoaded();
    void OnDataLoaded();
}  // namespace plo::prefetch
