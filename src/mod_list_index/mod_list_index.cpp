#include "mod_list_index.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <vector>

namespace plo::modlist
{
    namespace
    {
        // Verified identical across SE 1.5.97, AE 1.6.1170, and AE 1.7.104 (1-of-1 unique matches).
        constexpr std::uint8_t kCheckMastersSig[] = {
            0x48, 0x89, 0x5C, 0x24, 0x10,
            0x48, 0x89, 0x6C, 0x24, 0x18,
            0x57,
            0x48, 0x81, 0xEC, 0x70, 0x02, 0x00, 0x00,
            0x48, 0x8D, 0x99, 0x40, 0x04, 0x00, 0x00,
            0x40, 0x32, 0xED,
            0x48, 0x8D, 0xB9, 0x50, 0x04, 0x00, 0x00,
        };

        constexpr std::uint8_t kLookupModSig[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08,
            0x48, 0x89, 0x74, 0x24, 0x10,
            0x57,
            0x48, 0x83, 0xEC, 0x20,
            0x48, 0x8D, 0x99, 0x60, 0x0D, 0x00, 0x00,
            0x48, 0x8B, 0xF2,
            0x48, 0x85, 0xD2,
            0x74, 0x27,
            0x48, 0x85, 0xDB,
            0x74, 0x22,
            0x48, 0x8B, 0x3B,
            0x48, 0x85, 0xFF,
            0x74, 0x1A,
            0x48, 0x8D, 0x57, 0x58,
        };

        constexpr std::uint8_t kAddFilesSig[] = {
            0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x8D, 0xAC, 0x24, 0x30, 0xFE, 0xFF, 0xFF,
            0x48, 0x81, 0xEC, 0xD0, 0x02, 0x00, 0x00,
            0x48, 0xC7, 0x44, 0x24, 0x58, 0xFE, 0xFF, 0xFF, 0xFF,
            0x48, 0x89, 0x9C, 0x24, 0x10, 0x03, 0x00, 0x00,
            0x4C, 0x8B, 0xE2, 0x4C,
        };

        constexpr std::uint8_t kResolveMastersHead[] = {
            0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x83, 0xEC, 0x30,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
            0x48, 0x89, 0x9C, 0x24, 0x80, 0x00, 0x00, 0x00,
            0x4C, 0x8B, 0xEA,
            0x48, 0x8B, 0xF9,
        };

        std::uintptr_t FindUniqueFuncPrefix(
            const match::PeImageView& img, const std::uint8_t* sig, std::size_t sigLen)
        {
            std::uintptr_t found = 0;
            std::size_t pos = 0;
            while (pos + sigLen <= img.text.size) {
                const std::size_t off = match::FindBytes(img.text.data, img.text.size, pos, img.text.size, sig, sigLen);
                if (off == match::kNotFound) break;
                const std::uintptr_t rva = img.text.rva + off;
                const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, rva);
                if (rng && rng->beginRva == rva) {
                    if (found != 0) return 0;  // ambiguous
                    found = rva;
                }
                pos = off + 1;
            }
            return found;
        }

        using MmInitFn = void (*)(void*, void*);
        using MmAllocFn = void* (*)(void*, std::size_t, std::uint32_t, std::uint32_t);
        using MmDeallocFn = void (*)(void*, void*, std::uint32_t);

        std::uintptr_t g_base = 0;
        std::uintptr_t g_tlsIndexRva = 0;
        std::uintptr_t g_mmStateRva = 0;
        std::uintptr_t g_mmObjRva = 0;
        MmInitFn e_MmInit = nullptr;
        MmAllocFn e_MmAlloc = nullptr;
        MmDeallocFn e_MmDealloc = nullptr;

        std::uint32_t* GetTlsAllocTagPtr() noexcept
        {
            const std::uint32_t tlsIdx = *reinterpret_cast<const std::uint32_t*>(g_base + g_tlsIndexRva);
            auto** tlsArr = reinterpret_cast<std::uint8_t**>(__readgsqword(0x58));
            return reinterpret_cast<std::uint32_t*>(tlsArr[tlsIdx] + 0x768);
        }

        void EnsureMmInit()
        {
            auto* state = reinterpret_cast<volatile std::uint32_t*>(g_base + g_mmStateRva);
            if (*state != 2u) {
                e_MmInit(reinterpret_cast<void*>(g_base + g_mmObjRva), const_cast<std::uint32_t*>(state));
            }
        }

