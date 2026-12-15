#include "all_forms_presize.h"

#include "../common/detour.h"
#include "../common/logger.h"
#include "../form_array_batch/form_array_batch.h"

#include <atomic>
#include <cstring>
#include <unordered_set>

namespace plo::allforms
{
    namespace
    {
        // Exact 24-byte prologue of BSTHashMap<FormID, TESForm*>::grow on AE 1.6.1170 / 1.7.104:
        //   push rbx; push rbp; push r12; push r13; push r15; sub rsp, 30h;
        //   mov r15d, [rcx+04h] (capacity); mov rbp, rcx; mov r12, [rcx+20h] (buckets)
        constexpr std::uint8_t kAllFormsGrowPrologue[] = {
            0x40, 0x53, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57,
            0x48, 0x83, 0xEC, 0x30,
            0x44, 0x8B, 0x79, 0x04,
            0x48, 0x8B, 0xE9,
            0x4C, 0x8B, 0x61, 0x20,
        };

        // Entry size 0x18 allocation: lea rdx, [rax+rax*2]; shl rdx, 3
        constexpr std::uint8_t kEntrySize24Sig[] = {
            0x48, 0x8D, 0x14, 0x40, 0x48, 0xC1, 0xE2, 0x03,
        };

        // Bucket next-pointer zeroing loop stride 0x18: lea rax, [rax+18h]; add ebx, -1; jne -12
        constexpr std::uint8_t kZeroLoop24Sig[] = {
            0x48, 0x8D, 0x40, 0x18, 0x83, 0xC3, 0xFF, 0x75, 0xF4,
        };

        // Rehash 32-bit key load + call BSCRC32<uint32_t>:
        //   mov edx, [r14]; lea rcx, [rsp+60h]; call <rel32>
        constexpr std::uint8_t kRehashU32CallSig[] = {
            0x41, 0x8B, 0x16, 0x48, 0x8D, 0x4C, 0x24, 0x60, 0xE8,
        };

        // BSCRC32<uint32_t> prologue (with 4-byte RIP disp wildcard at +11..+14):
        //   mov [rsp+8], rbx; movzx eax, dl; lea rbx, [rip+crcTable]; mov r11, rcx; mov r10d, edx; shr r10d, ...
        bool IsVerifiedHashU32(const match::PeImageView& img, std::uintptr_t fnRva) noexcept
        {
            if (!match::InRange(fnRva, img.text.rva, img.text.size)) return false;
            const std::size_t off = fnRva - img.text.rva;
            if (off + 24 > img.text.size) return false;
            const std::uint8_t* p = img.text.data + off;
            return p[0] == 0x48 && p[1] == 0x89 && p[2] == 0x5C && p[3] == 0x24 && p[4] == 0x08 &&
                   p[5] == 0x0F && p[6] == 0xB6 && p[7] == 0xC2 &&
                   p[8] == 0x48 && p[9] == 0x8D && p[10] == 0x1D &&
                   p[15] == 0x4C && p[16] == 0x8B && p[17] == 0xD9 &&
                   p[18] == 0x44 && p[19] == 0x8B && p[20] == 0xD2 &&
                   p[21] == 0x41 && p[22] == 0xC1 && p[23] == 0xEA;
        }

        const std::uint8_t* FindSubseq(
            const std::uint8_t* hay, std::size_t hayLen,
            const std::uint8_t* needle, std::size_t needleLen) noexcept
        {
            if (!hay || !needle || needleLen == 0 || hayLen < needleLen) return nullptr;
            for (std::size_t i = 0; i + needleLen <= hayLen; ++i) {
                if (std::memcmp(hay + i, needle, needleLen) == 0) {
                    return hay + i;
                }
            }
            return nullptr;
        }

