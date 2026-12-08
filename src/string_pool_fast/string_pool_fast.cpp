#include "string_pool_fast.h"

#include "../common/detour.h"
#include "../common/logger.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <intrin.h>
#include <nmmintrin.h>
#include <set>
#include <unordered_map>

namespace plo::strpool
{
    namespace
    {
        // First 32 entries (64 bytes) of Skyrim's standard reflected CRC-16 (poly 0xA001) table in .rdata.
        constexpr std::uint16_t kCrc16Prefix[32] = {
            0x0000, 0xC0C1, 0xC181, 0x0140, 0xC301, 0x03C0, 0x0280, 0xC241,
            0xC601, 0x06C0, 0x0780, 0xC741, 0x0500, 0xC5C1, 0xC481, 0x0440,
            0xCC01, 0x0CC0, 0x0D80, 0xCD41, 0x0F00, 0xCFC1, 0xCE81, 0x0E40,
            0x0A00, 0xCAC1, 0xCB81, 0x0B40, 0xC901, 0x09C0, 0x0880, 0xC841,
        };

        bool CpuSupportsSse42() noexcept
        {
            int info[4]{};
            __cpuid(info, 1);
            return (info[2] & (1 << 20)) != 0;
        }

        using SpGetPoolFn = SpPool* (*)();
        using SpLookupCIFn = void (*)(SpEntry** out, const char* text, std::uint32_t bucket, std::uint32_t length);
        using SpLookupCSFn = void (*)(const char** outStrPtr, const char* text);
        using SpInsertAtHeadFn = void (*)(
            SpEntry** out, const void* text, std::uint32_t bucket, std::uint32_t length, std::uint32_t size, bool wide);
        using SpAllocEntryFn = void (*)(
            SpEntry** out, const void* text, std::uint32_t bucket, std::uint32_t length, std::uint32_t size, bool wide);
        using SpReleaseFn = void (*)(const char** strPtr);
        using MmDeallocFn = void (*)(void* mm, void* ptr, std::uint32_t a3);

        SpGetPoolFn e_GetPool = nullptr;
        SpLookupCIFn o_LookupCI = nullptr;
        SpLookupCSFn o_LookupCS = nullptr;
        SpInsertAtHeadFn o_InsertAtHead = nullptr;
        SpAllocEntryFn o_AllocEntry = nullptr;
        SpReleaseFn e_Release = nullptr;
        MmDeallocFn e_MmDealloc = nullptr;

        const std::uint16_t* g_crcTable = nullptr;
        SpPool* g_pool = nullptr;

        Config g_cfg{};
        bool g_samplePow2 = true;
        std::uint64_t g_sampleMask = 4095;

        struct Stripe
        {
            bool active = false;
            bool csBuilt = false;
            SpEntryMap ciMap;
            SpEntryMap csMap;
            std::uint64_t ciCalls = 0, ciHits = 0, ciMisses = 0, ciFb = 0;
            std::uint64_t csCalls = 0, csHits = 0, csMisses = 0, csFb = 0;
            std::uint64_t seededBuckets = 0, seededEntries = 0, releases = 0;
            std::uint64_t checks = 0, missWalks = 0;
        };

        Stripe g_stripes[32];
        BucketHeadTracker g_headTracker;
        std::uint8_t g_seeded[kBuckets]{};
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_globalOn{ false };
        std::atomic<bool> g_allowCsBuild{ false };
        std::atomic<bool> g_bgCsStarted{ false };
        std::atomic<bool> g_tornDown{ false };
        std::atomic<std::uint64_t> g_mismatches{ 0 };
        std::atomic<std::uint32_t> g_bgNextStripe{ 0 };
        HANDLE g_bgCsWorkers[4]{ nullptr, nullptr, nullptr, nullptr };
        thread_local std::uint64_t t_sampleCounter = 0;

        inline bool ShouldSample(std::uint64_t n) noexcept
        {
            if (n <= static_cast<std::uint64_t>(g_cfg.compareFirst)) return true;
            if (g_cfg.sampleEvery <= 0) return false;
            return g_samplePow2 ? ((n & g_sampleMask) == 0ull)
                                : ((n % static_cast<std::uint64_t>(g_cfg.sampleEvery)) == 0ull);
        }

        inline void SpLock(SpSpinLock* l) noexcept
        {
            const std::uint32_t tid = GetCurrentThreadId();
            _mm_lfence();
            if (l->owner == tid) {
                _InterlockedIncrement(&l->count);
                return;
            }
            std::uint32_t spins = 0;
            while (_InterlockedCompareExchange(&l->count, 1, 0) != 0) {
                _mm_pause();
                if (++spins >= 10000u) {
                    Sleep(1);
                } else {
                    Sleep(0);
                }
            }
            _mm_lfence();
            l->owner = tid;
            _mm_sfence();
        }

        inline void SpUnlock(SpSpinLock* l) noexcept
        {
            if (l->owner != GetCurrentThreadId()) return;
            if (l->count == 1) {
                l->owner = 0;
                _InterlockedCompareExchange(&l->count, 0, 1);
            } else {
                _InterlockedDecrement(&l->count);
            }
        }

