#pragma once

#include "../common/pe_utils.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace plo::epi
{
    struct AddChildMatch
    {
        bool found = false;
        std::string error;

        std::uintptr_t addChildRva = 0;
        std::size_t addChildLen = 0;
        std::uint64_t addChildHash = 0;

        std::size_t listLockOffset = 0;  // 0x10 on SE 1.5.97, 0x18 on AE 1.6.629+ / 1.7.x
        std::size_t headOffset = 0;      // 0x10 (ExtraEnableStateChildren::children)

        std::uintptr_t lockWriteRva = 0;
        std::uintptr_t getByTypeRva = 0;
        std::uintptr_t unlockWriteRva = 0;

        std::vector<std::uintptr_t> callSiteRvas;
        std::size_t tailJumpCount = 0;
        std::size_t ignoredNonCallerHits = 0;
    };

    // Structurally locates and verifies Skyrim's ExtraEnableStateChildren AddChild function
    // directly within the executable's .text section (optionally constrained by .pdata RUNTIME_FUNCTION
    // bounds when available). Works across SE 1.5.97, AE 1.6.x, and AE 1.7.x with zero hardcoded RVAs
    // and zero Address Library dependency.
    AddChildMatch FindAndVerifyAddChild(
        const std::uint8_t* textBytes,
        std::uintptr_t textRva,
        std::size_t textSize,
        const std::vector<pe::RuntimeFuncRange>* pdataFuncs = nullptr);

    // Verifies a standalone function byte slice (used by portable unit tests for 1.5.97 / 1.6.1170 / 1.7.104).
    AddChildMatch VerifyAddChildFunctionBody(
        const std::uint8_t* fnBytes, std::size_t maxLen, std::uintptr_t fnRva);
}  // namespace plo::epi