        // Verify that gRng is a genuine BSTHashMap<uint32_t, 8-byte-ptr>::grow function:
        // prologue + 0x18 entry allocation + 0x18 zero-loop stride + 32-bit key CRC32 rehash call.
        bool IsVerifiedAllFormsGrow(const match::PeImageView& img, const pe::RuntimeFuncRange* gRng) noexcept
        {
            if (!gRng || !match::InRange(gRng->beginRva, img.text.rva, img.text.size)) return false;
            const std::size_t gLen = gRng->endRva - gRng->beginRva;
            if (gLen < 0x70 || gLen > 0xD0) return false;
            const std::size_t gOff = gRng->beginRva - img.text.rva;
            // Rehash loop lives in the cold/split chunk immediately following the primary .pdata range.
            if (gOff + 0x140 > img.text.size) return false;

            const std::uint8_t* base = img.text.data + gOff;
            if (std::memcmp(base, kAllFormsGrowPrologue, sizeof(kAllFormsGrowPrologue)) != 0) return false;
            if (!FindSubseq(base + 0x40, 0x38, kEntrySize24Sig, sizeof(kEntrySize24Sig))) return false;
            if (!FindSubseq(base + 0x70, 0x30, kZeroLoop24Sig, sizeof(kZeroLoop24Sig))) return false;

            const std::uint8_t* hPos = FindSubseq(base + 0x90, 0x90, kRehashU32CallSig, sizeof(kRehashU32CallSig));
            if (!hPos) return false;
            const std::size_t callOff = static_cast<std::size_t>(hPos - base) + (sizeof(kRehashU32CallSig) - 1);
            if (gOff + callOff + 5 > img.text.size) return false;
            const std::uintptr_t hashFnRva = match::DecodeRel32(gRng->beginRva + callOff + 5, base + callOff + 1);
            return IsVerifiedHashU32(img, hashFnRva);
        }

        using LoadFilesFn = std::uintptr_t (*)(void* dataHandler, std::uint8_t a2);

        Config g_cfg{};
        std::uintptr_t g_base = 0;
        MatchResult g_match{};
        LoadFilesFn g_origLoadFiles = nullptr;
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_done{ false };
        PresizeOutcome g_outcome{};