        inline void SpIncRef(SpEntry* e) noexcept
        {
            LONG cur = static_cast<LONG>(e->flags);
            for (;;) {
                if ((static_cast<std::uint32_t>(cur) & 0x7FFFu) >= 0x7FFFu) break;
                const LONG prev =
                    _InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&e->flags), cur + 1, cur);
                if (prev == cur) break;
                cur = prev;
            }
        }

        inline std::uint64_t FinalizeHash(std::uint32_t crc32c, std::uint32_t bucket, std::uint32_t len) noexcept
        {
            std::uint64_t h = (static_cast<std::uint64_t>(crc32c) << 32) |
                              (static_cast<std::uint64_t>(bucket) << 16) |
                              static_cast<std::uint64_t>(len & 0xFFFFu);
            h ^= h >> 30;
            h *= 0xBF58476D1CE4E5B9ULL;
            h ^= h >> 27;
            return h ? h : 1ULL;
        }

        inline std::uint64_t HashCI(std::uint32_t bucket, const char* s, std::uint32_t& outLen, bool& outAscii) noexcept
        {
            const auto len = static_cast<std::uint32_t>(std::strlen(s));
            std::uint64_t c64 = 0x811C9DC5ULL;
            std::uint64_t hiBits = 0;
            std::uint32_t i = 0;
            for (; i + 8u <= len; i += 8u) {
                std::uint64_t w = 0;
                std::memcpy(&w, s + i, 8);
                hiBits |= w;
                c64 = _mm_crc32_u64(c64, SwarLower8(w));
            }
            auto c32 = static_cast<std::uint32_t>(c64);
            for (; i < len; ++i) {
                auto c = static_cast<unsigned char>(s[i]);
                hiBits |= static_cast<std::uint64_t>(c) << 56;
                if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32u);
                c32 = _mm_crc32_u8(c32, c);
            }
            outLen = len;
            outAscii = ((hiBits & 0x8080808080808080ULL) == 0ULL);
            return FinalizeHash(c32, bucket, len);
        }

        inline std::uint64_t HashCS(std::uint32_t bucket, const char* s) noexcept
        {
            std::uint32_t c32 = 0x811C9DC5u;
            std::uint32_t len = 0;
            for (const auto* p = reinterpret_cast<const unsigned char*>(s); *p; ++p, ++len) {
                c32 = _mm_crc32_u8(c32, *p);
            }
            return FinalizeHash(c32, bucket, len);
        }

        inline void IndexEntryLocked(Stripe& st, std::uint32_t bucket, SpEntry* e)
        {
            if (!e || (e->flags & kWideBit)) return;
            std::uint32_t len = 0;
            bool ascii = true;
            const std::uint64_t hCI = HashCI(bucket, e->text, len, ascii);
            if (ascii) st.ciMap.Insert(hCI, e, 131072u);
            if (st.csBuilt) {
                st.csMap.Insert(HashCS(bucket, e->text), e, 16384u);
            }
        }

        inline void UnindexEntryLocked(Stripe& st, std::uint32_t bucket, SpEntry* e)
        {
            if (!e || (e->flags & kWideBit)) return;
            std::uint32_t len = 0;
            bool ascii = true;
            const std::uint64_t hCI = HashCI(bucket, e->text, len, ascii);
            if (ascii) st.ciMap.Remove(hCI, e);
            if (st.csBuilt) {
                st.csMap.Remove(HashCS(bucket, e->text), e);
            }
        }

        inline void EnsureSeededLocked(std::uint32_t bucket, Stripe& st)
        {
            if (g_seeded[bucket]) return;
            g_seeded[bucket] = 1;
            ++st.seededBuckets;
            SpEntry* head = g_pool->buckets[bucket];
            g_headTracker.OnSeeded(bucket, head);
            for (SpEntry* e = head; e; e = e->next) {
                if (!(e->flags & kWideBit)) {
                    IndexEntryLocked(st, bucket, e);
                    ++st.seededEntries;
                }
            }
        }

        inline void BuildCsMapLocked(std::uint32_t stripeIdx, Stripe& st)
        {
            if (st.csBuilt) return;
            st.csBuilt = true;
            std::size_t need = 65536u;
            const std::size_t target = (st.ciMap.used * 2u) + 1024u;
            while (need < target) need *= 2u;
            st.csMap.ReserveInitial(need);
            for (std::uint32_t b = stripeIdx; b < kBuckets; b += 32u) {
                if (!g_seeded[b]) continue;
                for (SpEntry* e = g_pool->buckets[b]; e; e = e->next) {
                    if (!(e->flags & kWideBit)) {
                        st.csMap.Insert(HashCS(b, e->text), e, 65536u);
                    }
                }
            }
        }

        inline SpEntry* FindCILocked(
            const Stripe& st, std::uint32_t bucket, std::uint64_t hCI, const char* text, std::uint32_t len) noexcept
        {
            if (st.ciMap.slots.empty()) return nullptr;
            const std::size_t mask = st.ciMap.slots.size() - 1u;
            std::size_t i = static_cast<std::size_t>(hCI) & mask;
            for (;;) {
                const SpSlot& s = st.ciMap.slots[i];
                if (!s.entry) return nullptr;
                if (s.hash == hCI && ((s.entry->flags >> 16) == bucket) && EqCI(s.entry->text, text, len)) {
                    return s.entry;
                }
                i = (i + 1u) & mask;
            }
        }

        inline SpEntry* FindCSLocked(
            const Stripe& st, std::uint32_t bucket, std::uint64_t hCS, const char* text, std::uint32_t len) noexcept
        {
            if (st.csMap.slots.empty()) return nullptr;
            const std::size_t mask = st.csMap.slots.size() - 1u;
            std::size_t i = static_cast<std::size_t>(hCS) & mask;
            for (;;) {
                const SpSlot& s = st.csMap.slots[i];
                if (!s.entry) return nullptr;
                if (s.hash == hCS && ((s.entry->flags >> 16) == bucket) &&
                    std::memcmp(s.entry->text, text, len + 1u) == 0) {
                    return s.entry;
                }
                i = (i + 1u) & mask;
            }
        }

        void Hook_InsertAtHead(
            SpEntry** out, const void* text, std::uint32_t bucket, std::uint32_t length, std::uint32_t size, bool wide)
        {
            o_InsertAtHead(out, text, bucket, length, size, wide);
            if (!g_globalOn.load(std::memory_order_acquire)) return;
            if (out && *out && bucket < kBuckets && g_pool) {
                Stripe& st = g_stripes[bucket & 31u];
                // Per-stripe st.active check closes the race window between g_globalOn=false and Teardown().
                if (g_pool->locks[bucket & 31u].owner == GetCurrentThreadId()) {
                    if (st.active && g_seeded[bucket]) {
                        if (!wide) {
                            IndexEntryLocked(st, bucket, *out);
                        }
                        g_headTracker.OnInsert(bucket, g_pool->buckets[bucket]);
                    }
                } else if (!wide && g_globalOn.load(std::memory_order_acquire)) {
                    if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                        Log("[BSStringPoolFast] [warn] unlocked InsertAtHead on bucket %u; disabling", bucket);
                    }
                }
            }
        }

        void Hook_AllocEntry(
            SpEntry** out, const void* text, std::uint32_t bucket, std::uint32_t length, std::uint32_t size, bool wide)
        {
            o_AllocEntry(out, text, bucket, length, size, wide);
            if (!g_globalOn.load(std::memory_order_acquire)) return;
            if (out && *out && bucket < kBuckets && g_pool) {
                Stripe& st = g_stripes[bucket & 31u];
                if (g_pool->locks[bucket & 31u].owner == GetCurrentThreadId()) {
                    if (st.active && g_seeded[bucket]) {
                        if (!wide) {
                            IndexEntryLocked(st, bucket, *out);
                        }
                        g_headTracker.OnInsert(bucket, g_pool->buckets[bucket]);
                    }
                } else if (!wide && g_globalOn.load(std::memory_order_acquire)) {
                    if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                        Log("[BSStringPoolFast] [warn] unlocked AllocEntry on bucket %u; disabling", bucket);
                    }
                }
            }
        }

        void Hook_ReleaseFree(void* mm, void* ptr, std::uint32_t a3)
        {
            if (g_globalOn.load(std::memory_order_acquire) && ptr && g_pool) {
                auto* e = static_cast<SpEntry*>(ptr);
                if (!(e->flags & kWideBit)) {
                    const std::uint32_t bucket = e->flags >> 16;
                    if (bucket < kBuckets) {
                        SpSpinLock* lk = &g_pool->locks[bucket & 31u];
                        // Always acquire the recursive stripe lock so unindexing is safe even if the
                        // engine released the stripe lock before calling MmDealloc.
                        SpLock(lk);
                        Stripe& st = g_stripes[bucket & 31u];
                        if (st.active && g_seeded[bucket]) {
                            UnindexEntryLocked(st, bucket, e);
                            g_headTracker.OnRelease(bucket, e, g_pool->buckets[bucket]);
                            ++st.releases;
                        }
                        SpUnlock(lk);
                    }
                }
            }
            e_MmDealloc(mm, ptr, a3);
        }

        void Hook_LookupCI(SpEntry** out, const char* text, std::uint32_t bucket, std::uint32_t length)
        {
            if (!g_globalOn.load(std::memory_order_acquire) || !out || !text || bucket >= kBuckets) {
                o_LookupCI(out, text, bucket, length);
                return;
            }
            std::uint32_t actualLen = 0;
            bool ascii = true;
            const std::uint64_t hCI = HashCI(bucket, text, actualLen, ascii);
            if (!ascii || actualLen != length) {
                o_LookupCI(out, text, bucket, length);
                return;
            }

            SpSpinLock* lock = &g_pool->locks[bucket & 31u];
            SpLock(lock);
            Stripe& st = g_stripes[bucket & 31u];
            if (!st.active || !g_globalOn.load(std::memory_order_acquire)) {
                SpUnlock(lock);
                o_LookupCI(out, text, bucket, length);
                return;
            }
            ++st.ciCalls;
            EnsureSeededLocked(bucket, st);
            SpEntry* hit = FindCILocked(st, bucket, hCI, text, length);

            const std::uint64_t n = ++t_sampleCounter;
            const bool doCheck = ShouldSample(n);
            if (doCheck) {
                ++st.checks;
                SpEntry* truth = nullptr;
                for (SpEntry* e = g_pool->buckets[bucket]; e; e = e->next) {
                    if (!(e->flags & kWideBit) && _stricmp(e->text, text) == 0) {
                        truth = e;
                        break;
                    }
                }
                if (hit != truth) {
                    g_mismatches.fetch_add(1, std::memory_order_relaxed);
                    if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                        Log("[BSStringPoolFast] CI MISMATCH bucket=%u text='%.64s' fast=%p truth=%p; disabling",
                            bucket, text, static_cast<void*>(hit), static_cast<void*>(truth));
                    }
                    SpUnlock(lock);
                    o_LookupCI(out, text, bucket, length);
                    return;
                }
            }

            if (hit) {
                SpIncRef(hit);
                *out = hit;
                ++st.ciHits;
            } else {
                // O(1) duplicate guard on misses: only walk the bucket chain when the bucket head
                // differs from expectedHead (runs on both sampled and unsampled misses so OnInsert
                // can never overwrite an unresynced head with unindexed prefix entries).
                if (g_headTracker.NeedsMissWalk(bucket, g_pool->buckets[bucket])) {
                    ++st.missWalks;
                    if (SpEntry* dup = VerifyUnsampledMissLocked(
                            g_headTracker,
                            bucket,
                            g_pool->buckets[bucket],
                            [text](const SpEntry* e) { return _stricmp(e->text, text) == 0; },
                            [&st, bucket](SpEntry* e) { IndexEntryLocked(st, bucket, e); })) {
                        g_mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                            Log("[BSStringPoolFast] CI miss-walk found unindexed entry bucket=%u text='%.64s' entry=%p; disabling",
                                bucket, text, static_cast<void*>(dup));
                        }
                        SpIncRef(dup);
                        *out = dup;
                        SpUnlock(lock);
                        return;
                    }
                }
                ++st.ciMisses;
                SpEntry* fresh = nullptr;
                o_InsertAtHead(&fresh, text, bucket, length, length + 1u, false);
                if (fresh && !(fresh->flags & kWideBit)) {
                    st.ciMap.Insert(hCI, fresh, 131072u);
                    if (st.csBuilt) {
                        st.csMap.Insert(HashCS(bucket, fresh->text), fresh, 16384u);
                    }
                }
                g_headTracker.OnInsert(bucket, g_pool->buckets[bucket]);
                *out = fresh;
            }
            SpUnlock(lock);
        }

        void Hook_LookupCS(const char** outStrPtr, const char* text)
        {
            if (!g_globalOn.load(std::memory_order_acquire) ||
                !g_allowCsBuild.load(std::memory_order_acquire) ||
                !outStrPtr || !text || !text[0]) {
                o_LookupCS(outStrPtr, text);
                return;
            }

            std::uint32_t bCS = 0, bCI = 0, len = 0;
            bool ascii = true;
            std::uint32_t c32Base = 0x811C9DC5u;
            const std::uint16_t* crc = g_crcTable;
            for (const auto* p = reinterpret_cast<const unsigned char*>(text); *p; ++p, ++len) {
                const unsigned char c = *p;
                if (c >= 0x80u) ascii = false;
                bCS = (bCS >> 8) ^ crc[(bCS ^ c) & 0xFFu];
                const unsigned char cu = (c >= 'a' && c <= 'z') ? static_cast<unsigned char>(c - 0x20u) : c;
                bCI = (bCI >> 8) ^ crc[(bCI ^ cu) & 0xFFu];
                c32Base = _mm_crc32_u8(c32Base, c);
            }
            if (!ascii || bCS == bCI) {
                o_LookupCS(outStrPtr, text);
                return;
            }

            const char* oldStr = *outStrPtr;
            const std::uint64_t hCS_ci = FinalizeHash(c32Base, bCI, len);
            const std::uint64_t hCS_cs = FinalizeHash(c32Base, bCS, len);
            const std::uint64_t n = ++t_sampleCounter;
            const bool doCheck = ShouldSample(n);

            // Step B1: exact match in bucketCI
            SpSpinLock* lockCI = &g_pool->locks[bCI & 31u];
            SpLock(lockCI);
            Stripe& stCI = g_stripes[bCI & 31u];
            if (!stCI.active || !g_globalOn.load(std::memory_order_acquire)) {
                SpUnlock(lockCI);
                o_LookupCS(outStrPtr, text);
                return;
            }
            ++stCI.csCalls;
            EnsureSeededLocked(bCI, stCI);
            if (!stCI.csBuilt) BuildCsMapLocked(bCI & 31u, stCI);
            SpEntry* hit = FindCSLocked(stCI, bCI, hCS_ci, text, len);
            if (doCheck) {
                ++stCI.checks;
                SpEntry* truth = nullptr;
                for (SpEntry* e = g_pool->buckets[bCI]; e; e = e->next) {
                    if (!(e->flags & kWideBit) && std::strcmp(e->text, text) == 0) {
                        truth = e;
                        break;
                    }
                }
                if (truth != hit) {
                    g_mismatches.fetch_add(1, std::memory_order_relaxed);
                    if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                        Log("[BSStringPoolFast] CS(B1) MISMATCH bCI=%u text='%.64s' fast=%p truth=%p; disabling",
                            bCI, text, static_cast<void*>(hit), static_cast<void*>(truth));
                    }
                    SpUnlock(lockCI);
                    o_LookupCS(outStrPtr, text);
                    return;
                }
            }
            if (hit) {
                SpIncRef(hit);
                ++stCI.csHits;
                SpUnlock(lockCI);
                const char* fastText = hit->text;
                if (doCheck) {
                    // End-to-end vanilla check verifies CRC16 bucket calculation directly against o_LookupCS.
                    const char* tmp = nullptr;
                    o_LookupCS(&tmp, text);
                    const bool match = (tmp == fastText);
                    if (tmp) e_Release(&tmp);
                    if (!match) {
                        g_mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                            Log("[BSStringPoolFast] CS(B1-vanilla) MISMATCH bCI=%u text='%.64s' fast=%p vanilla=%p; disabling",
                                bCI, text, static_cast<const void*>(fastText), static_cast<const void*>(tmp));
                        }
                    }
                }
                *outStrPtr = fastText;
                if (oldStr) e_Release(&oldStr);
                return;
            }
            SpUnlock(lockCI);

            // Step B2: exact match in bucketCS, else insert at head of bucketCS
            SpSpinLock* lockCS = &g_pool->locks[bCS & 31u];
            SpLock(lockCS);
            Stripe& stCS = g_stripes[bCS & 31u];
            if (!stCS.active || !g_globalOn.load(std::memory_order_acquire)) {
                SpUnlock(lockCS);
                o_LookupCS(outStrPtr, text);
                return;
            }
            EnsureSeededLocked(bCS, stCS);
            if (!stCS.csBuilt) BuildCsMapLocked(bCS & 31u, stCS);
            hit = FindCSLocked(stCS, bCS, hCS_cs, text, len);
            if (doCheck) {
                ++stCS.checks;
                SpEntry* truth = nullptr;
                for (SpEntry* e = g_pool->buckets[bCS]; e; e = e->next) {
                    if (!(e->flags & kWideBit) && std::strcmp(e->text, text) == 0) {
                        truth = e;
                        break;
                    }
                }
                if (truth != hit) {
                    g_mismatches.fetch_add(1, std::memory_order_relaxed);
                    if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                        Log("[BSStringPoolFast] CS(B2) MISMATCH bCS=%u text='%.64s' fast=%p truth=%p; disabling",
                            bCS, text, static_cast<void*>(hit), static_cast<void*>(truth));
                    }
                    SpUnlock(lockCS);
                    o_LookupCS(outStrPtr, text);
                    return;
                }
            }
            SpEntry* entry = hit;
            if (entry) {
                SpIncRef(entry);
                ++stCS.csHits;
            } else {
                if (g_headTracker.NeedsMissWalk(bCS, g_pool->buckets[bCS])) {
                    ++stCS.missWalks;
                    if (SpEntry* dup = VerifyUnsampledMissLocked(
                            g_headTracker,
                            bCS,
                            g_pool->buckets[bCS],
                            [text](const SpEntry* e) { return std::strcmp(e->text, text) == 0; },
                            [&stCS, bCS](SpEntry* e) { IndexEntryLocked(stCS, bCS, e); })) {
                        g_mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                            Log("[BSStringPoolFast] CS(B2) miss-walk found unindexed entry bCS=%u text='%.64s' entry=%p; disabling",
                                bCS, text, static_cast<void*>(dup));
                        }
                        SpIncRef(dup);
                        entry = dup;
                    }
                }
                if (!entry) {
                    ++stCS.csMisses;
                    Hook_InsertAtHead(&entry, text, bCS, len, len + 1u, false);
                }
            }
            SpUnlock(lockCS);
            const char* fastText = entry ? entry->text : nullptr;
            if (doCheck && fastText) {
                const char* tmp = nullptr;
                o_LookupCS(&tmp, text);
                const bool match = (tmp == fastText);
                if (tmp) e_Release(&tmp);
                if (!match) {
                    g_mismatches.fetch_add(1, std::memory_order_relaxed);
                    if (g_globalOn.exchange(false, std::memory_order_acq_rel)) {
                        Log("[BSStringPoolFast] CS(B2-vanilla) MISMATCH bCS=%u text='%.64s' fast=%p vanilla=%p; disabling",
                            bCS, text, static_cast<const void*>(fastText), static_cast<const void*>(tmp));
                    }
                }
            }
            *outStrPtr = fastText;
            if (oldStr) e_Release(&oldStr);
        }
    }  // namespace

    StringPoolMatch FindAndVerifyStringPool(const match::PeImageView& img)
    {
        StringPoolMatch res;
        if (!img.text.data || !img.rdata.data || img.pdata.empty()) {
            res.error = "missing PE sections";
            return res;
        }

        // 1. Anchor on the 512-byte reflected CRC-16 table in .rdata.
        const std::size_t crcOff = match::FindBytes(
            img.rdata.data, img.rdata.size, 0, img.rdata.size,
            reinterpret_cast<const std::uint8_t*>(kCrc16Prefix), sizeof(kCrc16Prefix));
        if (crcOff == match::kNotFound || crcOff + 512 > img.rdata.size) {
            res.error = "BSStringPool CRC16 table not found in .rdata";
            return res;
        }
        const std::uintptr_t crcRva = img.rdata.rva + crcOff;

        // 2. Find .pdata functions referencing CRC16; LookupCS (narrow) is the first 0x380..0x650 func
        // starting with `mov [rsp+8], rcx; push rbp` (48 89 4C 24 08 55).
        const auto refs = match::FindRipRefs(img.text.data, img.text.rva, img.text.size, crcRva);
        std::set<std::uintptr_t> refFuncStarts;
        for (std::uintptr_t r : refs) {
            if (const auto* f = pe::FindRuntimeFunction(img.pdata, r)) {
                refFuncStarts.insert(f->beginRva);
            }
        }

        static constexpr std::uint8_t kLookupCsPro[] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x55 };
        static constexpr std::uint8_t kWideArgStore[] = { 0xC6, 0x44, 0x24, 0x28, 0x01 };
        static constexpr std::uint8_t kGetPoolPro[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x40 };
        static constexpr std::uint8_t kEntryFnPro[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10 };
        static constexpr std::uint8_t kRelFreeArgs[] = { 0x45, 0x33, 0xC0, 0x48, 0x8B, 0xD3, 0x48, 0x8D, 0x0D };

        // Select ONLY the first CRC16-referencing function in [0x380, 0x650] (narrow LookupCS).
        // Never fall through to the second one (wide LookupCSW) if another plugin hooked narrow LookupCS.
        std::uintptr_t lookupCsRva = 0;
        std::size_t lookupCsLen = 0;
        for (std::uintptr_t startRva : refFuncStarts) {
            const auto* rng = pe::FindRuntimeFunction(img.pdata, startRva);
            if (!rng || !match::InRange(startRva, img.text.rva, img.text.size)) continue;
            const std::size_t len = static_cast<std::size_t>(rng->endRva - rng->beginRva);
            if (len < 0x380 || len > 0x650) continue;
            const std::uint8_t* fn = img.text.data + (startRva - img.text.rva);
            if (std::memcmp(fn, kLookupCsPro, sizeof(kLookupCsPro)) != 0) {
                res.error = "narrow BSStringPool::LookupCS prologue already modified or unexpected";
                return res;
            }
            if (match::FindBytes(fn, len, 0, len, kWideArgStore, sizeof(kWideArgStore)) != match::kNotFound) {
                res.error = "first LookupCS candidate passes wide=1";
                return res;
            }
            lookupCsRva = startRva;
            lookupCsLen = len;
            break;
        }
        if (lookupCsRva == 0) {
            res.error = "BSStringPool::LookupCS not found via CRC16 table refs";
            return res;
        }

        // 3. Decode GetPool, InsertAtHead, AllocEntry, and Release directly from LookupCS's call graph.
        const std::uint8_t* csFn = img.text.data + (lookupCsRva - img.text.rva);
        const auto csCalls =
            match::CollectDirectCalls(csFn, lookupCsRva, lookupCsLen, img.text.rva, img.text.size, &img.pdata);

        std::unordered_map<std::uintptr_t, int> callCounts;
        for (const auto& c : csCalls) ++callCounts[c.targetRva];

        std::uintptr_t getPoolRva = 0;
        std::uintptr_t insertAtHeadRva = 0;
        std::uintptr_t allocEntryRva = 0;
        std::uintptr_t releaseRva = 0;
        std::size_t firstInsertIdx = match::kNotFound;
        std::size_t lastInsertIdx = match::kNotFound;

        for (std::size_t i = 0; i < csCalls.size(); ++i) {
            const std::uintptr_t tgt = csCalls[i].targetRva;
            const auto* rng = pe::FindRuntimeFunction(img.pdata, tgt);
            if (!rng || rng->beginRva != tgt || !match::InRange(tgt, img.text.rva, img.text.size)) continue;
            const std::size_t len = static_cast<std::size_t>(rng->endRva - rng->beginRva);
            const std::uint8_t* tfn = img.text.data + (tgt - img.text.rva);

            if (getPoolRva == 0 && callCounts[tgt] >= 3 && len >= 0x90 && len <= 0xF0 &&
                std::memcmp(tfn, kGetPoolPro, sizeof(kGetPoolPro)) == 0) {
                getPoolRva = tgt;
            }
            if (callCounts[tgt] == 2 && len >= 0xA0 && len <= 0xF0 &&
                std::memcmp(tfn, kEntryFnPro, sizeof(kEntryFnPro)) == 0) {
                if (insertAtHeadRva == 0) {
                    insertAtHeadRva = tgt;
                    firstInsertIdx = i;
                }
                if (tgt == insertAtHeadRva) {
                    lastInsertIdx = i;
                }
            }
        }

        if (getPoolRva == 0 || insertAtHeadRva == 0 || firstInsertIdx == match::kNotFound) {
            res.error = "failed to decode GetPool/InsertAtHead from LookupCS";
            return res;
        }

        // AllocEntry is called right before the first InsertAtHead (size 0x80..0xC0, same kEntryFnPro).
        for (std::size_t i = firstInsertIdx; i-- > 0;) {
            const std::uintptr_t tgt = csCalls[i].targetRva;
            if (tgt == getPoolRva || tgt == insertAtHeadRva) continue;
            const auto* rng = pe::FindRuntimeFunction(img.pdata, tgt);
            if (!rng || rng->beginRva != tgt || !match::InRange(tgt, img.text.rva, img.text.size)) continue;
            const std::size_t len = static_cast<std::size_t>(rng->endRva - rng->beginRva);
            const std::uint8_t* tfn = img.text.data + (tgt - img.text.rva);
            if (len >= 0x80 && len <= 0xD0 && std::memcmp(tfn, kEntryFnPro, sizeof(kEntryFnPro)) == 0) {
                allocEntryRva = tgt;
                break;
            }
        }

        // Release is called after the last InsertAtHead and itself calls GetPool + MmInit + MmDealloc.
        std::uintptr_t releaseFreeSiteRva = 0;
        std::uintptr_t mmDeallocRva = 0;
        for (std::size_t i = lastInsertIdx + 1; i < csCalls.size(); ++i) {
            const std::uintptr_t tgt = csCalls[i].targetRva;
            const auto* rng = pe::FindRuntimeFunction(img.pdata, tgt);
            if (!rng || rng->beginRva != tgt || !match::InRange(tgt, img.text.rva, img.text.size)) continue;
            const std::size_t len = static_cast<std::size_t>(rng->endRva - rng->beginRva);
            if (len < 0x100 || len > 0x280) continue;
            const std::uint8_t* rfn = img.text.data + (tgt - img.text.rva);
            const auto rCalls =
                match::CollectDirectCalls(rfn, tgt, len, img.text.rva, img.text.size, &img.pdata);
            bool callsGetPool = false;
            for (const auto& rc : rCalls) {
                if (rc.targetRva == getPoolRva) callsGetPool = true;
            }
            if (!callsGetPool || rCalls.size() < 3) continue;

            // Verify exact MmDealloc call-site instruction sequence:
            //   xor r8d, r8d; mov rdx, rbx; lea rcx, [rip+mmObj]; call MmDealloc
            // preceded by MmInit call using the same mmObj RVA.
            const auto& freeCall = rCalls.back();
            const auto& initCall = rCalls[rCalls.size() - 2];
            if (freeCall.offset < 13 || initCall.offset < 7) continue;
            if (freeCall.targetRva == getPoolRva || freeCall.targetRva == initCall.targetRva) continue;
            if (std::memcmp(rfn + freeCall.offset - 13, kRelFreeArgs, sizeof(kRelFreeArgs)) != 0) continue;
            if (rfn[initCall.offset - 7] != 0x48 || rfn[initCall.offset - 6] != 0x8D ||
                rfn[initCall.offset - 5] != 0x0D) {
                continue;
            }
            const std::uintptr_t freeMmObj = match::DecodeRel32(tgt + freeCall.offset, rfn + freeCall.offset - 4);
            const std::uintptr_t initMmObj = match::DecodeRel32(tgt + initCall.offset, rfn + initCall.offset - 4);
            if (freeMmObj != initMmObj) continue;

            releaseRva = tgt;
            releaseFreeSiteRva = freeCall.siteRva;
            mmDeallocRva = freeCall.targetRva;
            break;
        }

        // LookupCI immediately follows GetPool in .pdata and calls GetPool (2x) + InsertAtHead (1x).
        std::uintptr_t lookupCiRva = 0;
        auto itGp = std::lower_bound(
            img.pdata.begin(), img.pdata.end(), getPoolRva,
            [](const pe::RuntimeFuncRange& r, std::uintptr_t v) { return r.beginRva < v; });
        if (itGp != img.pdata.end() && itGp->beginRva == getPoolRva && (itGp + 1) != img.pdata.end()) {
            const auto& ciRng = *(itGp + 1);
            const std::size_t ciLen = static_cast<std::size_t>(ciRng.endRva - ciRng.beginRva);
            if (ciLen >= 0xE0 && ciLen <= 0x1A0 && match::InRange(ciRng.beginRva, img.text.rva, img.text.size)) {
                const std::uint8_t* cifn = img.text.data + (ciRng.beginRva - img.text.rva);
                const auto ciCalls =
                    match::CollectDirectCalls(cifn, ciRng.beginRva, ciLen, img.text.rva, img.text.size, &img.pdata);
                int gpCnt = 0;
                int insCnt = 0;
                for (const auto& cc : ciCalls) {
                    if (cc.targetRva == getPoolRva) ++gpCnt;
                    if (cc.targetRva == insertAtHeadRva) ++insCnt;
                }
                if (gpCnt == 2 && insCnt == 1) {
                    lookupCiRva = ciRng.beginRva;
                }
            }
        }

        if (allocEntryRva == 0 || releaseRva == 0 || releaseFreeSiteRva == 0 || lookupCiRva == 0) {
            res.error = "failed to resolve complete BSStringPool call graph";
            return res;
        }

        res.found = true;
        res.crc16TableRva = crcRva;
        res.getPoolRva = getPoolRva;
        res.lookupCIRva = lookupCiRva;
        res.lookupCSRva = lookupCsRva;
        res.insertAtHeadRva = insertAtHeadRva;
        res.allocEntryRva = allocEntryRva;
        res.releaseRva = releaseRva;
        res.releaseFreeCallSiteRva = releaseFreeSiteRva;
        res.mmDeallocRva = mmDeallocRva;
        return res;
    }

    void Install(const match::PeImageView& img, const Config& cfg)
    {
        g_cfg = cfg;
        if (g_cfg.compareFirst < 0) g_cfg.compareFirst = 0;
        if (g_cfg.sampleEvery < 0) g_cfg.sampleEvery = 0;
        if (g_cfg.sampleEvery > 0) {
            const auto s = static_cast<std::uint64_t>(g_cfg.sampleEvery);
            g_samplePow2 = (s & (s - 1ull)) == 0ull;
            g_sampleMask = s - 1ull;
        } else {
            g_samplePow2 = false;
            g_sampleMask = 0;
        }

        if (!g_cfg.enabled) {
            Log("[BSStringPoolFast] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        if (!CpuSupportsSse42()) {
            Log("[BSStringPoolFast] [warn] CPU lacks SSE4.2 CRC32 instruction: disabled cleanly");
            return;
        }

        // Verify CRT _stricmp folds ASCII only (invariant for SWAR ASCII CI hashing).
        for (int c = 1; c < 128; ++c) {
            char a[2] = { static_cast<char>(c), 0 };
            char b[2] = { static_cast<char>((c >= 'A' && c <= 'Z') ? (c + 32) : c), 0 };
            if (_stricmp(a, b) != 0) {
                Log("[BSStringPoolFast] [warn] _stricmp ASCII invariant failed at %d: disabled cleanly", c);
                return;
            }
        }

        const StringPoolMatch m = FindAndVerifyStringPool(img);
        if (!m.found) {
            Log("[BSStringPoolFast] [warn] structural verification failed (%s): disabled cleanly", m.error.c_str());
            return;
        }

        const auto base = reinterpret_cast<std::uintptr_t>(img.imageBase);
        e_GetPool = reinterpret_cast<SpGetPoolFn>(base + m.getPoolRva);
        e_Release = reinterpret_cast<SpReleaseFn>(base + m.releaseRva);
        e_MmDealloc = reinterpret_cast<MmDeallocFn>(base + m.mmDeallocRva);
        g_crcTable = reinterpret_cast<const std::uint16_t*>(base + m.crc16TableRva);
        g_pool = e_GetPool();
        if (!g_pool) {
            Log("[BSStringPoolFast] [warn] GetPool returned null: skipped");
            return;
        }

        const bool ok1 = hook::InstallPrologueDetour("BSStringPool::InsertAtHead", base + m.insertAtHeadRva, &Hook_InsertAtHead, o_InsertAtHead);
        const bool ok2 = ok1 && hook::InstallPrologueDetour("BSStringPool::AllocEntry", base + m.allocEntryRva, &Hook_AllocEntry, o_AllocEntry);
        const bool ok3 = ok2 && hook::PatchDirectCallSite("BSStringPool::ReleaseFree", base + m.releaseFreeCallSiteRva, base + m.mmDeallocRva, &Hook_ReleaseFree);
        const bool ok4 = ok3 && hook::InstallPrologueDetour("BSStringPool::LookupCI", base + m.lookupCIRva, &Hook_LookupCI, o_LookupCI);
        const bool ok5 = ok4 && hook::InstallPrologueDetour("BSStringPool::LookupCS", base + m.lookupCSRva, &Hook_LookupCS, o_LookupCS);
        if (!ok5) {
            Log("[BSStringPoolFast] [warn] partial install (%d,%d,%d,%d,%d): leaving OFF", ok1, ok2, ok3, ok4, ok5);
            return;
        }

        for (int s = 0; s < 32; ++s) {
            SpLock(&g_pool->locks[s]);
            g_stripes[s].active = true;
            SpUnlock(&g_pool->locks[s]);
        }
        g_globalOn.store(true, std::memory_order_release);
        g_installed.store(true, std::memory_order_release);

        Log("[BSStringPoolFast] installed: CI +0x%llX, CS +0x%llX, Insert +0x%llX, Alloc +0x%llX, Release +0x%llX (freeSite +0x%llX), CRC16 +0x%llX",
            static_cast<unsigned long long>(m.lookupCIRva),
            static_cast<unsigned long long>(m.lookupCSRva),
            static_cast<unsigned long long>(m.insertAtHeadRva),
            static_cast<unsigned long long>(m.allocEntryRva),
            static_cast<unsigned long long>(m.releaseRva),
            static_cast<unsigned long long>(m.releaseFreeCallSiteRva),
            static_cast<unsigned long long>(m.crc16TableRva));
    }

    namespace
    {
        DWORD WINAPI BgCsWorkerProc(LPVOID)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (;;) {
                const std::uint32_t s = g_bgNextStripe.fetch_add(1, std::memory_order_relaxed);
                if (s >= 32u || !g_globalOn.load(std::memory_order_acquire)) break;
                SpSpinLock* lk = &g_pool->locks[s];
                SpLock(lk);
                if (g_stripes[s].active && !g_stripes[s].csBuilt) {
                    BuildCsMapLocked(s, g_stripes[s]);
                }
                SpUnlock(lk);
            }
            return 0;
        }
    }  // namespace

    void OnInputLoaded()
    {
        if (!g_installed.load(std::memory_order_acquire) || !g_pool) return;
        g_allowCsBuild.store(true, std::memory_order_release);
        if (!g_cfg.backgroundCsSeed || !g_globalOn.load(std::memory_order_acquire)) return;
        if (g_bgCsStarted.exchange(true, std::memory_order_acq_rel)) return;

        g_bgNextStripe.store(0, std::memory_order_release);
        for (int i = 0; i < 4; ++i) {
            g_bgCsWorkers[i] = CreateThread(nullptr, 0, BgCsWorkerProc, nullptr, 0, nullptr);
        }
    }

    namespace
    {
        void LogInternal(const char* when, bool freeTables)
        {
            if (!g_installed.load(std::memory_order_acquire) || !g_pool) return;
            if (freeTables) {
                g_globalOn.store(false, std::memory_order_release);
                HANDLE active[4]{};
                DWORD count = 0;
                for (int i = 0; i < 4; ++i) {
                    if (g_bgCsWorkers[i]) {
                        active[count++] = g_bgCsWorkers[i];
                        g_bgCsWorkers[i] = nullptr;
                    }
                }
                if (count > 0) {
                    WaitForMultipleObjects(count, active, TRUE, INFINITE);
                    for (DWORD i = 0; i < count; ++i) CloseHandle(active[i]);
                }
            }

            std::uint64_t ciCalls = 0, ciHits = 0, ciMisses = 0, ciFb = 0;
            std::uint64_t csCalls = 0, csHits = 0, csMisses = 0, csFb = 0;
            std::uint64_t seededB = 0, seededE = 0, rels = 0, checks = 0, missWalks = 0;
            std::size_t ciUsed = 0, csUsed = 0, totalBytes = 0;

            for (int s = 0; s < 32; ++s) {
                SpLock(&g_pool->locks[s]);
                Stripe& st = g_stripes[s];
                ciCalls += st.ciCalls;
                ciHits += st.ciHits;
                ciMisses += st.ciMisses;
                ciFb += st.ciFb;
                csCalls += st.csCalls;
                csHits += st.csHits;
                csMisses += st.csMisses;
                csFb += st.csFb;
                seededB += st.seededBuckets;
                seededE += st.seededEntries;
                rels += st.releases;
                checks += st.checks;
                missWalks += st.missWalks;
                ciUsed += st.ciMap.used;
                csUsed += st.csMap.used;
                totalBytes += (st.ciMap.slots.size() + st.csMap.slots.size()) * sizeof(SpSlot);
                if (freeTables) {
                    st.active = false;
                    st.csBuilt = false;
                    st.ciMap.Clear();
                    st.csMap.Clear();
                    g_headTracker.ClearStripe(static_cast<std::uint32_t>(s));
                }
                SpUnlock(&g_pool->locks[s]);
            }

            Log("[BSStringPoolFast] SUMMARY at %s: %s, CI %llu (hits %llu, misses %llu, fb %llu), "
                "CS %llu (hits %llu, misses %llu, fb %llu), seeded %llu buckets (%llu entries), releases %llu, "
                "missWalks %llu, indexed %zu/%zu (%.1f MiB), checks %llu, MISMATCHES %llu%s",
                when,
                (!freeTables && g_globalOn.load(std::memory_order_acquire)) ? "on" : "OFF",
                static_cast<unsigned long long>(ciCalls), static_cast<unsigned long long>(ciHits),
                static_cast<unsigned long long>(ciMisses), static_cast<unsigned long long>(ciFb),
                static_cast<unsigned long long>(csCalls), static_cast<unsigned long long>(csHits),
                static_cast<unsigned long long>(csMisses), static_cast<unsigned long long>(csFb),
                static_cast<unsigned long long>(seededB), static_cast<unsigned long long>(seededE),
                static_cast<unsigned long long>(rels),
                static_cast<unsigned long long>(missWalks),
                ciUsed, csUsed, static_cast<double>(totalBytes) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(checks),
                static_cast<unsigned long long>(g_mismatches.load(std::memory_order_relaxed)),
                freeTables ? "; freed" : "");
        }
    }  // namespace

    void LogSummary(const char* when)
    {
        LogInternal(when, false);
    }

    void Teardown(const char* when)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        if (g_tornDown.exchange(true, std::memory_order_acq_rel)) return;
        LogInternal(when, true);
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::strpool
