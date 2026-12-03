#include "add_child_matcher.h"

#include "../common/pe_utils.h"

#include <cstring>

namespace plo::epi
{
    namespace
    {
        // Verified identical prologue in SE 1.5.97, AE 1.6.1170, and AE 1.7.104:
        // push rbx; push rbp; push rsi; push rdi; push r12; push r14; push r15;
        // sub rsp, 30h; mov qword ptr [rsp+20h], -2; mov r14, rdx; mov rbp, rcx
        constexpr std::uint8_t kPrologue[] = {
            0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x83, 0xEC, 0x30,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
            0x4C, 0x8B, 0xF2,
            0x48, 0x8B, 0xE9,
        };

        // mov edx, 0x37 (kExtraEnableStateChildren); mov rcx, rbp; call rel32
        constexpr std::uint8_t kGetByTypePrefix[] = {
            0xBA, 0x37, 0x00, 0x00, 0x00,
            0x48, 0x8B, 0xCD,
            0xE8,
        };

        // Complete head-insert sequence proving tail-hiding invariant (copies old head->handle into new node,
        // links new node ahead of old head->next, updates head->next, writes new handle to head->handle):
        // test rax, rax; jz +0x0A; mov ecx, [rsi]; mov [rax], ecx; mov [rax+8], r12; jmp +3; mov rdx, r12;
        // mov rax, [rsi+8]; mov [rdx+8], rax; mov [rsi+8], rdx; mov eax, [r14]; mov [rsi], eax
        constexpr std::uint8_t kInsertSeq[] = {
            0x48, 0x85, 0xC0,
            0x74, 0x0A,
            0x8B, 0x0E,
            0x89, 0x08,
            0x4C, 0x89, 0x60, 0x08,
            0xEB, 0x03,
            0x49, 0x8B, 0xD4,
            0x48, 0x8B, 0x46, 0x08,
            0x48, 0x89, 0x42, 0x08,
            0x48, 0x89, 0x56, 0x08,
            0x41, 0x8B, 0x06,
            0x89, 0x06,
        };

        // test rbx, rbx; jz +9; mov rcx, rbx; call rel32
        constexpr std::uint8_t kUnlockPrefix[] = {
            0x48, 0x85, 0xDB,
            0x74, 0x09,
            0x48, 0x8B, 0xCB,
            0xE8,
        };

        // Exact epilogue (identical in SE 1.5.97, AE 1.6.1170, and AE 1.7.104):
        // add rsp, 30h; pop r15; pop r14; pop r12; pop rdi; pop rsi; pop rbp; pop rbx; ret
        constexpr std::uint8_t kEpilogue[] = {
            0x48, 0x83, 0xC4, 0x30,
            0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5C,
            0x5F, 0x5E, 0x5D, 0x5B,
            0xC3,
        };

        std::size_t FindBytes(
            const std::uint8_t* hay, std::size_t hayLen, std::size_t start, std::size_t end,
            const std::uint8_t* needle, std::size_t needleLen) noexcept
        {
            if (end > hayLen) end = hayLen;
            if (start >= end || needleLen == 0 || end - start < needleLen) return static_cast<std::size_t>(-1);
            for (std::size_t i = start; i + needleLen <= end; ++i) {
                if (std::memcmp(hay + i, needle, needleLen) == 0) return i;
            }
            return static_cast<std::size_t>(-1);
        }

        std::int32_t ReadI32(const std::uint8_t* p) noexcept
        {
            std::int32_t v = 0;
            std::memcpy(&v, p, sizeof(v));
            return v;
        }

        bool InTextRange(std::uintptr_t rva, std::uintptr_t textRva, std::size_t textSize) noexcept
        {
            return rva >= textRva && (rva - textRva) < textSize;
        }

        // Every genuine AddChild call site in 1.5.97, 1.6.1170, and 1.7.104 passes &refr->extraList
        // via `lea rcx, [reg+0x70]` (48 8D 4x 70, where x in {0x48..0x4F, x != 0x4C}) either immediately
        // before E8 (`mov rdx, rax; lea rcx, [reg+0x70]; call`) or right before `lea rdx, [rbp+disp8]; call`.
        bool HasExpectedCallerContext(
            const std::uint8_t* textBytes, std::size_t callOffset, std::size_t minCallerOffset) noexcept
        {
            // Pattern A (Caller 1: extra-data link resolve): 48 8D 4? 70  48 8D 55 ??  E8
            if (callOffset >= minCallerOffset + 8 &&
                textBytes[callOffset - 8] == 0x48 && textBytes[callOffset - 7] == 0x8D &&
                (textBytes[callOffset - 6] & 0xF8) == 0x48 && textBytes[callOffset - 6] != 0x4C &&
                textBytes[callOffset - 5] == 0x70 &&
                textBytes[callOffset - 4] == 0x48 && textBytes[callOffset - 3] == 0x8D &&
                textBytes[callOffset - 2] == 0x55) {
                return true;
            }
            // Pattern B (Caller 2: ref runtime / load-game wiring): 48 8B D0  48 8D 4? 70  E8
            if (callOffset >= minCallerOffset + 7 &&
                textBytes[callOffset - 7] == 0x48 && textBytes[callOffset - 6] == 0x8B &&
                textBytes[callOffset - 5] == 0xD0 &&
                textBytes[callOffset - 4] == 0x48 && textBytes[callOffset - 3] == 0x8D &&
                (textBytes[callOffset - 2] & 0xF8) == 0x48 && textBytes[callOffset - 2] != 0x4C &&
                textBytes[callOffset - 1] == 0x70) {
                return true;
            }
            return false;
        }
    }  // namespace

