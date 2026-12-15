#pragma once

#include "pe_utils.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace plo::match
{
    inline constexpr std::size_t kNotFound = static_cast<std::size_t>(-1);

    inline std::int32_t ReadI32(const std::uint8_t* p) noexcept
    {
        std::int32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }

    inline std::uint32_t ReadU32(const std::uint8_t* p) noexcept
    {
        std::uint32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }

    inline bool InRange(std::uintptr_t rva, std::uintptr_t baseRva, std::size_t size) noexcept
    {
        return rva >= baseRva && (rva - baseRva) < size;
    }

    inline std::uintptr_t DecodeRel32(std::uintptr_t nextInstrRva, const std::uint8_t* dispPtr) noexcept
    {
        return static_cast<std::uintptr_t>(
            static_cast<std::intptr_t>(nextInstrRva) + static_cast<std::intptr_t>(ReadI32(dispPtr)));
    }

    inline std::size_t FindBytes(
        const std::uint8_t* hay,
        std::size_t hayLen,
        std::size_t start,
        std::size_t end,
        const std::uint8_t* needle,
        std::size_t needleLen) noexcept
    {
        if (!hay || !needle || needleLen == 0) return kNotFound;
        if (end > hayLen) end = hayLen;
        if (start >= end || (end - start) < needleLen) return kNotFound;
        const std::size_t limit = end - needleLen;
        const std::uint8_t first = needle[0];
        for (std::size_t i = start; i <= limit; ++i) {
            if (hay[i] == first && std::memcmp(hay + i, needle, needleLen) == 0) {
                return i;
            }
        }
        return kNotFound;
    }

    struct DirectCall
    {
        std::size_t offset = 0;
        std::uintptr_t siteRva = 0;
        std::uintptr_t targetRva = 0;
    };

    // Scans a function slice for E8 direct relative calls targeting inside [textRva, textRva + textSize).
    // When pdata is provided, only targets that match an exact .pdata function start are accepted,
    // filtering out stray 0xE8 bytes inside instruction displacements/immediates.
    inline std::vector<DirectCall> CollectDirectCalls(
        const std::uint8_t* fn,
        std::uintptr_t fnRva,
        std::size_t fnLen,
        std::uintptr_t textRva,
        std::size_t textSize,
        const std::vector<pe::RuntimeFuncRange>* pdata = nullptr)
    {
        std::vector<DirectCall> out;
        if (!fn || fnLen < 5) return out;
        for (std::size_t i = 0; i + 5 <= fnLen; ++i) {
            if (fn[i] != 0xE8) continue;
            const std::uintptr_t siteRva = fnRva + i;
            const std::uintptr_t tgt = DecodeRel32(siteRva + 5, fn + i + 1);
            if (!InRange(tgt, textRva, textSize)) continue;
            if (pdata && !pdata->empty()) {
                const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(*pdata, tgt);
                if (!rng || rng->beginRva != tgt) continue;
            }
            out.push_back({ i, siteRva, tgt });
        }
        return out;
    }

    // Finds RIP-relative LEA/MOV/CMP instructions in .text that reference targetRva.
    // Returns the RVA of the ModRM byte's opcode (the instruction byte immediately preceding ModRM).
    inline std::vector<std::uintptr_t> FindRipRefs(
        const std::uint8_t* textBytes,
        std::uintptr_t textRva,
        std::size_t textSize,
        std::uintptr_t targetRva)
    {
        std::vector<std::uintptr_t> refs;
        if (!textBytes || textSize < 7) return refs;
        for (std::size_t i = 2; i + 4 <= textSize; ++i) {
            // RIP-relative ModRM has mod=00, rm=101 -> (modrm & 0xC7) == 0x05.
            if ((textBytes[i - 1] & 0xC7u) != 0x05u) continue;
            const std::uint8_t op = textBytes[i - 2];
            if (op != 0x8D && op != 0x8B && op != 0x89 && op != 0x83 && op != 0x39 && op != 0x3B) {
                continue;
            }
            const std::uintptr_t nextRva = textRva + i + 4;
            if (DecodeRel32(nextRva, textBytes + i) == targetRva) {
                refs.push_back(textRva + i - 2);
            }
        }
        return refs;
    }

    // Computes an instruction-aligned stolen prologue length >= 5 bytes for standard MSVC x64 prologues
    // containing zero RIP-relative displacements or control-flow instructions.
    // Returns 0 if the prologue starts with an existing hook (E9/EB/E8/FF/CC) or an unrecognized opcode.
    inline std::size_t MeasureSafePrologueLen(const std::uint8_t* fn, std::size_t maxLen) noexcept
    {
        if (!fn || maxLen < 5) return 0;
        const std::uint8_t first = fn[0];
        if (first == 0xE9 || first == 0xEB || first == 0xE8 || first == 0xFF || first == 0xCC) {
            return 0;
        }

        std::size_t pos = 0;
        while (pos < 5 && pos < maxLen) {
            const std::uint8_t b0 = fn[pos];

            // Single-byte push reg (50..57)
            if (b0 >= 0x50 && b0 <= 0x57) {
                pos += 1;
                continue;
            }

            // REX prefix (40..4F)
            if ((b0 & 0xF0u) == 0x40u) {
                if (pos + 1 >= maxLen) return 0;
                const std::uint8_t b1 = fn[pos + 1];

                // REX + push reg (40 50..57 / 41 50..57)
                if (b1 >= 0x50 && b1 <= 0x57) {
                    pos += 2;
                    continue;
                }

                // sub rsp, imm8 (48 83 EC imm8)
                if (b0 == 0x48 && b1 == 0x83 && pos + 4 <= maxLen && fn[pos + 2] == 0xEC) {
                    pos += 4;
                    continue;
                }

                // sub rsp, imm32 (48 81 EC imm32)
                if (b0 == 0x48 && b1 == 0x81 && pos + 7 <= maxLen && fn[pos + 2] == 0xEC) {
                    pos += 7;
                    continue;
                }

                // mov r11, rsp (4C 8B DC) or mov reg, reg (48/49/4C/4D 8B/89 ModRM[mod=11])
                if ((b1 == 0x8B || b1 == 0x89) && pos + 3 <= maxLen) {
                    const std::uint8_t modrm = fn[pos + 2];
                    const std::uint8_t mod = (modrm >> 6) & 0x3u;
                    const std::uint8_t rm = modrm & 0x7u;
                    if (mod == 3u) {
                        pos += 3;
                        continue;
                    }
                    // mov [rsp + disp8], reg  (48/4C/44 89 [mod=01, rm=100] 24 disp8)
                    if (mod == 1u && rm == 4u && pos + 5 <= maxLen && fn[pos + 3] == 0x24) {
                        pos += 5;
                        continue;
                    }
                    // mov [r11 + disp8], reg  (45/49/4D 89 [mod=01, rm=011] disp8)
                    if (mod == 1u && rm == 3u && (b0 & 0x01u) != 0 && pos + 4 <= maxLen) {
                        pos += 4;
                        continue;
                    }
                    // mov [rax + disp8], reg  (44/48/4C 89 [mod=01, rm=000] disp8)
                    if (mod == 1u && rm == 0u && (b0 & 0x01u) == 0 && pos + 4 <= maxLen) {
                        pos += 4;
                        continue;
                    }
                }

                return 0;
            }

            // 32-bit mov [rsp + disp8], reg (89 [mod=01, rm=100] 24 disp8)
            if (b0 == 0x89 && pos + 4 <= maxLen) {
                const std::uint8_t modrm = fn[pos + 1];
                if (((modrm >> 6) & 0x3u) == 1u && (modrm & 0x7u) == 4u && fn[pos + 2] == 0x24) {
                    pos += 4;
                    continue;
                }
            }

            return 0;
        }

        return (pos >= 5 && pos <= 16) ? pos : 0;
    }

    struct PeImageView
    {
        const std::uint8_t* imageBase = nullptr;
        pe::SectionView text{};
        pe::SectionView rdata{};
        std::vector<pe::RuntimeFuncRange> pdata;
    };

    inline bool BuildImageView(const std::uint8_t* imageBase, PeImageView& out)
    {
        out = {};
        if (!imageBase) return false;
        out.imageBase = imageBase;
        out.text = pe::FindSection(imageBase, ".text");
        out.rdata = pe::FindSection(imageBase, ".rdata");
        out.pdata = pe::ReadRuntimeFunctions(imageBase);
        return out.text.data != nullptr && out.text.size > 0 && !out.pdata.empty();
    }
}  // namespace plo::match
