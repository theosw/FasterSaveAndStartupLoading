#include "inlined_mod_lookup.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace plo::inlinedmod
{
    namespace
    {
        // Exact AE 1.6.1170 / 1.7.104 inlined TESDataHandler::files (_stricmp) lookup loop:
        //   +0x00: 48 8B 37           mov rsi, [rdi]
        //   +0x03: 48 85 F6           test rsi, rsi
        //   +0x06: 0F 84 [4]          jz not_found
        //   +0x0C: 48 8D 56 58        lea rdx, [rsi+58h]
        //   +0x10: 49 8B CE           mov rcx, r14
        //   +0x13: FF 15 [4]          call [rip+disp] (_stricmp)
        //   +0x19: 85 C0              test eax, eax
        //   +0x1B: 74 0E              jz loop_end (+0x2B)
        //   +0x1D: 48 8B 7F 08        mov rdi, [rdi+8]
        //   +0x21: 48 85 FF           test rdi, rdi
        //   +0x24: 75 DA              jnz loop_start
        //   +0x26: E9 [4]             jmp not_found
        //   +0x2B: 48 85 F6 0F 84     test rsi, rsi; jz ...   <-- loopEnd
        constexpr std::uint8_t kLoopHead[] = { 0x48, 0x8B, 0x37, 0x48, 0x85, 0xF6, 0x0F, 0x84 };
        constexpr std::uint8_t kLoopMid1[] = { 0x48, 0x8D, 0x56, 0x58, 0x49, 0x8B, 0xCE, 0xFF, 0x15 };
        constexpr std::uint8_t kLoopMid2[] = {
            0x85, 0xC0, 0x74, 0x0E,
            0x48, 0x8B, 0x7F, 0x08,
            0x48, 0x85, 0xFF, 0x75, 0xDA,
            0xE9,
        };
        constexpr std::uint8_t kLoopTail[] = { 0x48, 0x85, 0xF6, 0x0F, 0x84 };
        constexpr std::uint8_t kAddRdiFiles[] = { 0x48, 0x81, 0xC7, 0x60, 0x0D, 0x00, 0x00 };
        constexpr std::size_t kLoopLen = 0x2B;

        struct SrwExclusiveGuard
        {
            SRWLOCK* lock;
            explicit SrwExclusiveGuard(SRWLOCK* l) noexcept : lock(l) { AcquireSRWLockExclusive(lock); }
            ~SrwExclusiveGuard() { ReleaseSRWLockExclusive(lock); }
            SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
            SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
        };

        bool IsPureAscii(const char* s) noexcept
        {
            if (!s) return true;
            for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
                if (*p >= 0x80u) return false;
            }
            return true;
        }

        InlinedModLookupCore& Core()
        {
            static auto* inst = new InlinedModLookupCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        // Must never let a C++ exception unwind across the generated assembly stub (no .pdata entry).
        void* Hook_FastInlinedModLookup(SimpleListNode* listHead, const char* modName) noexcept
        {
            try {
                return Core().Lookup(listHead, modName);
            } catch (...) {
                return InlinedModLookupCore::LinearLookup(listHead, modName, 0x58);
            }
        }
    }  // namespace

    void* InlinedModLookupCore::LinearLookup(SimpleListNode* head, const char* name, std::size_t nameOffset) noexcept
    {
        if (!head || !name) return nullptr;
        for (SimpleListNode* n = head; n && n->item; n = n->next) {
            const char* fn = reinterpret_cast<const char*>(
                static_cast<const std::uint8_t*>(n->item) + nameOffset);
            if (_stricmp(name, fn) == 0) return n->item;
        }
        return nullptr;
    }

    std::string InlinedModLookupCore::LowerAscii(const char* s)
    {
        std::string out;
        if (!s) return out;
        const std::size_t n = std::strlen(s);
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32u);
            out.push_back(static_cast<char>(c));
        }
        return out;
    }

    void InlinedModLookupCore::Configure(const Bindings& b, const Config& cfg)
    {
        SrwExclusiveGuard guard(&m_lock);
        m_b = b;
        m_cfg = cfg;
        m_head = nullptr;
        m_headItem = nullptr;
        m_headNext = nullptr;
        m_prevTail = nullptr;
        m_tail = nullptr;
        m_hasNonAscii = false;
        m_byName.clear();
        m_byName.reserve(4096);
        m_calls.store(0, std::memory_order_relaxed);
        m_hits.store(0, std::memory_order_relaxed);
        m_misses.store(0, std::memory_order_relaxed);
        m_rebuilds.store(0, std::memory_order_relaxed);
        m_checks.store(0, std::memory_order_relaxed);
        m_mismatches.store(0, std::memory_order_relaxed);
        m_active.store(false, std::memory_order_release);
    }

    void InlinedModLookupCore::SetActive(bool active) noexcept
    {
        m_active.store(active, std::memory_order_release);
    }

    bool InlinedModLookupCore::IsActive() const noexcept
    {
        return m_active.load(std::memory_order_acquire);
    }

    void InlinedModLookupCore::EmitLog(const char* fmt, ...) const noexcept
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

    void InlinedModLookupCore::SyncLocked(SimpleListNode* head)
    {
        // Fast path: head unchanged and tail still reachable from prevTail (guards against tail removal/free).
        if (head == m_head &&
            head->item == m_headItem &&
            head->next == m_headNext &&
            m_tail != nullptr &&
            (!m_prevTail || m_prevTail->next == m_tail)) {
            if (m_tail->next == nullptr) return;
            // Incremental append from previous tail.
            SimpleListNode* prev = m_tail;
            SimpleListNode* n = m_tail->next;
            while (n && n->item) {
                const char* fn = reinterpret_cast<const char*>(
                    static_cast<const std::uint8_t*>(n->item) + m_b.fileNameOffset);
                if (!IsPureAscii(fn)) m_hasNonAscii = true;
                m_byName.try_emplace(LowerAscii(fn), n->item);
                m_prevTail = prev;
                m_tail = n;
                prev = n;
                n = n->next;
            }
            return;
        }

        // Full rebuild.
        m_byName.clear();
        m_head = head;
        m_headItem = head->item;
        m_headNext = head->next;
        m_prevTail = nullptr;
        m_tail = nullptr;
        m_hasNonAscii = false;
        SimpleListNode* prev = nullptr;
        for (SimpleListNode* n = head; n && n->item; n = n->next) {
            const char* fn = reinterpret_cast<const char*>(
                static_cast<const std::uint8_t*>(n->item) + m_b.fileNameOffset);
            if (!IsPureAscii(fn)) m_hasNonAscii = true;
            m_byName.try_emplace(LowerAscii(fn), n->item);
            m_prevTail = prev;
            m_tail = n;
            prev = n;
        }
        m_rebuilds.fetch_add(1, std::memory_order_relaxed);
    }

    void* InlinedModLookupCore::Lookup(SimpleListNode* listHead, const char* modName)
    {
        if (!listHead || !listHead->item || !modName) return nullptr;
        if (!m_active.load(std::memory_order_acquire) || !IsPureAscii(modName)) {
            return LinearLookup(listHead, modName, m_b.fileNameOffset);
        }

        const std::string key = LowerAscii(modName);
        void* ans = nullptr;
        bool useLinear = false;
        {
            SrwExclusiveGuard guard(&m_lock);
            if (!m_active.load(std::memory_order_relaxed)) {
                useLinear = true;
            } else {
                SyncLocked(listHead);
                if (m_hasNonAscii) {
                    useLinear = true;
                } else {
                    const auto it = m_byName.find(key);
                    if (it != m_byName.end()) ans = it->second;
                }
            }
        }
        if (useLinear) {
            return LinearLookup(listHead, modName, m_b.fileNameOffset);
        }

        const std::uint64_t n = m_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ans) m_hits.fetch_add(1, std::memory_order_relaxed);
        else     m_misses.fetch_add(1, std::memory_order_relaxed);

        const bool doCheck =
            (m_cfg.compareFirst > 0 && n <= static_cast<std::uint64_t>(m_cfg.compareFirst)) ||
            (m_cfg.sampleEvery > 0 && (n % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0);
        if (doCheck) {
            void* truth = LinearLookup(listHead, modName, m_b.fileNameOffset);
            m_checks.fetch_add(1, std::memory_order_relaxed);
            if (truth != ans) {
                m_mismatches.fetch_add(1, std::memory_order_relaxed);
                if (m_active.exchange(false, std::memory_order_acq_rel)) {
                    EmitLog("[InlinedModLookupFast] MISMATCH on '%s': fast=%p truth=%p; disabling",
                            modName, ans, truth);
                }
                return truth;
            }
        }
        return ans;
    }

    void InlinedModLookupCore::Teardown()
    {
        m_active.store(false, std::memory_order_release);
        SrwExclusiveGuard guard(&m_lock);
        std::unordered_map<std::string, void*>().swap(m_byName);
        m_head = nullptr;
        m_headItem = nullptr;
        m_headNext = nullptr;
        m_prevTail = nullptr;
        m_tail = nullptr;
        m_hasNonAscii = false;
    }

    Stats InlinedModLookupCore::GetStats() const noexcept
    {
        return {
            m_calls.load(std::memory_order_relaxed),
            m_hits.load(std::memory_order_relaxed),
            m_misses.load(std::memory_order_relaxed),
            m_rebuilds.load(std::memory_order_relaxed),
            m_checks.load(std::memory_order_relaxed),
            m_mismatches.load(std::memory_order_relaxed),
        };
    }

    MatchResult FindAndVerifyInlinedModLookup(const match::PeImageView& img)
    {
        MatchResult out{};
        if (!img.text.data || img.text.size < 64 || img.pdata.empty()) return out;

        constexpr std::size_t kTotalPatLen = kLoopLen + sizeof(kLoopTail);
        std::size_t pos = 0;
        int hits = 0;
        while (pos + kTotalPatLen <= img.text.size) {
            const std::size_t off = match::FindBytes(
                img.text.data, img.text.size, pos, img.text.size, kLoopHead, sizeof(kLoopHead));
            if (off == match::kNotFound || off + kTotalPatLen > img.text.size) break;
            pos = off + 1;

            const std::uint8_t* p = img.text.data + off;
            if (std::memcmp(p + 12, kLoopMid1, sizeof(kLoopMid1)) != 0) continue;
            if (std::memcmp(p + 25, kLoopMid2, sizeof(kLoopMid2)) != 0) continue;
            if (std::memcmp(p + kLoopLen, kLoopTail, sizeof(kLoopTail)) != 0) continue;

            const std::uintptr_t loopStartRva = img.text.rva + off;
            const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, loopStartRva);
            if (!rng || loopStartRva + kTotalPatLen > rng->endRva) continue;

            // Verify add rdi, 0xD60 precedes the loop within 48 bytes inside the same function.
            const std::size_t fnStartOff = rng->beginRva - img.text.rva;
            const std::size_t searchLo = (off > fnStartOff + 48) ? (off - 48) : fnStartOff;
            if (match::FindBytes(img.text.data, img.text.size, searchLo, off, kAddRdiFiles, sizeof(kAddRdiFiles)) == match::kNotFound) {
                continue;
            }

            out.funcRva = rng->beginRva;
            out.loopStartRva = loopStartRva;
            out.loopEndRva = loopStartRva + kLoopLen;
            ++hits;
        }

        if (hits != 1) {
            out = {};
            return out;
        }
        out.found = true;
        return out;
    }

    bool Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[InlinedModLookupFast] disabled in INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        const MatchResult m = FindAndVerifyInlinedModLookup(img);
        if (!m.found) {
            Log("[InlinedModLookupFast] not present on this runtime (AE 1.6+/1.7+ loop only); skipping");
            return false;
        }

        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        const std::uintptr_t loopStart = base + m.loopStartRva;
        const std::uintptr_t loopEnd = base + m.loopEndRva;
        auto* dst = reinterpret_cast<std::uint8_t*>(loopStart);

        static constexpr std::uint8_t kExpHead[6] = { 0x48, 0x8B, 0x37, 0x48, 0x85, 0xF6 };
        if (std::memcmp(dst, kExpHead, sizeof(kExpHead)) != 0) {
            Log("[InlinedModLookupFast] [warn] unexpected live bytes at +0x%llX (already hooked?); skipping",
                static_cast<unsigned long long>(m.loopStartRva));
            return false;
        }

        InlinedModLookupCore::Bindings b{};
        b.fileNameOffset = 0x58;
        b.logFn = [](const char* msg) { Log("%s", msg); };
        Core().Configure(b, cfg);

        std::uint8_t* stub = hook::GlobalPool().AllocNear(loopStart, 48);
        if (!stub) {
            Log("[InlinedModLookupFast] [warn] trampoline alloc failed");
            return false;
        }

        // mov rcx, rdi; mov rdx, r14; mov rax, &Hook_FastInlinedModLookup; call rax; mov rsi, rax; jmp loopEnd
        std::size_t p = 0;
        stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0xF9;
        stub[p++] = 0x4C; stub[p++] = 0x89; stub[p++] = 0xF2;
        stub[p++] = 0x48; stub[p++] = 0xB8;
        const std::uintptr_t fnAddr = reinterpret_cast<std::uintptr_t>(&Hook_FastInlinedModLookup);
        std::memcpy(stub + p, &fnAddr, sizeof(fnAddr));
        p += sizeof(fnAddr);
        stub[p++] = 0xFF; stub[p++] = 0xD0;
        stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0xC6;
        hook::TrampolinePool::WriteAbsJump(stub + p, loopEnd);
        FlushInstructionCache(GetCurrentProcess(), stub, 48);

        const std::intptr_t rel =
            reinterpret_cast<std::intptr_t>(stub) - static_cast<std::intptr_t>(loopStart + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            Log("[InlinedModLookupFast] [warn] stub out of rel32 range");
            return false;
        }

        Core().SetActive(true);
        std::atomic_thread_fence(std::memory_order_release);

        DWORD oldProtect = 0;
        if (!VirtualProtect(dst, 8, PAGE_EXECUTE_READWRITE, &oldProtect)) {
            Core().SetActive(false);
            Log("[InlinedModLookupFast] [warn] VirtualProtect failed (%lu)", GetLastError());
            return false;
        }

        std::uint8_t patch8[8]{};
        std::memcpy(patch8, dst, 8);
        patch8[0] = 0xE9;
        const auto rel32 = static_cast<std::int32_t>(rel);
        std::memcpy(patch8 + 1, &rel32, sizeof(rel32));
        patch8[5] = 0x90;

        LONGLONG oldQ = 0;
        LONGLONG newQ = 0;
        std::memcpy(&oldQ, dst, 8);
        std::memcpy(&newQ, patch8, 8);
        const LONGLONG prev = InterlockedCompareExchange64(reinterpret_cast<volatile LONGLONG*>(dst), newQ, oldQ);
        DWORD ignored = 0;
        VirtualProtect(dst, 8, oldProtect, &ignored);
        if (prev != oldQ) {
            Core().SetActive(false);
            Log("[InlinedModLookupFast] [warn] concurrent modification during atomic patch");
            return false;
        }
        FlushInstructionCache(GetCurrentProcess(), dst, 8);

        g_installed.store(true, std::memory_order_release);
        Log("[InlinedModLookupFast] installed loop=+0x%llX -> +0x%llX (fn=+0x%llX CompareFirst=%d SampleEvery=%d)",
            static_cast<unsigned long long>(m.loopStartRva),
            static_cast<unsigned long long>(m.loopEndRva),
            static_cast<unsigned long long>(m.funcRva),
            cfg.compareFirst, cfg.sampleEvery);
        return true;
    }

    void OnDataLoaded()
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        Core().Teardown();
    }

    void LogSummary(const char* phase)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const Stats st = Core().GetStats();
        Log("[InlinedModLookupFast] [%s] calls=%llu hits=%llu misses=%llu rebuilds=%llu checks=%llu mismatches=%llu active=%d",
            phase ? phase : "summary",
            static_cast<unsigned long long>(st.calls),
            static_cast<unsigned long long>(st.hits),
            static_cast<unsigned long long>(st.misses),
            static_cast<unsigned long long>(st.rebuilds),
            static_cast<unsigned long long>(st.checks),
            static_cast<unsigned long long>(st.mismatches),
            Core().IsActive() ? 1 : 0);
    }
}  // namespace plo::inlinedmod