        double NowMs() noexcept
        {
            LARGE_INTEGER freq{};
            LARGE_INTEGER cnt{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&cnt);
            return freq.QuadPart ? (static_cast<double>(cnt.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
        }

        std::uintptr_t Hook_LoadFiles(void* dataHandler, std::uint8_t a2)
        {
            if (dataHandler && !g_done.exchange(true, std::memory_order_acq_rel)) {
                const auto* filesHead = reinterpret_cast<const SimpleListNode*>(
                    static_cast<const std::uint8_t*>(dataHandler) + g_match.filesListOffset);
                const std::uint32_t pluginCount = CountPlugins(filesHead);

                auto* mapObj = *reinterpret_cast<std::uint8_t**>(g_base + g_match.allFormsPtrRva);
                if (mapObj) {
                    auto* hashMap = mapObj + g_match.hashMapOffset;
                    auto growFn = reinterpret_cast<GrowFn>(g_base + g_match.allFormsGrowRva);
                    const double t0 = NowMs();
                    g_outcome = RunPresize(hashMap, pluginCount, g_cfg, growFn);
                    const double elapsedMs = NowMs() - t0;

                    if (g_outcome.skippedLowPlugins) {
                        Log("[AllFormsTablePresize] skipped (plugins=%u < MinPlugins=%d)",
                            g_outcome.pluginCount, g_cfg.minPlugins);
                    } else if (g_outcome.ran) {
                        Log("[AllFormsTablePresize] grew %u -> %u in %d steps (plugins=%u, %.1f ms)",
                            g_outcome.oldCap, g_outcome.finalCap, g_outcome.steps,
                            g_outcome.pluginCount, elapsedMs);
                    } else {
                        Log("[AllFormsTablePresize] no growth needed (cap=%u, plugins=%u)",
                            g_outcome.oldCap, g_outcome.pluginCount);
                    }
                }
            }
            return g_origLoadFiles(dataHandler, a2);
        }
    }  // namespace

    std::uint32_t ClampTargetCapacity(std::uint32_t requested) noexcept
    {
        constexpr std::uint32_t kMinCap = 65536u;
        constexpr std::uint32_t kMaxCap = 4194304u;
        if (requested < kMinCap) return kMinCap;
        if (requested > kMaxCap) return kMaxCap;
        return requested;
    }

    std::uint32_t CountPlugins(const SimpleListNode* head, std::uint32_t maxWalk) noexcept
    {
        if (!head) return 0;
        std::uint32_t count = 0;
        std::uint32_t steps = 0;
        for (const SimpleListNode* n = head; n && steps < maxWalk; n = n->next, ++steps) {
            if (n->item) ++count;
        }
        return count;
    }

    PresizeOutcome RunPresize(
        void* hashMap,
        std::uint32_t pluginCount,
        const Config& cfg,
        GrowFn growFn) noexcept
    {
        PresizeOutcome out{};
        out.pluginCount = pluginCount;
        if (!hashMap || !growFn) return out;

        const std::uint32_t minPlugins = (cfg.minPlugins > 0) ? static_cast<std::uint32_t>(cfg.minPlugins) : 0u;
        if (pluginCount < minPlugins) {
            out.skippedLowPlugins = true;
            return out;
        }

        const std::uint32_t targetCap = ClampTargetCapacity(cfg.targetCapacity);
        auto* capPtr = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(hashMap) + 0x04);
        out.oldCap = *capPtr;
        out.finalCap = out.oldCap;
        if (out.oldCap >= targetCap) {
            return out;
        }

        int steps = 0;
        while (*capPtr < targetCap && steps < 20) {
            const std::uint32_t before = *capPtr;
            growFn(hashMap);
            const std::uint32_t after = *capPtr;
            ++steps;
            if (after <= before) break;
        }
        out.finalCap = *capPtr;
        out.steps = steps;
        out.ran = (steps > 0);
        return out;
    }

