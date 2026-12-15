#include "io_manager_fast.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <cstring>
#include <vector>

namespace plo::iomgr
{
    namespace
    {
        // Exact 21-byte IOManager::HashKey (vt[8]) verified 1-of-1 unique across SE 1.5.97, AE 1.6.1170, AE 1.7.104:
        //   mov rax, rdx; sar rdx, 38h; sar rax, 10h; movzx ecx, al; movzx eax, dl; lea eax, [rax+rcx*4]; ret
        constexpr std::uint8_t kHashKeyBody[] = {
            0x48, 0x8B, 0xC2,
            0x48, 0xC1, 0xFA, 0x38,
            0x48, 0xC1, 0xF8, 0x10,
            0x0F, 0xB6, 0xC8,
            0x0F, 0xB6, 0xC2,
            0x8D, 0x04, 0x88,
            0xC3,
        };

        // Exact AE 1.6.1170 / 1.7.104 prefixes for vt[2..6], Clear, and unified GetNext.
        constexpr std::uint8_t kFindPrefix[]   = { 0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x30 };
        constexpr std::uint8_t kInsBktPrefix[] = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x40 };
        constexpr std::uint8_t kInsPrefix[]    = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x40 };
        constexpr std::uint8_t kRemKeyPrefix[] = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x30 };
        constexpr std::uint8_t kRemValPrefix[] = { 0x4C, 0x89, 0x44, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x30 };
        // Verifies vt[6] (RemoveByValueInBucket) owns and destroys its by-value NiPointer<IOTask> argument:
        //   mov rcx, [rsi]; test rcx, rcx; jz +19h; mov eax, -1; lock xadd [rcx+8], eax
        constexpr std::uint8_t kRemValParamDtor[] = {
            0x48, 0x8B, 0x0E,
            0x48, 0x85, 0xC9,
            0x74, 0x19,
            0xB8, 0xFF, 0xFF, 0xFF, 0xFF,
            0xF0, 0x0F, 0xC1, 0x41, 0x08,
        };
        constexpr std::uint8_t kClearPrefix[]  = {
            0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x83, 0xEC, 0x30,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
        };
        constexpr std::uint8_t kGetNextPrefix[] = {
            0x40, 0x56, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x83, 0xEC, 0x28,
            0x0F, 0xB6, 0x42, 0x18,
        };

        void EngineTaskIncRef(void* task)
        {
            if (task) {
                InterlockedIncrement(reinterpret_cast<volatile LONG*>(static_cast<std::uint8_t*>(task) + 8));
            }
        }

        void EngineTaskDecRef(void* task)
        {
            if (!task) return;
            auto* ref = reinterpret_cast<volatile LONG*>(static_cast<std::uint8_t*>(task) + 8);
            if (InterlockedDecrement(ref) == 0) {
                using DtorFn = void (*)(void*, std::uint32_t);
                auto** vt = *reinterpret_cast<void***>(task);
                reinterpret_cast<DtorFn>(vt[0])(task, 1);
            }
        }

        struct SrwExclusiveGuard
        {
            SRWLOCK* lock;
            explicit SrwExclusiveGuard(SRWLOCK* l) noexcept : lock(l) { AcquireSRWLockExclusive(lock); }
            ~SrwExclusiveGuard() { ReleaseSRWLockExclusive(lock); }
            SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
            SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
        };

        struct SrwSharedGuard
        {
            SRWLOCK* lock;
            explicit SrwSharedGuard(SRWLOCK* l) noexcept : lock(l) { AcquireSRWLockShared(lock); }
            ~SrwSharedGuard() { ReleaseSRWLockShared(lock); }
            SrwSharedGuard(const SrwSharedGuard&) = delete;
            SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
        };

        IoManagerMapCore& Core()
        {
            static auto* inst = new IoManagerMapCore();
            return *inst;
        }

        IoManagerMapCore::FindFn g_origFind = nullptr;
        IoManagerMapCore::InsBktFn g_origInsBkt = nullptr;
        IoManagerMapCore::InsFn g_origIns = nullptr;
        IoManagerMapCore::RemKeyFn g_origRemKey = nullptr;
        IoManagerMapCore::RemValFn g_origRemVal = nullptr;
        IoManagerMapCore::ClearFn g_origClear = nullptr;
        IoManagerMapCore::GetNextFn g_origGetNext = nullptr;
        std::atomic<bool> g_installed{ false };

        bool TrampFind(void* s, std::int64_t k, void** o) { return g_origFind(s, k, o); }
        bool TrampInsBkt(void* s, std::uint32_t b, std::int64_t k, void** v, bool r) { return g_origInsBkt(s, b, k, v, r); }
        bool TrampIns(void* s, std::int64_t k, void** v, bool r) { return g_origIns(s, k, v, r); }
        bool TrampRemKey(void* s, std::int64_t k) { return g_origRemKey(s, k); }
        bool TrampRemVal(void* s, std::uint32_t b, void** v) { return g_origRemVal(s, b, v); }
        void TrampClear(void* s, bool a) { g_origClear(s, a); }
        bool TrampGetNext(void* s, IoIter* it, std::int64_t* ok, void** ot, bool ab) { return g_origGetNext(s, it, ok, ot, ab); }

        bool Hook_IoFind(void* s, std::int64_t k, void** o) { return Core().Find(s, k, o); }
        bool Hook_IoInsBkt(void* s, std::uint32_t b, std::int64_t k, void** v, bool r) { return Core().InsertInBucket(s, b, k, v, r); }
        bool Hook_IoIns(void* s, std::int64_t k, void** v, bool r) { return Core().Insert(s, k, v, r); }
        bool Hook_IoRemKey(void* s, std::int64_t k) { return Core().RemoveByKey(s, k); }
        bool Hook_IoRemVal(void* s, std::uint32_t b, void** v) { return Core().RemoveByValueInBucket(s, b, v); }
        void Hook_IoClear(void* s, bool a) { Core().Clear(s, a); }
        bool Hook_IoGetNext(void* s, IoIter* it, std::int64_t* ok, void** ot, bool ab) { return Core().GetNext(s, it, ok, ot, ab); }

        bool VerifyFuncPrefixAndLen(
            const match::PeImageView& img,
            std::uintptr_t rva,
            std::size_t expectedLen,
            const std::uint8_t* prefix,
            std::size_t prefixLen) noexcept
        {
            if (!match::InRange(rva, img.text.rva, img.text.size)) return false;
            const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, rva);
            if (!rng || rng->beginRva != rva) return false;
            if ((rng->endRva - rng->beginRva) != expectedLen) return false;
            const std::size_t off = rva - img.text.rva;
            if (off + prefixLen > img.text.size) return false;
            return std::memcmp(img.text.data + off, prefix, prefixLen) == 0;
        }

        // Determines candidate VA bases used by pointer tables inside .rdata:
        // live loaded modules use reinterpret_cast<uintptr_t>(imageBase);
        // offline PE images / unpacked dumps use OptionalHeader.ImageBase (or 0x140000000).
        std::vector<std::uint64_t> CandidatePointerBases(const match::PeImageView& img)
        {
            std::vector<std::uint64_t> bases;
            const std::uint64_t live = reinterpret_cast<std::uint64_t>(img.imageBase);
            if (live != 0) bases.push_back(live);

            if (img.imageBase) {
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img.imageBase);
                if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew < 0x1000) {
                    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(img.imageBase + dos->e_lfanew);
                    if (nt->Signature == IMAGE_NT_SIGNATURE &&
                        nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                        const std::uint64_t pref = nt->OptionalHeader.ImageBase;
                        if (pref != live) bases.push_back(pref);
                    }
                }
            }
            constexpr std::uint64_t kDefaultBase = 0x140000000ull;
            bool hasDefault = false;
            for (const auto b : bases) {
                if (b == kDefaultBase) hasDefault = true;
            }
            if (!hasDefault) bases.push_back(kDefaultBase);
            return bases;
        }
    }  // namespace

    void IoManagerMapCore::Configure(const Bindings& b, const Config& cfg)
    {
        AcquireSRWLockExclusive(&m_lock);
        m_b = b;
        m_cfg = cfg;
        for (auto& bkt : m_buckets) bkt.clear();
        m_extraBuckets.clear();
        m_totalCount = 0;
        m_maxBucketCount = 0;
        m_self.store(nullptr, std::memory_order_release);
        m_active.store(false, std::memory_order_release);
        m_finds.store(0, std::memory_order_relaxed);
        m_inserts.store(0, std::memory_order_relaxed);
        m_remKeys.store(0, std::memory_order_relaxed);
        m_remVals.store(0, std::memory_order_relaxed);
        m_iters.store(0, std::memory_order_relaxed);
        m_checks.store(0, std::memory_order_relaxed);
        m_mismatches.store(0, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&m_lock);
    }

    void IoManagerMapCore::SetOwnedSelf(void* self) noexcept
    {
        m_self.store(self, std::memory_order_release);
    }

    void IoManagerMapCore::SetActive(bool active) noexcept
    {
        m_active.store(active, std::memory_order_release);
    }

    bool IoManagerMapCore::IsActive() const noexcept
    {
        return m_active.load(std::memory_order_acquire);
    }

    bool IoManagerMapCore::ClaimOrMatchSelf(void* self) noexcept
    {
        if (!self || !m_active.load(std::memory_order_acquire)) return false;
        void* cur = m_self.load(std::memory_order_acquire);
        if (cur == self) return true;
        if (cur != nullptr) return false;
        if (m_b.singletonPtrSlot) {
            void* singleton = *m_b.singletonPtrSlot;
            if (singleton && singleton != self) return false;
        }
        void* expected = nullptr;
        return m_self.compare_exchange_strong(expected, self, std::memory_order_acq_rel) || expected == self;
    }

    IoManagerMapCore::BucketMap& IoManagerMapCore::GetBucketLocked(std::uint32_t bucket)
    {
        return (bucket < 24u) ? m_buckets[bucket] : m_extraBuckets[bucket];
    }

    void IoManagerMapCore::AssignOutTask(void** outTask, void* foundVal) const
    {
        if (outTask) {
            void* old = *outTask;
            if (old != foundVal) {
                *outTask = foundVal;
                if (old && m_b.decRef) m_b.decRef(old);
            } else {
                if (foundVal && m_b.decRef) m_b.decRef(foundVal);
            }
        } else {
            if (foundVal && m_b.decRef) m_b.decRef(foundVal);
        }
    }

    bool IoManagerMapCore::Find(void* self, std::int64_t key, void** outTask)
    {
        if (!ClaimOrMatchSelf(self)) return m_b.origFind(self, key, outTask);
        m_finds.fetch_add(1, std::memory_order_relaxed);

        const std::uint32_t bktIdx = HashBucket(key);
        void* foundVal = nullptr;
        bool found = false;

        {
            SrwSharedGuard guard(&m_lock);
            if (bktIdx < 24u) {
                const auto& b = m_buckets[bktIdx];
                const auto it = b.find(key);
                if (it != b.end()) {
                    found = true;
                    foundVal = it->second;
                    if (foundVal && m_b.incRef) m_b.incRef(foundVal);
                }
            } else {
                const auto eb = m_extraBuckets.find(bktIdx);
                if (eb != m_extraBuckets.end()) {
                    const auto it = eb->second.find(key);
                    if (it != eb->second.end()) {
                        found = true;
                        foundVal = it->second;
                        if (foundVal && m_b.incRef) m_b.incRef(foundVal);
                    }
                }
            }
        }

        if (found) {
            AssignOutTask(outTask, foundVal);
        }
        return found;
    }

    bool IoManagerMapCore::InsertInBucket(void* self, std::uint32_t bucket, std::int64_t key, void** valPtr, bool replace)
    {
        if (!ClaimOrMatchSelf(self)) return m_b.origInsBkt(self, bucket, key, valPtr, replace);
        const std::uint64_t opN = m_inserts.fetch_add(1, std::memory_order_relaxed) + 1;

        void* newVal = valPtr ? *valPtr : nullptr;
        void* toRelease = nullptr;
        bool ret = false;

        {
            SrwExclusiveGuard guard(&m_lock);
            auto& b = GetBucketLocked(bucket);
            const auto it = b.find(key);
            if (it != b.end()) {
                if (replace) {
                    if (it->second != newVal) {
                        if (newVal && m_b.incRef) m_b.incRef(newVal);
                        toRelease = it->second;
                        it->second = newVal;
                    }
                    ret = true;
                } else {
                    ret = false;
                }
            } else {
                // Emplace BEFORE incRef so a throwing allocation cannot leak a task reference.
                b.emplace(key, newVal);
                if (newVal && m_b.incRef) m_b.incRef(newVal);
                ++m_totalCount;
                if (b.size() > m_maxBucketCount) {
                    m_maxBucketCount = static_cast<std::uint32_t>(b.size());
                }
                InterlockedIncrement(reinterpret_cast<volatile LONG*>(
                    static_cast<std::uint8_t*>(self) + m_b.countOffset));
                ret = true;
            }

            if (m_cfg.sampleEvery > 0 && (opN % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0) {
                const auto engCnt = static_cast<std::uint32_t>(*reinterpret_cast<const volatile LONG*>(
                    static_cast<const std::uint8_t*>(self) + m_b.countOffset));
                m_checks.fetch_add(1, std::memory_order_relaxed);
                if (engCnt != m_totalCount) {
                    m_mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }

        if (toRelease && m_b.decRef) m_b.decRef(toRelease);
        return ret;
    }

    bool IoManagerMapCore::Insert(void* self, std::int64_t key, void** valPtr, bool replace)
    {
        if (!ClaimOrMatchSelf(self)) return m_b.origIns(self, key, valPtr, replace);
        return InsertInBucket(self, HashBucket(key), key, valPtr, replace);
    }

    bool IoManagerMapCore::RemoveByKey(void* self, std::int64_t key)
    {
        if (!ClaimOrMatchSelf(self)) return m_b.origRemKey(self, key);
        m_remKeys.fetch_add(1, std::memory_order_relaxed);

        const std::uint32_t bktIdx = HashBucket(key);
        void* toRelease = nullptr;
        bool ret = false;

        {
            SrwExclusiveGuard guard(&m_lock);
            auto& b = GetBucketLocked(bktIdx);
            const auto it = b.find(key);
            if (it != b.end()) {
                toRelease = it->second;
                b.erase(it);
                --m_totalCount;
                InterlockedDecrement(reinterpret_cast<volatile LONG*>(
                    static_cast<std::uint8_t*>(self) + m_b.countOffset));
                ret = true;
            }
        }

        if (toRelease && m_b.decRef) m_b.decRef(toRelease);
        return ret;
    }

    bool IoManagerMapCore::RemoveByValueInBucket(void* self, std::uint32_t bucket, void** valPtr)
    {
        if (!ClaimOrMatchSelf(self)) return m_b.origRemVal(self, bucket, valPtr);
        m_remVals.fetch_add(1, std::memory_order_relaxed);

        // MSVC x64 ABI: vt[6] takes NiPointer<IOTask> BY VALUE (passed via hidden pointer valPtr).
        // The callee owns and MUST destroy the argument NiPointer<IOTask> on both hit and miss.
        void* target = valPtr ? *valPtr : nullptr;
        void* toRelease = nullptr;
        bool ret = false;

        {
            SrwExclusiveGuard guard(&m_lock);
            auto& b = GetBucketLocked(bucket);
            for (auto it = b.begin(); it != b.end(); ++it) {
                if (it->second == target) {
                    toRelease = it->second;
                    b.erase(it);
                    --m_totalCount;
                    InterlockedDecrement(reinterpret_cast<volatile LONG*>(
                        static_cast<std::uint8_t*>(self) + m_b.countOffset));
                    ret = true;
                    break;
                }
            }
        }

        if (toRelease && m_b.decRef) m_b.decRef(toRelease);
        if (target && m_b.decRef) m_b.decRef(target);
        return ret;
    }

    bool IoManagerMapCore::GetNext(void* self, IoIter* iter, std::int64_t* outKey, void** outTask, bool advanceBucket)
    {
        if (!m_active.load(std::memory_order_acquire) ||
            !self || self != m_self.load(std::memory_order_acquire)) {
            return m_b.origGetNext(self, iter, outKey, outTask, advanceBucket);
        }
        if (!iter || (iter->flags & 2u) != 0u) return false;
        m_iters.fetch_add(1, std::memory_order_relaxed);

        const std::uint32_t numBkt = *reinterpret_cast<const std::uint32_t*>(
            static_cast<const std::uint8_t*>(self) + m_b.numBucketsOffset);

        for (;;) {
            const std::uint32_t bkt = iter->bucket;
            const bool started = (iter->flags & 1u) != 0u;
            const std::int64_t curKey = iter->curKey;
            std::int64_t foundKey = 0;
            void* foundVal = nullptr;
            bool found = false;

            {
                SrwSharedGuard guard(&m_lock);
                const BucketMap* bp = nullptr;
                if (bkt < 24u) {
                    bp = &m_buckets[bkt];
                } else {
                    const auto eb = m_extraBuckets.find(bkt);
                    if (eb != m_extraBuckets.end()) bp = &eb->second;
                }
                if (bp && !bp->empty()) {
                    const auto it = started ? bp->upper_bound(curKey) : bp->begin();
                    if (it != bp->end()) {
                        foundKey = it->first;
                        foundVal = it->second;
                        if (foundVal && m_b.incRef) m_b.incRef(foundVal);
                        found = true;
                    }
                }
            }

            if (!started) iter->flags |= 1u;
            if (found) {
                iter->curKey = foundKey;
                if (outKey) *outKey = foundKey;
                AssignOutTask(outTask, foundVal);
                return true;
            }
            ++iter->bucket;
            if (iter->bucket >= numBkt) {
                iter->flags |= 2u;
                return false;
            }
            if (!advanceBucket) {
                return false;
            }
            iter->flags &= static_cast<std::uint8_t>(~1u);
        }
    }

    void IoManagerMapCore::Clear(void* self, bool arg)
    {
        if (m_active.load(std::memory_order_acquire) &&
            self && self == m_self.load(std::memory_order_acquire)) {
            std::vector<void*> toRelease;
            {
                SrwExclusiveGuard guard(&m_lock);
                auto drain = [&](BucketMap& b) {
                    for (const auto& kv : b) {
                        if (kv.second) toRelease.push_back(kv.second);
                    }
                    b.clear();
                };
                for (auto& b : m_buckets) drain(b);
                for (auto& kv : m_extraBuckets) drain(kv.second);
                m_extraBuckets.clear();
                m_totalCount = 0;
                InterlockedExchange(reinterpret_cast<volatile LONG*>(
                    static_cast<std::uint8_t*>(self) + m_b.countOffset), 0);
                // Vanilla buckets are empty while owned; invoke origClear under m_lock so no
                // concurrent Insert can slip between our clear and origClear's zeroing of count.
                if (m_b.origClear) {
                    m_b.origClear(self, arg);
                }
            }
            if (m_b.decRef) {
                for (void* t : toRelease) m_b.decRef(t);
            }
            return;
        }
        if (m_b.origClear) {
            m_b.origClear(self, arg);
        }
    }

    Stats IoManagerMapCore::GetStats() const noexcept
    {
        auto* self = const_cast<IoManagerMapCore*>(this);
        AcquireSRWLockShared(&self->m_lock);
        const std::uint32_t live = m_totalCount;
        const std::uint32_t maxBkt = m_maxBucketCount;
        ReleaseSRWLockShared(&self->m_lock);
        return {
            m_inserts.load(std::memory_order_relaxed),
            m_finds.load(std::memory_order_relaxed),
            m_remKeys.load(std::memory_order_relaxed),
            m_remVals.load(std::memory_order_relaxed),
            m_iters.load(std::memory_order_relaxed),
            m_checks.load(std::memory_order_relaxed),
            m_mismatches.load(std::memory_order_relaxed),
            live,
            maxBkt,
        };
    }

    MatchResult FindAndVerifyIoManagerFastMap(const match::PeImageView& img)
    {
        MatchResult out{};
        if (!img.text.data || !img.rdata.data || img.pdata.empty()) return out;

        // 1. Find unique 21-byte IOManager::HashKey (vt[8]) in .text.
        const std::size_t hkOff = match::FindBytes(
            img.text.data, img.text.size, 0, img.text.size, kHashKeyBody, sizeof(kHashKeyBody));
        if (hkOff == match::kNotFound) return out;
        if (match::FindBytes(img.text.data, img.text.size, hkOff + 1, img.text.size, kHashKeyBody, sizeof(kHashKeyBody)) != match::kNotFound) {
            return out;  // ambiguous
        }
        const std::uintptr_t hashKeyRva = img.text.rva + hkOff;

        // 2. Locate IOManager vtable slot 8 in .rdata using the image's pointer base.
        std::uintptr_t vtRva = 0;
        std::uint64_t matchedPtrBase = 0;
        const auto candBases = CandidatePointerBases(img);
        for (const std::uint64_t ptrBase : candBases) {
            const std::uint64_t targetVa = ptrBase + hashKeyRva;
            std::uint8_t needle[8]{};
            std::memcpy(needle, &targetVa, sizeof(needle));

            std::size_t pos = 0;
            int hits = 0;
            std::size_t foundSlot8Off = 0;
            while (pos + 8 <= img.rdata.size) {
                const std::size_t off = match::FindBytes(img.rdata.data, img.rdata.size, pos, img.rdata.size, needle, 8);
                if (off == match::kNotFound) break;
                if ((off & 7u) == 0 && off >= 8 * 8) {
                    foundSlot8Off = off;
                    ++hits;
                }
                pos = off + 8;
            }
            if (hits == 1) {
                vtRva = img.rdata.rva + foundSlot8Off - 8 * 8;
                matchedPtrBase = ptrBase;
                break;
            }
        }
        if (vtRva == 0 || matchedPtrBase == 0) return out;

        const std::size_t vtOff = vtRva - img.rdata.rva;
        if (vtOff + 9 * 8 > img.rdata.size) return out;

        auto readSlotRva = [&](std::size_t slot) -> std::uintptr_t {
            std::uint64_t va = 0;
            std::memcpy(&va, img.rdata.data + vtOff + slot * 8, sizeof(va));
            if (va < matchedPtrBase) return 0;
            return static_cast<std::uintptr_t>(va - matchedPtrBase);
        };

        const std::uintptr_t vtFindRva   = readSlotRva(2);
        const std::uintptr_t vtInsBktRva = readSlotRva(3);
        const std::uintptr_t vtInsRva    = readSlotRva(4);
        const std::uintptr_t vtRemKeyRva = readSlotRva(5);
        const std::uintptr_t vtRemValRva = readSlotRva(6);

        // 3. Strictly verify AE 1.6+/1.7+ vtable[2..6] lengths, prologues, and vt[6] parameter-dtor ABI.
        if (!VerifyFuncPrefixAndLen(img, vtFindRva,   0x11D, kFindPrefix,   sizeof(kFindPrefix)) ||
            !VerifyFuncPrefixAndLen(img, vtInsBktRva, 0x0A9, kInsBktPrefix, sizeof(kInsBktPrefix)) ||
            !VerifyFuncPrefixAndLen(img, vtInsRva,    0x0B7, kInsPrefix,    sizeof(kInsPrefix)) ||
            !VerifyFuncPrefixAndLen(img, vtRemKeyRva, 0x0A1, kRemKeyPrefix, sizeof(kRemKeyPrefix)) ||
            !VerifyFuncPrefixAndLen(img, vtRemValRva, 0x0B5, kRemValPrefix, sizeof(kRemValPrefix))) {
            return out;
        }
        const std::size_t remValOff = vtRemValRva - img.text.rva;
        if (match::FindBytes(
                img.text.data + remValOff, 0x0B5, 0, 0x0B5, kRemValParamDtor, sizeof(kRemValParamDtor)) == match::kNotFound) {
            return out;
        }

        // 4. Locate IOManager::ctor (LEA of vtRva inside a 0x11A-byte function with 1 caller)
        //    and extract g_ioManager pointer RVA from `call ctor; nop; mov [rip+disp32], rax`.
        const auto vtRefs = match::FindRipRefs(img.text.data, img.text.rva, img.text.size, vtRva);
        std::uintptr_t ctorRva = 0;
        std::uintptr_t ioMgrPtrRva = 0;
        int ctorMatches = 0;
        for (const std::uintptr_t refRva : vtRefs) {
            const pe::RuntimeFuncRange* rng = pe::FindRuntimeFunction(img.pdata, refRva);
            if (!rng || (rng->endRva - rng->beginRva) != 0x11A) continue;
            // Count direct callers of rng->beginRva
            std::uintptr_t callSite = 0;
            int callerCount = 0;
            for (std::size_t i = 0; i + 13 <= img.text.size; ++i) {
                if (img.text.data[i] != 0xE8) continue;
                const std::uintptr_t sRva = img.text.rva + i;
                if (match::DecodeRel32(sRva + 5, img.text.data + i + 1) != rng->beginRva) continue;
                if (!pe::FindRuntimeFunction(img.pdata, sRva)) continue;
                callSite = sRva;
                ++callerCount;
            }
            if (callerCount != 1) continue;
            const std::size_t cOff = callSite - img.text.rva;
            const std::uint8_t* after = img.text.data + cOff + 5;
            if (after[0] == 0x90 && after[1] == 0x48 && after[2] == 0x89 && after[3] == 0x05) {
                ctorRva = rng->beginRva;
                ioMgrPtrRva = match::DecodeRel32(callSite + 13, after + 4);
                ++ctorMatches;
            }
        }
        if (ctorMatches != 1 || ctorRva == 0 || ioMgrPtrRva == 0) return out;

        // 5. Locate unified GetNext in (vtFindRva, vtRemValRva) and Clear in (vtRemValRva, vtRemKeyRva).
        std::uintptr_t getNextRva = 0;
        int getNextHits = 0;
        std::uintptr_t clearRva = 0;
        int clearHits = 0;
        for (const auto& fn : img.pdata) {
            if (fn.beginRva > vtFindRva && fn.beginRva < vtRemValRva) {
                if (VerifyFuncPrefixAndLen(img, fn.beginRva, 0x3F5, kGetNextPrefix, sizeof(kGetNextPrefix))) {
                    getNextRva = fn.beginRva;
                    ++getNextHits;
                }
            }
            if (fn.beginRva > vtRemValRva && fn.beginRva < vtRemKeyRva) {
                if (VerifyFuncPrefixAndLen(img, fn.beginRva, 0x1B4, kClearPrefix, sizeof(kClearPrefix))) {
                    clearRva = fn.beginRva;
                    ++clearHits;
                }
            }
        }
        if (getNextHits != 1 || clearHits != 1) return out;

        // 6. Verify both Clear and GetNext have safely detourable prologues.
        const std::size_t clrOff = clearRva - img.text.rva;
        const std::size_t gnOff = getNextRva - img.text.rva;
        if (match::MeasureSafePrologueLen(img.text.data + clrOff, img.text.size - clrOff) < 5 ||
            match::MeasureSafePrologueLen(img.text.data + gnOff, img.text.size - gnOff) < 5) {
            return out;
        }

        out.found = true;
        out.hashKeyRva = hashKeyRva;
        out.vtableRva = vtRva;
        out.ctorRva = ctorRva;
        out.ioMgrPtrRva = ioMgrPtrRva;
        out.vtFindRva = vtFindRva;
        out.vtInsBktRva = vtInsBktRva;
        out.vtInsRva = vtInsRva;
        out.vtRemKeyRva = vtRemKeyRva;
        out.vtRemValRva = vtRemValRva;
        out.clearRva = clearRva;
        out.getNextRva = getNextRva;
        return out;
    }

    bool Install(const match::PeImageView& img, const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[IOManagerFastMap] disabled in INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        const MatchResult m = FindAndVerifyIoManagerFastMap(img);
        if (!m.found) {
            Log("[IOManagerFastMap] not present on this runtime (AE 1.6+/1.7+ unified GetNext ABI only); skipping");
            return false;
        }

        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        auto* const volatile* ioMgrSlot = reinterpret_cast<void* const volatile*>(base + m.ioMgrPtrRva);
        void* existing = *ioMgrSlot;
        if (existing) {
            const auto cnt = *reinterpret_cast<const volatile std::uint32_t*>(
                static_cast<const std::uint8_t*>(existing) + 0x30);
            if (cnt != 0) {
                Log("[IOManagerFastMap] [warn] IOManager already populated (count=%u); skipping", cnt);
                return false;
            }
        }

        // Verify live vtable slots still point to exact unpatched engine functions.
        auto** vt = reinterpret_cast<void**>(base + m.vtableRva);
        if (vt[2] != reinterpret_cast<void*>(base + m.vtFindRva) ||
            vt[3] != reinterpret_cast<void*>(base + m.vtInsBktRva) ||
            vt[4] != reinterpret_cast<void*>(base + m.vtInsRva) ||
            vt[5] != reinterpret_cast<void*>(base + m.vtRemKeyRva) ||
            vt[6] != reinterpret_cast<void*>(base + m.vtRemValRva)) {
            Log("[IOManagerFastMap] [warn] live IOManager vtable slots at +0x%llX already modified; skipping",
                static_cast<unsigned long long>(m.vtableRva));
            return false;
        }

        // Store original vtable function pointers and configure core BEFORE committing any hook.
        g_origFind   = reinterpret_cast<IoManagerMapCore::FindFn>(vt[2]);
        g_origInsBkt = reinterpret_cast<IoManagerMapCore::InsBktFn>(vt[3]);
        g_origIns    = reinterpret_cast<IoManagerMapCore::InsFn>(vt[4]);
        g_origRemKey = reinterpret_cast<IoManagerMapCore::RemKeyFn>(vt[5]);
        g_origRemVal = reinterpret_cast<IoManagerMapCore::RemValFn>(vt[6]);

        IoManagerMapCore::Bindings b{};
        b.origFind = &TrampFind;
        b.origInsBkt = &TrampInsBkt;
        b.origIns = &TrampIns;
        b.origRemKey = &TrampRemKey;
        b.origRemVal = &TrampRemVal;
        b.origClear = &TrampClear;
        b.origGetNext = &TrampGetNext;
        b.incRef = &EngineTaskIncRef;
        b.decRef = &EngineTaskDecRef;
        b.singletonPtrSlot = ioMgrSlot;
        b.numBucketsOffset = 0x10;
        b.countOffset = 0x30;
        Core().Configure(b, cfg);
        if (existing) Core().SetOwnedSelf(existing);

        DWORD oldProtect = 0;
        if (!VirtualProtect(&vt[2], 5 * sizeof(void*), PAGE_READWRITE, &oldProtect)) {
            Log("[IOManagerFastMap] [warn] VirtualProtect on vtable failed (%lu); skipping", GetLastError());
            return false;
        }

        if (!hook::InstallPrologueDetour("IOManager::Clear",   base + m.clearRva,   &Hook_IoClear,   g_origClear) ||
            !hook::InstallPrologueDetour("IOManager::GetNext", base + m.getNextRva, &Hook_IoGetNext, g_origGetNext)) {
            DWORD ignored = 0;
            VirtualProtect(&vt[2], 5 * sizeof(void*), oldProtect, &ignored);
            Log("[IOManagerFastMap] [warn] Clear/GetNext detour install failed; skipping");
            return false;
        }

        // Activate core immediately before exposing the vtable pointers so first callers enter fast path atomically.
        Core().SetActive(true);
        std::atomic_thread_fence(std::memory_order_release);

        vt[2] = reinterpret_cast<void*>(&Hook_IoFind);
        vt[3] = reinterpret_cast<void*>(&Hook_IoInsBkt);
        vt[4] = reinterpret_cast<void*>(&Hook_IoIns);
        vt[5] = reinterpret_cast<void*>(&Hook_IoRemKey);
        vt[6] = reinterpret_cast<void*>(&Hook_IoRemVal);
        DWORD ignored = 0;
        VirtualProtect(&vt[2], 5 * sizeof(void*), oldProtect, &ignored);

        g_installed.store(true, std::memory_order_release);
        Log("[IOManagerFastMap] installed vt=+0x%llX ptr=+0x%llX Clear=+0x%llX GetNext=+0x%llX (existing=%p)",
            static_cast<unsigned long long>(m.vtableRva),
            static_cast<unsigned long long>(m.ioMgrPtrRva),
            static_cast<unsigned long long>(m.clearRva),
            static_cast<unsigned long long>(m.getNextRva),
            existing);
        return true;
    }

    void LogSummary(const char* phase)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const Stats st = Core().GetStats();
        Log("[IOManagerFastMap] [%s] inserts=%llu finds=%llu remKeys=%llu remVals=%llu iters=%llu "
            "live=%u maxBkt=%u checks=%llu mismatches=%llu",
            phase ? phase : "summary",
            static_cast<unsigned long long>(st.inserts),
            static_cast<unsigned long long>(st.finds),
            static_cast<unsigned long long>(st.remKeys),
            static_cast<unsigned long long>(st.remVals),
            static_cast<unsigned long long>(st.iters),
            st.liveCount,
            st.maxBucketCount,
            static_cast<unsigned long long>(st.checks),
            static_cast<unsigned long long>(st.mismatches));
    }
}  // namespace plo::iomgr