    AddChildMatch VerifyAddChildFunctionBody(
        const std::uint8_t* fn, std::size_t maxLen, std::uintptr_t fnRva)
    {
        AddChildMatch res;
        if (!fn || maxLen < 0x160) {
            res.error = "function slice too small";
            return res;
        }

        // 1. Prologue
        if (std::memcmp(fn, kPrologue, sizeof(kPrologue)) != 0) {
            res.error = "prologue mismatch";
            return res;
        }

        // 2. lea rbx, [rbp + lockOff] (48 8D 5D imm8) followed by mov rcx, rbx; call LockForWrite
        constexpr std::uint8_t kLeaRbxRbp[] = { 0x48, 0x8D, 0x5D };
        const std::size_t leaPos = FindBytes(fn, maxLen, 0x30, 0x70, kLeaRbxRbp, sizeof(kLeaRbxRbp));
        if (leaPos == static_cast<std::size_t>(-1) || leaPos + 4 > maxLen) {
            res.error = "missing lea rbx, [rbp+lockOff]";
            return res;
        }
        const std::size_t lockOff = fn[leaPos + 3];
        if (lockOff != 0x10 && lockOff != 0x18) {
            res.error = "unexpected ExtraDataList lock offset";
            return res;
        }

        constexpr std::uint8_t kCallRbx[] = { 0x48, 0x8B, 0xCB, 0xE8 };
        const std::size_t lockCallPos = FindBytes(fn, maxLen, leaPos + 4, leaPos + 20, kCallRbx, sizeof(kCallRbx));
        if (lockCallPos == static_cast<std::size_t>(-1) || lockCallPos + 8 > maxLen) {
            res.error = "missing LockForWrite call";
            return res;
        }
        const std::uintptr_t lockWriteRva =
            static_cast<std::uintptr_t>(static_cast<std::intptr_t>(fnRva + lockCallPos + 3 + 5) + ReadI32(fn + lockCallPos + 4));

        // 3. mov edx, 0x37; mov rcx, rbp; call GetByType
        const std::size_t getPos = FindBytes(fn, maxLen, lockCallPos + 8, 0xB0, kGetByTypePrefix, sizeof(kGetByTypePrefix));
        if (getPos == static_cast<std::size_t>(-1) || getPos + sizeof(kGetByTypePrefix) + 4 > maxLen) {
            res.error = "missing GetByType(0x37) call";
            return res;
        }
        const std::size_t getE8 = getPos + sizeof(kGetByTypePrefix) - 1;
        const std::uintptr_t getByTypeRva =
            static_cast<std::uintptr_t>(static_cast<std::intptr_t>(fnRva + getE8 + 5) + ReadI32(fn + getE8 + 1));

        // 4. add rsi, 0x10 (inline head offset) followed by duplicate walk loop
        constexpr std::uint8_t kAddRsiHead[] = { 0x48, 0x83, 0xC6, 0x10 };
        const std::size_t headPos = FindBytes(fn, maxLen, getPos + 12, 0x150, kAddRsiHead, sizeof(kAddRsiHead));
        if (headPos == static_cast<std::size_t>(-1)) {
            res.error = "missing add rsi, 0x10 (head offset)";
            return res;
        }
        constexpr std::uint8_t kWalkTail[] = { 0x48, 0x8B, 0x40, 0x08, 0x48, 0x85, 0xC0, 0x75, 0xF3 };
        const std::size_t walkTailPos = FindBytes(fn, maxLen, headPos + 4, headPos + 32, kWalkTail, sizeof(kWalkTail));
        if (walkTailPos == static_cast<std::size_t>(-1) || walkTailPos < 4 ||
            fn[walkTailPos - 4] != 0x39 || fn[walkTailPos - 3] != 0x08 || fn[walkTailPos - 2] != 0x74) {
            res.error = "duplicate walk loop bytes did not match analysed layout";
            return res;
        }

        // 5. Head-insert sequence
        const std::size_t insPos = FindBytes(fn, maxLen, walkTailPos + sizeof(kWalkTail), 0x1D0, kInsertSeq, sizeof(kInsertSeq));
        if (insPos == static_cast<std::size_t>(-1)) {
            res.error = "head-insert sequence did not match analysed tail-hiding invariant";
            return res;
        }

        // 6. UnlockForWrite + exact epilogue
        const std::size_t unlockPos = FindBytes(fn, maxLen, insPos + sizeof(kInsertSeq), insPos + sizeof(kInsertSeq) + 32,
                                                kUnlockPrefix, sizeof(kUnlockPrefix));
        if (unlockPos == static_cast<std::size_t>(-1) || unlockPos + sizeof(kUnlockPrefix) + 4 > maxLen) {
            res.error = "missing UnlockForWrite call";
            return res;
        }
        const std::size_t unlockE8 = unlockPos + sizeof(kUnlockPrefix) - 1;
        const std::uintptr_t unlockWriteRva =
            static_cast<std::uintptr_t>(static_cast<std::intptr_t>(fnRva + unlockE8 + 5) + ReadI32(fn + unlockE8 + 1));

        const std::size_t epiPos = FindBytes(fn, maxLen, unlockE8 + 5, unlockE8 + 40, kEpilogue, sizeof(kEpilogue));
        if (epiPos == static_cast<std::size_t>(-1)) {
            res.error = "missing analysed epilogue";
            return res;
        }

        res.found = true;
        res.addChildRva = fnRva;
        res.addChildLen = epiPos + sizeof(kEpilogue);
        res.addChildHash = pe::Fnv1a64(fn, res.addChildLen);
        res.listLockOffset = lockOff;
        res.headOffset = 0x10;
        res.lockWriteRva = lockWriteRva;
        res.getByTypeRva = getByTypeRva;
        res.unlockWriteRva = unlockWriteRva;
        return res;
    }