    MatchResult FindAndVerifyAllFormsPresize(const match::PeImageView& img)
    {
        MatchResult out{};
        if (!img.text.data || img.pdata.empty()) {
            out.failReason = "missing .text or .pdata";
            return out;
        }

        // 1. Anchor LoadFiles and ConstructObjectList via the verified AE FormArray718 matcher.
        const formbatch::MatchResult fb = formbatch::FindAndVerifyFormArrayBatch(img);
        if (!fb.found) {
            out.failReason = "FormArray718 anchor not present (SE 1.5.97 or unsupported runtime)";
            return out;
        }

        // Verify LoadFiles has a safely detourable prologue.
        if (!match::InRange(fb.loadFilesRva, img.text.rva, img.text.size)) {
            out.failReason = "LoadFiles RVA outside .text";
            return out;
        }
        const std::size_t lfOff = fb.loadFilesRva - img.text.rva;
        if (match::MeasureSafePrologueLen(img.text.data + lfOff, img.text.size - lfOff) < 5) {
            out.failReason = "LoadFiles prologue already hooked or unsafe";
            return out;
        }

        // 2. Find the unique 3rd caller of ConstructObjectList (outside LoadFiles).
        //    Immediately after the 5-byte E8 call, AE executes: 4C 8B 0D <disp32> (mov r9, [AllForms]).
        std::uintptr_t allFormsPtrRva = 0;
        int thirdCallerHits = 0;
        for (std::size_t i = 0; i + 12 <= img.text.size; ++i) {
            if (img.text.data[i] != 0xE8) continue;
            const std::uintptr_t siteRva = img.text.rva + i;
            if (match::DecodeRel32(siteRva + 5, img.text.data + i + 1) != fb.constructObjListRva) continue;
            const pe::RuntimeFuncRange* callerRng = pe::FindRuntimeFunction(img.pdata, siteRva);
            if (!callerRng || callerRng->beginRva == fb.loadFilesRva) continue;

            const std::uint8_t* after = img.text.data + i + 5;
            if (after[0] == 0x4C && after[1] == 0x8B && after[2] == 0x0D) {
                allFormsPtrRva = match::DecodeRel32(siteRva + 12, after + 3);
                ++thirdCallerHits;
            }
        }
        if (thirdCallerHits != 1 || allFormsPtrRva == 0) {
            out.failReason = "AllForms global pointer anchor not uniquely found";
            return out;
        }

        // 3. Find all functions referencing allFormsPtrRva, verify at least one performs
        //    `mov rcx, [AllForms]; add rcx, 8` (48 8B 0D <disp32> 48 83 C1 08), and trace
        //    user -> BSTHashMap::insert -> BSTHashMap::grow verified by IsVerifiedAllFormsGrow.
        const auto refs = match::FindRipRefs(img.text.data, img.text.rva, img.text.size, allFormsPtrRva);
        if (refs.empty()) {
            out.failReason = "no RIP refs to AllForms pointer";
            return out;
        }

        bool verifiedPlus8Offset = false;
        std::uintptr_t minPlus8User = UINTPTR_MAX;
        std::uintptr_t maxPlus8User = 0;
        std::unordered_set<std::uintptr_t> seenUserFns;
        std::unordered_set<std::uintptr_t> growTargets;

        for (const std::uintptr_t refOpRva : refs) {
            if (!match::InRange(refOpRva, img.text.rva, img.text.size)) continue;
            const std::size_t opOff = refOpRva - img.text.rva;
            const pe::RuntimeFuncRange* userRng = pe::FindRuntimeFunction(img.pdata, refOpRva);
            if (!userRng) continue;

            // Check 48 8B 0D <disp32> 48 83 C1 08 (refOpRva points at 8B, so REX 48 is at opOff-1).
            if (opOff >= 1 && opOff + 10 <= img.text.size &&
                img.text.data[opOff - 1] == 0x48 &&
                img.text.data[opOff] == 0x8B &&
                img.text.data[opOff + 1] == 0x0D &&
                img.text.data[opOff + 6] == 0x48 &&
                img.text.data[opOff + 7] == 0x83 &&
                img.text.data[opOff + 8] == 0xC1 &&
                img.text.data[opOff + 9] == 0x08) {
                verifiedPlus8Offset = true;
                if (userRng->beginRva < minPlus8User) minPlus8User = userRng->beginRva;
                if (userRng->beginRva > maxPlus8User) maxPlus8User = userRng->beginRva;
            }

            if (!seenUserFns.insert(userRng->beginRva).second) continue;

            const std::size_t uOff = userRng->beginRva - img.text.rva;
            const std::size_t uLen = userRng->endRva - userRng->beginRva;
            const auto calls1 = match::CollectDirectCalls(
                img.text.data + uOff, userRng->beginRva, uLen, img.text.rva, img.text.size, &img.pdata);
            for (const auto& c1 : calls1) {
                const pe::RuntimeFuncRange* insRng = pe::FindRuntimeFunction(img.pdata, c1.targetRva);
                if (!insRng || insRng->beginRva != c1.targetRva) continue;
                const std::size_t insLen = insRng->endRva - insRng->beginRva;
                if (insLen < 0x120 || insLen > 0x260) continue;

                const std::size_t iOff = insRng->beginRva - img.text.rva;
                const auto calls2 = match::CollectDirectCalls(
                    img.text.data + iOff, insRng->beginRva, insLen, img.text.rva, img.text.size, &img.pdata);
                for (const auto& c2 : calls2) {
                    const pe::RuntimeFuncRange* gRng = pe::FindRuntimeFunction(img.pdata, c2.targetRva);
                    if (!gRng || gRng->beginRva != c2.targetRva) continue;
                    if (IsVerifiedAllFormsGrow(img, gRng)) {
                        growTargets.insert(gRng->beginRva);
                    }
                }
            }
        }

        if (!verifiedPlus8Offset) {
            out.failReason = "AllForms +0x08 hashMap offset not verified";
            return out;
        }

        // 4. Coexistence fallback (e.g. SSE Engine Fixes FormCaching=true):
        //    Engine Fixes patches the E8 call sites to AllForms::insert inside TESForm::SetFormID
        //    and TESForm::AddToAllForms to jump to an external trampoline outside .text, while
        //    still forwarding inserts into vanilla AllForms. AllForms::grow itself remains intact
        //    in the TESForm translation unit right after the +0x08 user functions.
        bool usedTuFallback = false;
        if (growTargets.empty() && minPlus8User <= maxPlus8User) {
            constexpr std::uintptr_t kTuWindowAfter = 0x8000u;
            const std::uintptr_t scanEnd = (maxPlus8User <= (UINTPTR_MAX - kTuWindowAfter))
                ? (maxPlus8User + kTuWindowAfter)
                : UINTPTR_MAX;
            for (const auto& fn : img.pdata) {
                if (fn.beginRva < minPlus8User || fn.beginRva > scanEnd) continue;
                if (IsVerifiedAllFormsGrow(img, &fn)) {
                    growTargets.insert(fn.beginRva);
                }
            }
            usedTuFallback = (growTargets.size() == 1);
        }

        if (growTargets.size() != 1) {
            out.failReason = growTargets.empty()
                ? "AllForms::grow target not found"
                : "AllForms::grow target ambiguous";
            return out;
        }

        out.found = true;
        out.usedTuFallback = usedTuFallback;
        out.loadFilesRva = fb.loadFilesRva;
        out.allFormsPtrRva = allFormsPtrRva;
        out.allFormsGrowRva = *growTargets.begin();
        out.filesListOffset = 0xD60;
        out.hashMapOffset = 0x08;
        return out;
    }

