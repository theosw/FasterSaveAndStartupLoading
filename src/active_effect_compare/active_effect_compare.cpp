#include "active_effect_compare.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace plo::aecmp
{
    namespace
    {
        // Unique format string referenced twice inside ActiveEffect::CompareForSort.
        constexpr char kFormatStr[] = "%c%.30s%.1f%.1f";
        constexpr std::size_t kFormatStrLen = sizeof(kFormatStr);  // includes NUL

        // Exact 9-byte leaf body of EffectSetting::GetFullNameObject (mov rax,[rcx+10h]; add rax,28h; ret)
        // verified identical across SE 1.5.97, AE 1.6.1170, and AE 1.7.104.
        constexpr std::uint8_t kEffGetNameObjBody[] = {
            0x48, 0x8B, 0x41, 0x10,
            0x48, 0x83, 0xC0, 0x28,
            0xC3,
        };

        ActiveEffectCompareCore& Core()
        {
            static auto* inst = new ActiveEffectCompareCore();
            return *inst;
        }

        ActiveEffectCompareCore::CompareFn g_origCompare = nullptr;
        std::atomic<bool> g_installed{ false };

        int TrampolineCompare(const void* a, const void* b)
        {
            return g_origCompare(a, b);
        }

        int Hook_ActiveEffectCompare(const void* a, const void* b)
        {
            return Core().Compare(a, b);
        }
    }  // namespace

    bool FastCompareAsciiPrefix30(const char* sA, const char* sB, int& outSign) noexcept
    {
        if (!sA || !sB) return false;
        for (int i = 0; i < 30; ++i) {
            const unsigned char cA = static_cast<unsigned char>(sA[i]);
            const unsigned char cB = static_cast<unsigned char>(sB[i]);
            if (cA == 0 || cB == 0 || cA >= 0x80u || cB >= 0x80u) {
                return false;
            }
            const unsigned char lA = (cA >= 'A' && cA <= 'Z') ? static_cast<unsigned char>(cA + 32u) : cA;
            const unsigned char lB = (cB >= 'A' && cB <= 'Z') ? static_cast<unsigned char>(cB + 32u) : cB;
            if (lA != lB) {
                outSign = (lA < lB) ? -1 : 1;
                return true;
            }
        }
        return false;
    }

    void ActiveEffectCompareCore::Configure(const Bindings& b, const Config& cfg)
    {
        m_b = b;
        m_cfg = cfg;
        m_calls.store(0, std::memory_order_relaxed);
        m_fast.store(0, std::memory_order_relaxed);
        m_fallback.store(0, std::memory_order_relaxed);
        m_checks.store(0, std::memory_order_relaxed);
        m_mismatches.store(0, std::memory_order_relaxed);
        m_active.store(false, std::memory_order_release);
    }

    void ActiveEffectCompareCore::SetActive(bool active) noexcept
    {
        m_active.store(active, std::memory_order_release);
    }

    bool ActiveEffectCompareCore::IsActive() const noexcept
    {
        return m_active.load(std::memory_order_acquire);
    }

    void ActiveEffectCompareCore::EmitLog(const char* fmt, ...) const noexcept
    {
        if (!m_b.logFn) return;
        try {
            char buf[512]{};
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            m_b.logFn(buf);
        } catch (...) {
        }
    }

    int ActiveEffectCompareCore::Compare(const void* a, const void* b)
    {
        if (!m_active.load(std::memory_order_acquire) || !a || !b) {
            return m_b.origCompare(a, b);
        }

        const std::uint64_t n = m_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        const void* effA = *reinterpret_cast<const void* const*>(
            static_cast<const std::uint8_t*>(a) + m_b.effectFieldOffset);
        const void* effB = *reinterpret_cast<const void* const*>(
            static_cast<const std::uint8_t*>(b) + m_b.effectFieldOffset);

        if (effA && effB) {
            const void* objA = m_b.effGetNameObj(effA);
            const void* objB = m_b.effGetNameObj(effB);
            const char* sA = objA ? m_b.nameObjGetCStr(objA) : nullptr;
            const char* sB = objB ? m_b.nameObjGetCStr(objB) : nullptr;
            int ans = 0;
            if (FastCompareAsciiPrefix30(sA, sB, ans)) {
                m_fast.fetch_add(1, std::memory_order_relaxed);
                const bool doCheck =
                    (m_cfg.compareFirst > 0 && n <= static_cast<std::uint64_t>(m_cfg.compareFirst)) ||
                    (m_cfg.sampleEvery > 0 && (n % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0);
                if (doCheck) {
                    const int truth = m_b.origCompare(a, b);
                    m_checks.fetch_add(1, std::memory_order_relaxed);
                    const bool signOk = ((ans < 0) == (truth < 0)) && ((ans > 0) == (truth > 0));
                    if (!signOk) {
                        m_mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (m_active.exchange(false, std::memory_order_acq_rel)) {
                            EmitLog("[ActiveEffectCompareFast] MISMATCH sA='%.30s' sB='%.30s' fast=%d truth=%d; disabling",
                                    sA, sB, ans, truth);
                        }
                        return truth;
                    }
                }
                return ans;
            }
        }

        m_fallback.fetch_add(1, std::memory_order_relaxed);
        return m_b.origCompare(a, b);
    }

    Stats ActiveEffectCompareCore::GetStats() const noexcept
    {
        return {
            m_calls.load(std::memory_order_relaxed),
            m_fast.load(std::memory_order_relaxed),
            m_fallback.load(std::memory_order_relaxed),
            m_checks.load(std::memory_order_relaxed),
            m_mismatches.load(std::memory_order_relaxed),
        };
    }

    MatchResult FindAndVerifyActiveEffectCompare(const match::PeImageView& img)
    {
        MatchResult out{};
        if (!img.text.data || !img.rdata.data || img.pdata.empty()) return out;

        // 1. Locate unique "%c%.30s%.1f%.1f\0" format string in .rdata.
        const auto* needle = reinterpret_cast<const std::uint8_t*>(kFormatStr);
        const std::size_t fmtOff = match::FindBytes(
            img.rdata.data, img.rdata.size, 0, img.rdata.size, needle, kFormatStrLen);
        if (fmtOff == match::kNotFound) return out;
        if (match::FindBytes(img.rdata.data, img.rdata.size, fmtOff + 1, img.rdata.size, needle, kFormatStrLen) != match::kNotFound) {
            return out;  // ambiguous format string
        }
        const std::uintptr_t fmtRva = img.rdata.rva + fmtOff;

        // 2. Find RIP-relative refs in .text; all refs (>= 2) must belong to one unique .pdata function.
        const auto refs = match::FindRipRefs(img.text.data, img.text.rva, img.text.size, fmtRva);
        if (refs.size() < 2) return out;

        const pe::RuntimeFuncRange* fnRng = nullptr;
        for (const std::uintptr_t refRva : refs) {
            const pe::RuntimeFuncRange* r = pe::FindRuntimeFunction(img.pdata, refRva);
            if (!r) return out;
            if (!fnRng) {
                fnRng = r;
            } else if (fnRng->beginRva != r->beginRva) {
                return out;  // ambiguous: referenced from multiple functions
            }
        }
        if (!fnRng) return out;
        const std::size_t fnLen = fnRng->endRva - fnRng->beginRva;
        if (fnLen < 0x100 || fnLen > 0x240) return out;
        if (!match::InRange(fnRng->beginRva, img.text.rva, img.text.size)) return out;
        const std::size_t fnOff = fnRng->beginRva - img.text.rva;
        if (fnOff + fnLen > img.text.size) return out;

        const std::uint8_t* fn = img.text.data + fnOff;

        // 3. Verify safely detourable prologue and mov rdi, [rcx + 0x48] (48 8B 79 48).
        if (match::MeasureSafePrologueLen(fn, fnLen) < 5) return out;
        static constexpr std::uint8_t kMovRdiEff[4] = { 0x48, 0x8B, 0x79, 0x48 };
        if (match::FindBytes(fn, fnLen, 0x08, 0x24, kMovRdiEff, sizeof(kMovRdiEff)) == match::kNotFound) {
            return out;
        }

        // 4. Decode BOTH paired call sequences:
        //    E8 <effGetNameObj> ; 48 8B C8 (mov rcx, rax) ; E8 <nameObjGetCStr>
        //    Verify exactly 2 pairs with identical targets, leaf EffGetNameObj body, and .pdata NameObjGetCStr.
        std::uintptr_t effGetRva = 0;
        std::uintptr_t nameCStrRva = 0;
        int pairCount = 0;
        for (std::size_t i = 0; i + 13 <= fnLen; ++i) {
            if (fn[i] != 0xE8) continue;
            if (fn[i + 5] != 0x48 || fn[i + 6] != 0x8B || fn[i + 7] != 0xC8 || fn[i + 8] != 0xE8) {
                continue;
            }
            const std::uintptr_t t1 = match::DecodeRel32(fnRng->beginRva + i + 5, fn + i + 1);
            const std::uintptr_t t2 = match::DecodeRel32(fnRng->beginRva + i + 13, fn + i + 9);
            if (!match::InRange(t1, img.text.rva, img.text.size)) continue;
            if (!match::InRange(t2, img.text.rva, img.text.size)) continue;

            const std::size_t t1Off = t1 - img.text.rva;
            if (t1Off + sizeof(kEffGetNameObjBody) > img.text.size) continue;
            if (std::memcmp(img.text.data + t1Off, kEffGetNameObjBody, sizeof(kEffGetNameObjBody)) != 0) {
                continue;
            }
            const pe::RuntimeFuncRange* t2Rng = pe::FindRuntimeFunction(img.pdata, t2);
            if (!t2Rng || t2Rng->beginRva != t2) continue;

            if (pairCount == 0) {
                effGetRva = t1;
                nameCStrRva = t2;
            } else if (effGetRva != t1 || nameCStrRva != t2) {
                return out;
            }
            ++pairCount;
        }
        if (pairCount != 2) return out;

        out.found = true;
        out.compareRva = fnRng->beginRva;
        out.effGetNameObjRva = effGetRva;
        out.nameObjGetCStrRva = nameCStrRva;
        out.effectFieldOffset = 0x48;
        return out;
    }

    bool Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[ActiveEffectCompareFast] disabled in INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        const MatchResult m = FindAndVerifyActiveEffectCompare(img);
        if (!m.found) {
            Log("[ActiveEffectCompareFast] [warn] signature verification failed; skipping");
            return false;
        }

        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(img.imageBase);

        ActiveEffectCompareCore::Bindings b{};
        b.origCompare = &TrampolineCompare;
        b.effGetNameObj = reinterpret_cast<ActiveEffectCompareCore::EffGetNameObjFn>(base + m.effGetNameObjRva);
        b.nameObjGetCStr = reinterpret_cast<ActiveEffectCompareCore::NameObjGetCStrFn>(base + m.nameObjGetCStrRva);
        b.effectFieldOffset = m.effectFieldOffset;
        b.logFn = [](const char* msg) { Log("%s", msg); };
        Core().Configure(b, cfg);

        if (!hook::InstallPrologueDetour(
                "ActiveEffect::CompareForSort",
                base + m.compareRva,
                &Hook_ActiveEffectCompare,
                g_origCompare)) {
            Log("[ActiveEffectCompareFast] [warn] detour install failed (possibly hooked by another plugin); skipping");
            return false;
        }

        Core().SetActive(true);
        g_installed.store(true, std::memory_order_release);
        Log("[ActiveEffectCompareFast] installed compare=+0x%llX effGetName=+0x%llX nameGetCStr=+0x%llX "
            "(CompareFirst=%d SampleEvery=%d)",
            static_cast<unsigned long long>(m.compareRva),
            static_cast<unsigned long long>(m.effGetNameObjRva),
            static_cast<unsigned long long>(m.nameObjGetCStrRva),
            cfg.compareFirst, cfg.sampleEvery);
        return true;
    }

    void LogSummary(const char* phase)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const Stats st = Core().GetStats();
        if (st.calls == 0 && Core().IsActive()) return;
        Log("[ActiveEffectCompareFast] [%s] calls=%llu fast=%llu fallback=%llu checks=%llu mismatches=%llu active=%d",
            phase ? phase : "summary",
            static_cast<unsigned long long>(st.calls),
            static_cast<unsigned long long>(st.fast),
            static_cast<unsigned long long>(st.fallback),
            static_cast<unsigned long long>(st.checks),
            static_cast<unsigned long long>(st.mismatches),
            Core().IsActive() ? 1 : 0);
    }
}  // namespace plo::aecmp