    AddChildMatch FindAndVerifyAddChild(
        const std::uint8_t* textBytes,
        std::uintptr_t textRva,
        std::size_t textSize,
        const std::vector<pe::RuntimeFuncRange>* pdataFuncs)
    {
        AddChildMatch result;
        if (!textBytes || textSize < 0x200) {
            result.error = "invalid .text section";
            return result;
        }

        const bool usePdata = pdataFuncs && !pdataFuncs->empty();

        std::vector<AddChildMatch> candidates;
        std::size_t pos = 0;
        while (pos + sizeof(kPrologue) < textSize) {
            const std::size_t hit = FindBytes(textBytes, textSize, pos, textSize, kPrologue, sizeof(kPrologue));
            if (hit == static_cast<std::size_t>(-1)) break;

            const std::uintptr_t fnRva = textRva + hit;
            const pe::RuntimeFuncRange* fnRange = usePdata ? pe::FindRuntimeFunction(*pdataFuncs, fnRva) : nullptr;
            if (!usePdata || fnRange != nullptr) {
                std::size_t avail = textSize - hit;
                if (fnRange != nullptr) {
                    const std::size_t fnAvail = static_cast<std::size_t>(fnRange->endRva - fnRva);
                    if (fnAvail < avail) avail = fnAvail;
                }
                const std::size_t slice = avail > 0x220 ? 0x220 : avail;
                AddChildMatch m = VerifyAddChildFunctionBody(textBytes + hit, slice, fnRva);
                if (m.found) {
                    // Validate decoded helper targets lie within executable .text bounds.
                    if (InTextRange(m.lockWriteRva, textRva, textSize) &&
                        InTextRange(m.getByTypeRva, textRva, textSize) &&
                        InTextRange(m.unlockWriteRva, textRva, textSize)) {
                        candidates.push_back(std::move(m));
                    }
                }
            }
            pos = hit + 1;
        }

        if (candidates.empty()) {
            result.error = "no matching ExtraEnableStateChildren::AddChild function found in .text";
            return result;
        }
        if (candidates.size() > 1) {
            result.error = "multiple AddChild candidates matched in .text (ambiguous)";
            return result;
        }

        result = std::move(candidates.front());

        // Scan .text for verified direct E8 calls (and any E9 tail-jumps) targeting addChildRva.
        for (std::size_t i = 0; i + 5 <= textSize; ++i) {
            const std::uint8_t op = textBytes[i];
            if (op != 0xE8 && op != 0xE9) continue;
            const std::uintptr_t siteRva = textRva + i;
            const std::uintptr_t target =
                static_cast<std::uintptr_t>(static_cast<std::intptr_t>(siteRva + 5) + ReadI32(textBytes + i + 1));
            if (target != result.addChildRva) continue;

            std::size_t minCallerOffset = 0;
            if (usePdata) {
                const pe::RuntimeFuncRange* callerRange = pe::FindRuntimeFunction(*pdataFuncs, siteRva);
                if (!callerRange || siteRva + 5 > callerRange->endRva) {
                    ++result.ignoredNonCallerHits;
                    continue;
                }
                if (callerRange->beginRva > textRva) {
                    minCallerOffset = static_cast<std::size_t>(callerRange->beginRva - textRva);
                }
            }

            // Count every E9 tail-jump inside a valid .pdata function regardless of caller-arg register setup.
            if (op == 0xE9) {
                ++result.tailJumpCount;
                continue;
            }

            if (!HasExpectedCallerContext(textBytes, i, minCallerOffset)) {
                ++result.ignoredNonCallerHits;
                continue;
            }

            result.callSiteRvas.push_back(siteRva);
        }

        if (result.callSiteRvas.size() != 2) {
            result.found = false;
            result.error = "expected exactly 2 verified AddChild call sites in .text (found " +
                           std::to_string(result.callSiteRvas.size()) + ")";
            return result;
        }

        return result;
    }
}  // namespace plo::epi