        void* EngineAllocMasterArray(std::size_t bytes)
        {
            std::uint32_t* tlsTag = GetTlsAllocTagPtr();
            const std::uint32_t saved = *tlsTag;
            *tlsTag = 0x64u;
            EnsureMmInit();
            void* ptr = e_MmAlloc(reinterpret_cast<void*>(g_base + g_mmObjRva), bytes, 0u, 0u);
            *tlsTag = saved;
            return ptr;
        }

        void EngineFreeMasterArray(void* ptr)
        {
            if (!ptr) return;
            std::uint32_t* tlsTag = GetTlsAllocTagPtr();
            const std::uint32_t saved = *tlsTag;
            *tlsTag = 0x64u;
            EnsureMmInit();
            e_MmDealloc(reinterpret_cast<void*>(g_base + g_mmObjRva), ptr, 0u);
            *tlsTag = saved;
        }

        MasterStat QueryMasterStatWin32(const char* name)
        {
            char buf[0x104]{};
            std::snprintf(buf, sizeof(buf), "%s", name);
            WIN32_FIND_DATAA fd{};
            HANDLE h = FindFirstFileA(buf, &fd);
            if (h != INVALID_HANDLE_VALUE) {
                FindClose(h);
                return { true, fd.nFileSizeLow, fd.nFileSizeHigh };
            }
            return { false, 0u, 0u };
        }

        ModListIndexCore& Core()
        {
            static auto* inst = new ModListIndexCore();
            return *inst;
        }

        std::atomic<bool> g_installed{ false };