    bool Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[AllFormsTablePresize] disabled in INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        const MatchResult m = FindAndVerifyAllFormsPresize(img);
        if (!m.found) {
            Log("[AllFormsTablePresize] skipped: %s",
                m.failReason ? m.failReason : "not present on this runtime");
            return false;
        }

        g_cfg = cfg;
        g_base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        g_match = m;
        g_done.store(false, std::memory_order_release);
        g_outcome = {};

        if (!hook::InstallPrologueDetour(
                "TESDataHandler::LoadFiles",
                g_base + m.loadFilesRva,
                &Hook_LoadFiles,
                g_origLoadFiles)) {
            Log("[AllFormsTablePresize] [warn] LoadFiles detour install failed; skipping");
            return false;
        }

        g_installed.store(true, std::memory_order_release);
        Log("[AllFormsTablePresize] installed LoadFiles=+0x%llX AllForms=+0x%llX Grow=+0x%llX%s "
            "(MinPlugins=%d TargetCapacity=%u)",
            static_cast<unsigned long long>(m.loadFilesRva),
            static_cast<unsigned long long>(m.allFormsPtrRva),
            static_cast<unsigned long long>(m.allFormsGrowRva),
            m.usedTuFallback ? " [TU-fallback]" : "",
            cfg.minPlugins, ClampTargetCapacity(cfg.targetCapacity));
        return true;
    }

    void LogSummary(const char* phase)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        Log("[AllFormsTablePresize] [%s] ran=%d skippedLowPlugins=%d plugins=%u cap=%u->%u steps=%d",
            phase ? phase : "summary",
            g_outcome.ran ? 1 : 0,
            g_outcome.skippedLowPlugins ? 1 : 0,
            g_outcome.pluginCount,
            g_outcome.oldCap,
            g_outcome.finalCap,
            g_outcome.steps);
    }
}  // namespace plo::allforms