        std::uint8_t Hook_CheckMastersChanged(void* tesFile) { return Core().CheckMastersChanged(tesFile); }
        std::uint32_t Hook_AddFiles(void* dh, const char* dir, const char* ext) { return Core().AddFiles(dh, dir, ext); }
        void* Hook_LookupModByName(void* dh, const char* modName) { return Core().LookupModByName(dh, modName); }
        std::uint8_t Hook_ResolveMasters(void* tf, SimpleListNode* files) { return Core().ResolveMasters(tf, files); }
    }  // namespace

    const char* ModListIndexCore::TesFileName(void* tesFile) noexcept
    {
        return reinterpret_cast<const char*>(static_cast<const std::uint8_t*>(tesFile) + 0x58);
    }

    void* ModListIndexCore::LinearLookupMod(SimpleListNode* head, const char* name) noexcept
    {
        if (!name || !head) return nullptr;
        for (SimpleListNode* n = head; n && n->item; n = n->next) {
            if (_stricmp(name, TesFileName(n->item)) == 0) return n->item;
        }
        return nullptr;
    }

    std::string ModListIndexCore::LowerAscii(const char* s)
    {
        std::string out;
        if (!s) return out;
        const std::size_t n = std::strlen(s);
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
            out.push_back(static_cast<char>(c));
        }
        return out;
    }

    void ModListIndexCore::EmitLog(const char* fmt, ...) const noexcept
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

    void ModListIndexCore::Configure(const Bindings& b, const Config& cfg)
    {
        m_b = b;
        m_cfg = cfg;
        if (m_cfg.compareFirst < 0) m_cfg.compareFirst = 0;
        if (m_cfg.sampleEvery < 0) m_cfg.sampleEvery = 0;
        if (m_cfg.sampleEvery > 0) {
            const auto s = static_cast<std::uint64_t>(m_cfg.sampleEvery);
            m_samplePow2 = (s & (s - 1ull)) == 0ull;
            m_sampleMask = s - 1ull;
        } else {
            m_samplePow2 = false;
            m_sampleMask = 0;
        }
        m_mcCache.reserve(4096);
    }

    bool ModListIndexCore::ShouldSample(std::uint64_t n) const noexcept
    {
        if (n <= static_cast<std::uint64_t>(m_cfg.compareFirst)) return true;
        if (m_cfg.sampleEvery <= 0) return false;
        return m_samplePow2 ? ((n & m_sampleMask) == 0ull)
                            : ((n % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0ull);
    }

    void ModListIndexCore::SyncListLocked(SimpleListNode* listHead, ListIndex& idx)
    {
        if (!listHead || !listHead->item) {
            if (idx.count != 0) {
                idx.byName.clear();
                idx.listHead = listHead;
                idx.headItem = nullptr;
                idx.tailNode = nullptr;
                idx.tailItem = nullptr;
                idx.count = 0;
            }
            return;
        }
        if (idx.listHead == listHead &&
            idx.headItem == listHead->item &&
            idx.tailNode != nullptr &&
            idx.tailNode->item == idx.tailItem) {
            if (idx.tailNode->next == nullptr) return;
            for (SimpleListNode* n = idx.tailNode->next; n && n->item; n = n->next) {
                idx.byName.try_emplace(LowerAscii(TesFileName(n->item)), n->item);
                idx.tailNode = n;
                idx.tailItem = n->item;
                ++idx.count;
                ++m_stats.incrementalAppends;
            }
            return;
        }
        idx.byName.clear();
        idx.byName.reserve(4096);
        idx.listHead = listHead;
        idx.headItem = listHead->item;
        idx.tailNode = nullptr;
        idx.tailItem = nullptr;
        idx.count = 0;
        for (SimpleListNode* n = listHead; n && n->item; n = n->next) {
            idx.byName.try_emplace(LowerAscii(TesFileName(n->item)), n->item);
            idx.tailNode = n;
            idx.tailItem = n->item;
            ++idx.count;
        }
        ++m_stats.rebuilds;
    }

    std::uint8_t ModListIndexCore::CheckMastersChanged(void* tesFile)
    {
        if (!m_mcActive.load(std::memory_order_acquire) || !tesFile || !m_b.queryMasterStat) {
            return m_b.origCheckMasters(tesFile);
        }

        auto* nameNode = reinterpret_cast<SimpleListNode*>(static_cast<std::uint8_t*>(tesFile) + 0x440);
        auto* dataNode = reinterpret_cast<SimpleListNode*>(static_cast<std::uint8_t*>(tesFile) + 0x450);

        AcquireSRWLockExclusive(&m_mcLock);
        if (!m_mcActive.load(std::memory_order_relaxed)) {
            ReleaseSRWLockExclusive(&m_mcLock);
            return m_b.origCheckMasters(tesFile);
        }
        ++m_stats.mcCalls;
        const std::uint64_t callN = m_stats.mcCalls;
        std::uint8_t changed = 0;
        while (nameNode && nameNode->item && dataNode && dataNode->item) {
            ++m_stats.mcPairs;
            const char* mname = static_cast<const char*>(nameNode->item);
            const auto* expected = static_cast<const std::uint32_t*>(dataNode->item);
            const std::string key = LowerAscii(mname);

            MasterStat st{};
            auto it = m_mcCache.find(key);
            if (it != m_mcCache.end()) {
                ++m_stats.mcHits;
                st = it->second;
            } else {
                ++m_stats.mcMisses;
                st = m_b.queryMasterStat(mname);
                m_mcCache.emplace(key, st);
            }

            const bool mismatch = st.found
                                      ? (st.sizeLow != expected[0] || st.sizeHigh != expected[1])
                                      : (expected[0] != 0u || expected[1] != 0u);
            if (mismatch) changed = 1;

            nameNode = nameNode->next;
            dataNode = dataNode->next;
        }
        const bool doCheck = ShouldSample(callN);
        ReleaseSRWLockExclusive(&m_mcLock);

        if (doCheck && m_b.origCheckMasters) {
            const std::uint8_t truth = m_b.origCheckMasters(tesFile);
            AcquireSRWLockExclusive(&m_mcLock);
            ++m_stats.mcChecks;
            if (truth != changed) {
                ++m_stats.mcMismatches;
                m_mcActive.store(false, std::memory_order_release);
                EmitLog("[ModListIndex] CheckMastersChanged vanilla MISMATCH for '%s': fast=%u truth=%u; disabling",
                        TesFileName(tesFile), changed, truth);
                ReleaseSRWLockExclusive(&m_mcLock);
                return truth;
            }
            ReleaseSRWLockExclusive(&m_mcLock);
        }
        return changed;
    }

    std::uint32_t ModListIndexCore::AddFiles(void* dataHandler, const char* dir, const char* ext)
    {
        if (!m_modActive.load(std::memory_order_acquire) && !m_rmActive.load(std::memory_order_acquire)) {
            return m_b.origAddFiles(dataHandler, dir, ext);
        }
        if (m_inAddFiles.fetch_add(1, std::memory_order_acq_rel) == 0 && dataHandler) {
            AcquireSRWLockExclusive(&m_modLock);
            m_addFilesMap.clear();
            m_addFilesMap.reserve(4096);
            auto* listHead = reinterpret_cast<SimpleListNode*>(static_cast<std::uint8_t*>(dataHandler) + 0xD60);
            m_knownFilesList.store(listHead, std::memory_order_release);
            m_addFilesTail = nullptr;
            for (SimpleListNode* n = listHead; n && n->item; n = n->next) {
                m_addFilesMap.try_emplace(LowerAscii(TesFileName(n->item)), n->item);
                m_addFilesTail = n;
            }
            ReleaseSRWLockExclusive(&m_modLock);
        }
        const std::uint32_t res = m_b.origAddFiles(dataHandler, dir, ext);
        if (m_inAddFiles.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            AcquireSRWLockExclusive(&m_modLock);
            ++m_stats.addFilesCalls;
            m_addFilesMap.clear();
            m_addFilesTail = nullptr;
            m_indexes.clear();
            ReleaseSRWLockExclusive(&m_modLock);
        }
        return res;
    }

    void* ModListIndexCore::LookupModByName(void* dataHandler, const char* modName)
    {
        if (!m_modActive.load(std::memory_order_acquire) || !dataHandler || !modName) {
            return m_b.origLookupMod(dataHandler, modName);
        }

        auto* listHead = reinterpret_cast<SimpleListNode*>(static_cast<std::uint8_t*>(dataHandler) + 0xD60);
        m_knownFilesList.store(listHead, std::memory_order_release);
        if (m_inAddFiles.load(std::memory_order_acquire) > 0) {
            const std::string key = LowerAscii(modName);
            AcquireSRWLockExclusive(&m_modLock);
            if (!m_modActive.load(std::memory_order_relaxed)) {
                ReleaseSRWLockExclusive(&m_modLock);
                return m_b.origLookupMod(dataHandler, modName);
            }
            // Incrementally absorb any nodes appended after the snapshot tail during AddFiles.
            SimpleListNode* start = m_addFilesTail ? m_addFilesTail->next : listHead;
            for (SimpleListNode* n = start; n && n->item; n = n->next) {
                m_addFilesMap.try_emplace(LowerAscii(TesFileName(n->item)), n->item);
                m_addFilesTail = n;
            }
            void* ans = nullptr;
            auto it = m_addFilesMap.find(key);
            if (it == m_addFilesMap.end()) {
                // Record a null sentinel so a subsequent lookup for a sorted middle-list insert
                // falls through to vanilla LookupModByName on the second query.
                m_addFilesMap.emplace(key, nullptr);
                ++m_stats.lookupMisses;
            } else if (it->second != nullptr) {
                ans = it->second;
                ++m_stats.lookupHits;
            } else {
                ++m_stats.bypassInAddFiles;
                ans = m_b.origLookupMod(dataHandler, modName);
                it->second = ans;
                if (ans) ++m_stats.lookupHits;
                else ++m_stats.lookupMisses;
            }
            ++m_stats.lookupCalls;
            if (ShouldSample(m_stats.lookupCalls)) {
                void* truth = LinearLookupMod(listHead, modName);
                ++m_stats.lookupChecks;
                if (truth != ans) {
                    ++m_stats.lookupMismatches;
                    m_modActive.store(false, std::memory_order_release);
                    m_rmActive.store(false, std::memory_order_release);
                    EmitLog("[ModListIndex] LookupModByName(AddFiles) MISMATCH on '%s': fast=%p truth=%p; disabling",
                            modName, ans, truth);
                    ans = truth;
                }
            }
            ReleaseSRWLockExclusive(&m_modLock);
            return ans;
        }

        if (!listHead->item) return nullptr;
        const std::string key = LowerAscii(modName);
        AcquireSRWLockExclusive(&m_modLock);
        if (!m_modActive.load(std::memory_order_relaxed)) {
            ReleaseSRWLockExclusive(&m_modLock);
            return m_b.origLookupMod(dataHandler, modName);
        }
        auto& idx = m_indexes[listHead];
        SyncListLocked(listHead, idx);

        void* ans = nullptr;
        auto it = idx.byName.find(key);
        if (it != idx.byName.end()) {
            ans = it->second;
            ++m_stats.lookupHits;
        } else {
            ++m_stats.lookupMisses;
        }
        ++m_stats.lookupCalls;
        if (ShouldSample(m_stats.lookupCalls)) {
            void* truth = LinearLookupMod(listHead, modName);
            ++m_stats.lookupChecks;
            if (truth != ans) {
                ++m_stats.lookupMismatches;
                m_modActive.store(false, std::memory_order_release);
                m_rmActive.store(false, std::memory_order_release);
                EmitLog("[ModListIndex] LookupModByName MISMATCH for '%s': idx=%p truth=%p; disabling",
                        modName, ans, truth);
                ans = truth;
            }
        }
        ReleaseSRWLockExclusive(&m_modLock);
        return ans;
    }

    std::uint8_t ModListIndexCore::ResolveMasters(void* tesFile, SimpleListNode* filesList)
    {
        SimpleListNode* knownList = m_knownFilesList.load(std::memory_order_acquire);
        if (!m_rmActive.load(std::memory_order_acquire) ||
            m_inAddFiles.load(std::memory_order_acquire) > 0 ||
            !tesFile || !filesList || !filesList->item ||
            (knownList && filesList != knownList) ||
            !m_b.allocMasterArray || !m_b.freeMasterArray) {
            return m_b.origResolveMasters(tesFile, filesList);
        }

        auto* raw = static_cast<std::uint8_t*>(tesFile);
        auto* masterList = reinterpret_cast<SimpleListNode*>(raw + 0x440);
        const std::uint32_t masterCount = *reinterpret_cast<const std::uint32_t*>(raw + 0x460);
        auto** masterPtrsSlot = reinterpret_cast<void***>(raw + 0x468);

        std::uint32_t nodeCount = 0;
        for (SimpleListNode* m = masterList; m && m->item; m = m->next) {
            ++nodeCount;
            if (nodeCount > masterCount) break;
        }
        if (nodeCount != masterCount) {
            AcquireSRWLockExclusive(&m_modLock);
            ++m_stats.resolveCalls;
            ++m_stats.resolveFallback;
            ReleaseSRWLockExclusive(&m_modLock);
            return m_b.origResolveMasters(tesFile, filesList);
        }

        if (*masterPtrsSlot) {
            m_b.freeMasterArray(*masterPtrsSlot);
            *masterPtrsSlot = nullptr;
        }

        if (masterCount == 0u) {
            AcquireSRWLockExclusive(&m_modLock);
            ++m_stats.resolveCalls;
            ++m_stats.resolveFast;
            ReleaseSRWLockExclusive(&m_modLock);
            return 1u;
        }

        auto** arr = static_cast<void**>(m_b.allocMasterArray(static_cast<std::size_t>(masterCount) * sizeof(void*)));
        *masterPtrsSlot = arr;
        if (!arr) {
            AcquireSRWLockExclusive(&m_modLock);
            ++m_stats.resolveCalls;
            ++m_stats.resolveFallback;
            ReleaseSRWLockExclusive(&m_modLock);
            return m_b.origResolveMasters(tesFile, filesList);
        }

        AcquireSRWLockExclusive(&m_modLock);
        auto& idx = m_indexes[filesList];
        SyncListLocked(filesList, idx);

        std::uint8_t allFound = 1u;
        std::uint32_t i = 0;
        for (SimpleListNode* m = masterList; m && m->item; m = m->next, ++i) {
            const char* mname = static_cast<const char*>(m->item);
            auto it = idx.byName.find(LowerAscii(mname));
            if (it != idx.byName.end()) {
                arr[i] = it->second;
            } else {
                arr[i] = nullptr;
                allFound = 0u;
            }
            ++m_stats.resolveMastersCount;
        }
        ++m_stats.resolveCalls;
        ++m_stats.resolveFast;

        if (ShouldSample(m_stats.resolveCalls)) {
            std::uint8_t truthAll = 1u;
            std::uint32_t j = 0;
            bool bad = false;
            for (SimpleListNode* m = masterList; m && m->item; m = m->next, ++j) {
                void* truthPtr = LinearLookupMod(filesList, static_cast<const char*>(m->item));
                if (!truthPtr) truthAll = 0u;
                if (arr[j] != truthPtr) {
                    bad = true;
                    arr[j] = truthPtr;
                }
            }
            ++m_stats.resolveChecks;
            if (bad || truthAll != allFound) {
                ++m_stats.resolveMismatches;
                m_rmActive.store(false, std::memory_order_release);
                m_modActive.store(false, std::memory_order_release);
                EmitLog("[ModListIndex] ResolveMasters MISMATCH on '%s': allFound=%u truth=%u; disabling",
                        TesFileName(tesFile), allFound, truthAll);
                allFound = truthAll;
            }
        }
        ReleaseSRWLockExclusive(&m_modLock);
        return allFound;
    }

    void ModListIndexCore::Teardown()
    {
        {
            AcquireSRWLockExclusive(&m_mcLock);
            m_mcActive.store(false, std::memory_order_release);
            m_stats.mcUnique = m_mcCache.size();
            m_mcCache.clear();
            m_mcCache.rehash(0);
            ReleaseSRWLockExclusive(&m_mcLock);
        }
        {
            AcquireSRWLockExclusive(&m_modLock);
            m_modActive.store(false, std::memory_order_release);
            m_rmActive.store(false, std::memory_order_release);
            m_addFilesMap.clear();
            m_addFilesMap.rehash(0);
            m_indexes.clear();
            m_indexes.rehash(0);
            ReleaseSRWLockExclusive(&m_modLock);
        }
    }

    StatsSnapshot ModListIndexCore::GetStats() const
    {
        StatsSnapshot out{};
        {
            AcquireSRWLockShared(&m_mcLock);
            out.mcCalls = m_stats.mcCalls;
            out.mcPairs = m_stats.mcPairs;
            out.mcHits = m_stats.mcHits;
            out.mcMisses = m_stats.mcMisses;
            out.mcChecks = m_stats.mcChecks;
            out.mcMismatches = m_stats.mcMismatches;
            out.mcUnique = m_mcCache.empty() ? m_stats.mcUnique : m_mcCache.size();
            ReleaseSRWLockShared(&m_mcLock);
        }
        {
            AcquireSRWLockShared(&m_modLock);
            out.addFilesCalls = m_stats.addFilesCalls;
            out.bypassInAddFiles = m_stats.bypassInAddFiles;
            out.lookupCalls = m_stats.lookupCalls;
            out.lookupHits = m_stats.lookupHits;
            out.lookupMisses = m_stats.lookupMisses;
            out.lookupChecks = m_stats.lookupChecks;
            out.lookupMismatches = m_stats.lookupMismatches;
            out.resolveCalls = m_stats.resolveCalls;
            out.resolveFast = m_stats.resolveFast;
            out.resolveFallback = m_stats.resolveFallback;
            out.resolveMastersCount = m_stats.resolveMastersCount;
            out.resolveChecks = m_stats.resolveChecks;
            out.resolveMismatches = m_stats.resolveMismatches;
            out.rebuilds = m_stats.rebuilds;
            out.incrementalAppends = m_stats.incrementalAppends;
            ReleaseSRWLockShared(&m_modLock);
        }
        out.checkMastersActive = m_mcActive.load(std::memory_order_acquire);
        out.lookupActive = m_modActive.load(std::memory_order_acquire);
        out.resolveActive = m_rmActive.load(std::memory_order_acquire);
        return out;
    }

    ModListMatch FindAndVerifyModList(const match::PeImageView& img)
    {
        ModListMatch res;
        if (!img.text.data || img.pdata.empty()) {
            res.error = "missing PE sections";
            return res;
        }

        res.checkMastersRva = FindUniqueFuncPrefix(img, kCheckMastersSig, sizeof(kCheckMastersSig));
        res.foundCheckMasters = (res.checkMastersRva != 0);

        res.addFilesRva = FindUniqueFuncPrefix(img, kAddFilesSig, sizeof(kAddFilesSig));
        res.foundAddFiles = (res.addFilesRva != 0);

        res.lookupModRva = FindUniqueFuncPrefix(img, kLookupModSig, sizeof(kLookupModSig));
        res.foundLookupMod = (res.lookupModRva != 0);

        const std::uintptr_t rmRva = FindUniqueFuncPrefix(img, kResolveMastersHead, sizeof(kResolveMastersHead));
        if (rmRva != 0) {
            const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, rmRva);
            const std::size_t fnLen = rng ? static_cast<std::size_t>(rng->endRva - rng->beginRva) : 0;
            if (fnLen >= 0x160 && fnLen <= 0x200) {
                const std::uint8_t* fn = img.text.data + (rmRva - img.text.rva);

                // Verify struct offsets (+0x440, +0x460, +0x468) and TLS alloc tag 0x64.
                static constexpr std::uint8_t kFieldsSeq[] = {
                    0x4C, 0x8D, 0xB7, 0x40, 0x04, 0x00, 0x00,  // lea r14, [rdi+440h]
                    0x8B, 0xB7, 0x60, 0x04, 0x00, 0x00,        // mov esi, [rdi+460h]
                    0x48, 0x8B, 0xAF, 0x68, 0x04, 0x00, 0x00,  // mov rbp, [rdi+468h]
                };
                static constexpr std::uint8_t kTlsMov[] = { 0x44, 0x8B, 0x05 };
                static constexpr std::uint8_t kTlsOff768[] = { 0xB9, 0x68, 0x07, 0x00, 0x00 };
                static constexpr std::uint8_t kMmCmp[] = { 0x83, 0x3D };
                static constexpr std::uint8_t kMmLeaRcx[] = { 0x48, 0x8D, 0x0D };

                const std::size_t tlsPos = match::FindBytes(fn, fnLen, 0x20, 0x40, kTlsMov, sizeof(kTlsMov));
                const std::size_t tlsOffPos = match::FindBytes(fn, fnLen, 0x28, 0x50, kTlsOff768, sizeof(kTlsOff768));
                const std::size_t fldPos = match::FindBytes(fn, fnLen, 0x45, 0x70, kFieldsSeq, sizeof(kFieldsSeq));
                const std::size_t cmpPos =
                    (fldPos != match::kNotFound) ? match::FindBytes(fn, fnLen, fldPos + sizeof(kFieldsSeq), 0x85, kMmCmp, sizeof(kMmCmp)) : match::kNotFound;
                const std::size_t objPos =
                    (cmpPos != match::kNotFound) ? match::FindBytes(fn, fnLen, cmpPos + 7, 0x90, kMmLeaRcx, sizeof(kMmLeaRcx)) : match::kNotFound;
                const auto calls =
                    match::CollectDirectCalls(fn, rmRva, fnLen, img.text.rva, img.text.size, &img.pdata);

                // Expect 4 direct calls inside ResolveMasters: MmInit, MmDealloc, MmInit, MmAlloc
                if (tlsPos != match::kNotFound && tlsOffPos != match::kNotFound &&
                    fldPos != match::kNotFound &&
                    cmpPos != match::kNotFound && fn[cmpPos + 6] == 0x02 &&
                    objPos != match::kNotFound && calls.size() == 4 &&
                    calls[0].targetRva == calls[2].targetRva) {
                    res.foundResolveMasters = true;
                    res.resolveMastersRva = rmRva;
                    res.tlsIndexRva = match::DecodeRel32(rmRva + tlsPos + 7, fn + tlsPos + 3);
                    res.mmStateRva = match::DecodeRel32(rmRva + cmpPos + 7, fn + cmpPos + 2);
                    res.mmObjRva = match::DecodeRel32(rmRva + objPos + 7, fn + objPos + 3);
                    res.mmInitRva = calls[0].targetRva;
                    res.mmDeallocRva = calls[1].targetRva;
                    res.mmAllocRva = calls[3].targetRva;
                }
            }
        }

        if (!res.foundCheckMasters && !res.foundLookupMod && !res.foundResolveMasters) {
            res.error = "no ModListIndex / CheckMastersChanged signatures matched";
        }
        return res;
    }

    void Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[ModListIndex] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        const ModListMatch m = FindAndVerifyModList(img);
        g_base = reinterpret_cast<std::uintptr_t>(img.imageBase);

        ModListIndexCore::Bindings bindings{};
        bindings.queryMasterStat = QueryMasterStatWin32;
        bindings.logFn = [](const char* msg) { Log("%s", msg); };
        if (cfg.resolveMasters && m.foundResolveMasters) {
            g_tlsIndexRva = m.tlsIndexRva;
            g_mmStateRva = m.mmStateRva;
            g_mmObjRva = m.mmObjRva;
            e_MmInit = reinterpret_cast<MmInitFn>(g_base + m.mmInitRva);
            e_MmAlloc = reinterpret_cast<MmAllocFn>(g_base + m.mmAllocRva);
            e_MmDealloc = reinterpret_cast<MmDeallocFn>(g_base + m.mmDeallocRva);
            bindings.allocMasterArray = EngineAllocMasterArray;
            bindings.freeMasterArray = EngineFreeMasterArray;
        }

        // Configure core BEFORE installing any detour so every pass-through trampoline slot
        // is populated directly in-place before its E9 patch becomes live.
        Core().Configure(bindings, cfg);
        auto& liveBindings = Core().MutableBindings();

        bool okMc = false;
        bool okLookup = false;
        bool okResolve = false;

        if (cfg.checkMastersChanged && m.foundCheckMasters) {
            okMc = hook::InstallPrologueDetour(
                "TESFile::CheckMastersChanged", g_base + m.checkMastersRva,
                &Hook_CheckMastersChanged, liveBindings.origCheckMasters);
        }

        const bool wantModList =
            (cfg.lookupModByName && m.foundLookupMod) || (cfg.resolveMasters && m.foundResolveMasters);
        if (wantModList && m.foundAddFiles) {
            const bool okAdd = hook::InstallPrologueDetour(
                "TESDataHandler::AddFiles", g_base + m.addFilesRva,
                &Hook_AddFiles, liveBindings.origAddFiles);
            if (okAdd) {
                if (cfg.lookupModByName && m.foundLookupMod) {
                    okLookup = hook::InstallPrologueDetour(
                        "TESDataHandler::LookupModByName", g_base + m.lookupModRva,
                        &Hook_LookupModByName, liveBindings.origLookupMod);
                }
                if (cfg.resolveMasters && m.foundResolveMasters) {
                    okResolve = hook::InstallPrologueDetour(
                        "TESFile::ResolveMasters", g_base + m.resolveMastersRva,
                        &Hook_ResolveMasters, liveBindings.origResolveMasters);
                }
            }
        }

        if (!okMc && !okLookup && !okResolve) {
            Log("[ModListIndex] [warn] no hooks installed (%s): disabled cleanly", m.error.c_str());
            return;
        }

        Core().SetCheckMastersActive(okMc);
        Core().SetLookupActive(okLookup);
        Core().SetResolveActive(okResolve);
        g_installed.store(true, std::memory_order_release);

        Log("[ModListIndex] installed: CheckMasters=%d (+0x%llX), AddFiles +0x%llX, LookupMod=%d (+0x%llX), ResolveMasters=%d (+0x%llX)",
            okMc ? 1 : 0, static_cast<unsigned long long>(m.checkMastersRva),
            static_cast<unsigned long long>(m.addFilesRva),
            okLookup ? 1 : 0, static_cast<unsigned long long>(m.lookupModRva),
            okResolve ? 1 : 0, static_cast<unsigned long long>(m.resolveMastersRva));
    }

    void OnDataLoaded()
    {
        if (g_installed.load(std::memory_order_acquire)) {
            Core().Teardown();
        }
    }

    void LogSummary(const char* when)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const StatsSnapshot s = Core().GetStats();
        Log("[ModListIndex] SUMMARY at %s: CheckMasters(%s: calls %llu, pairs %llu, hits %llu, misses %llu, unique %zu, checks %llu, MISMATCHES %llu); "
            "LookupMod(%s: AddFiles %llu, bypass %llu, calls %llu, hits %llu, misses %llu, checks %llu, MISMATCHES %llu); "
            "ResolveMasters(%s: calls %llu, fast %llu, fb %llu, masters %llu, checks %llu, MISMATCHES %llu); rebuilds %llu, incAppends %llu",
            when,
            s.checkMastersActive ? "on" : "OFF",
            static_cast<unsigned long long>(s.mcCalls), static_cast<unsigned long long>(s.mcPairs),
            static_cast<unsigned long long>(s.mcHits), static_cast<unsigned long long>(s.mcMisses),
            s.mcUnique, static_cast<unsigned long long>(s.mcChecks), static_cast<unsigned long long>(s.mcMismatches),
            s.lookupActive ? "on" : "OFF",
            static_cast<unsigned long long>(s.addFilesCalls), static_cast<unsigned long long>(s.bypassInAddFiles),
            static_cast<unsigned long long>(s.lookupCalls), static_cast<unsigned long long>(s.lookupHits),
            static_cast<unsigned long long>(s.lookupMisses), static_cast<unsigned long long>(s.lookupChecks),
            static_cast<unsigned long long>(s.lookupMismatches),
            s.resolveActive ? "on" : "OFF",
            static_cast<unsigned long long>(s.resolveCalls), static_cast<unsigned long long>(s.resolveFast),
            static_cast<unsigned long long>(s.resolveFallback), static_cast<unsigned long long>(s.resolveMastersCount),
            static_cast<unsigned long long>(s.resolveChecks), static_cast<unsigned long long>(s.resolveMismatches),
            static_cast<unsigned long long>(s.rebuilds), static_cast<unsigned long long>(s.incrementalAppends));
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::modlist
