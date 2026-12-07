#pragma once

#include "../common/matcher_utils.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace plo::strpool
{
    struct Config
    {
        bool enabled = true;
        int compareFirst = 64;
        int sampleEvery = 4096;
        bool backgroundCsSeed = true;
    };

    inline constexpr std::uint32_t kBuckets = 0x10000u;
    inline constexpr std::uint32_t kStripes = 32u;
    inline constexpr std::uint32_t kBucketsPerStripe = kBuckets / kStripes;
    inline constexpr std::uint32_t kWideBit = 1u << 15;

    struct SpEntry
    {
        SpEntry* next = nullptr;
        volatile std::uint32_t flags = 0;  // bits 0..14 refcount, bit 15 wide, bits 16..31 bucket
        std::uint32_t pad0C = 0;
        std::uint32_t length = 0;
        std::uint32_t pad14 = 0;
        char text[1]{};
    };
    static_assert(offsetof(SpEntry, text) == 0x18);

    struct SpSpinLock
    {
        volatile std::uint32_t owner = 0;
        volatile long count = 0;
    };

    struct SpPool
    {
        SpEntry* buckets[kBuckets]{};
        SpSpinLock locks[32]{};
    };

    struct SpSlot
    {
        std::uint64_t hash = 0;
        SpEntry* entry = nullptr;
    };

    // Open-addressed table with backward-shift deletion (zero tombstones), exposed for CTest.
    struct SpEntryMap
    {
        std::vector<SpSlot> slots;
        std::size_t used = 0;

        void Clear()
        {
            slots.clear();
            slots.shrink_to_fit();
            used = 0;
        }

        void ReserveInitial(std::size_t cap)
        {
            if (slots.size() >= cap) return;
            std::vector<SpSlot> old(cap, SpSlot{ 0, nullptr });
            old.swap(slots);
            const std::size_t mask = slots.size() - 1u;
            used = 0;
            for (const auto& s : old) {
                if (!s.entry) continue;
                std::size_t i = static_cast<std::size_t>(s.hash) & mask;
                while (slots[i].entry) i = (i + 1u) & mask;
                slots[i] = s;
                ++used;
            }
        }

        void Grow(std::size_t initCap = 131072u)
        {
            const std::size_t newCap = slots.empty() ? initCap : (slots.size() * 2u);
            ReserveInitial(newCap);
        }

        void Insert(std::uint64_t h, SpEntry* e, std::size_t initCap = 131072u)
        {
            if ((used + 1u) * 10u >= slots.size() * 6u) Grow(initCap);
            const std::size_t mask = slots.size() - 1u;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (slots[i].entry) {
                if (slots[i].entry == e) return;
                i = (i + 1u) & mask;
            }
            slots[i] = SpSlot{ h, e };
            ++used;
        }

        void Remove(std::uint64_t h, SpEntry* e)
        {
            if (slots.empty()) return;
            const std::size_t mask = slots.size() - 1u;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (true) {
                if (!slots[i].entry) return;
                if (slots[i].entry == e) break;
                i = (i + 1u) & mask;
            }
            --used;
            std::size_t hole = i;
            std::size_t j = (hole + 1u) & mask;
            while (slots[j].entry) {
                const std::size_t home = static_cast<std::size_t>(slots[j].hash) & mask;
                if (((hole - home) & mask) < ((j - home) & mask)) {
                    slots[hole] = slots[j];
                    hole = j;
                }
                j = (j + 1u) & mask;
            }
            slots[hole] = SpSlot{ 0, nullptr };
        }
    };

    // SWAR ASCII helpers exposed for CTest parity tests.
    inline std::uint64_t SwarLower8(std::uint64_t w) noexcept
    {
        const std::uint64_t a = w & 0x7F7F7F7F7F7F7F7FULL;
        const std::uint64_t lo = a + 0x3F3F3F3F3F3F3F3FULL;
        const std::uint64_t hi = a + 0x2525252525252525ULL;
        const std::uint64_t mask = (lo & ~hi & ~w) & 0x8080808080808080ULL;
        return w | (mask >> 2);
    }

    inline bool EqCI(const char* a, const char* b, std::uint32_t len) noexcept
    {
        std::uint32_t i = 0;
        for (; i + 8u <= len; i += 8u) {
            std::uint64_t wa = 0, wb = 0;
            std::memcpy(&wa, a + i, 8);
            std::memcpy(&wb, b + i, 8);
            if (wa != wb && SwarLower8(wa) != SwarLower8(wb)) return false;
        }
        for (; i < len; ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca != cb) {
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + 32u);
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + 32u);
                if (ca != cb) return false;
            }
        }
        return a[len] == '\0' && b[len] == '\0';
    }

    // Stripe-partitioned expected bucket-head tracker (64-byte aligned per stripe to avoid false sharing).
    // Because BSStringPool only inserts new entries at the bucket head, comparing the live bucket head
    // against expectedHead in O(1) skips full linear duplicate-guard walks on unsampled misses while
    // deterministically catching any external/unhooked head insert.
    struct BucketHeadTracker
    {
        struct alignas(64) StripeHeads
        {
            SpEntry* heads[kBucketsPerStripe]{};
        };

        StripeHeads stripes[kStripes]{};

        static constexpr std::uint32_t StripeOf(std::uint32_t bucket) noexcept { return bucket & 31u; }
        static constexpr std::uint32_t LocalOf(std::uint32_t bucket) noexcept { return bucket >> 5; }

        void ClearStripe(std::uint32_t stripe) noexcept
        {
            std::memset(stripes[stripe].heads, 0, sizeof(stripes[stripe].heads));
        }

        void ClearAll() noexcept
        {
            for (std::uint32_t s = 0; s < kStripes; ++s) ClearStripe(s);
        }

        SpEntry* Expected(std::uint32_t bucket) const noexcept
        {
            return stripes[StripeOf(bucket)].heads[LocalOf(bucket)];
        }

        void OnSeeded(std::uint32_t bucket, SpEntry* currentHead) noexcept
        {
            stripes[StripeOf(bucket)].heads[LocalOf(bucket)] = currentHead;
        }

        void OnInsert(std::uint32_t bucket, SpEntry* currentHead) noexcept
        {
            stripes[StripeOf(bucket)].heads[LocalOf(bucket)] = currentHead;
        }

        void OnRelease(std::uint32_t bucket, const SpEntry* freedEntry, SpEntry* currentHead) noexcept
        {
            // Advance expectedHead only when freedEntry was the expected head AND the live bucket
            // head is now freedEntry->next. If an unhooked head insert pushed freedEntry into an
            // interior slot before it was freed, currentHead != freedEntry->next, so keeping slot
            // unadvanced preserves deterministic detection of the unhooked head on the next miss.
            SpEntry*& slot = stripes[StripeOf(bucket)].heads[LocalOf(bucket)];
            if (slot == freedEntry && freedEntry && currentHead == freedEntry->next) {
                slot = currentHead;
            }
        }

        bool NeedsMissWalk(std::uint32_t bucket, const SpEntry* currentHead) const noexcept
        {
            return Expected(bucket) != currentHead;
        }

        void OnResynced(std::uint32_t bucket, SpEntry* currentHead) noexcept
        {
            stripes[StripeOf(bucket)].heads[LocalOf(bucket)] = currentHead;
        }
    };

    // O(1) unsampled miss guard: returns nullptr immediately when currentHead == expectedHead[bucket].
    // Otherwise walks the bucket chain to catch any unhooked matching entry (preventing duplicates),
    // indexes any unindexed narrow prefix entries ahead of the previous expectedHead, and resyncs.
    template <class MatchFn, class IndexFn>
    inline SpEntry* VerifyUnsampledMissLocked(
        BucketHeadTracker& tracker,
        std::uint32_t bucket,
        SpEntry* currentHead,
        MatchFn&& isMatch,
        IndexFn&& indexEntry,
        std::uint64_t* walkSteps = nullptr)
    {
        if (!tracker.NeedsMissWalk(bucket, currentHead)) {
            return nullptr;
        }
        SpEntry* const oldHead = tracker.Expected(bucket);
        bool reachedOldHead = false;
        for (SpEntry* e = currentHead; e; e = e->next) {
            if (e == oldHead) reachedOldHead = true;
            if (walkSteps) ++(*walkSteps);
            if (!(e->flags & kWideBit)) {
                if (isMatch(e)) {
                    return e;
                }
                if (!reachedOldHead) {
                    indexEntry(e);
                }
            }
        }
        tracker.OnResynced(bucket, currentHead);
        return nullptr;
    }

    struct StringPoolMatch
    {
        bool found = false;
        std::uintptr_t crc16TableRva = 0;
        std::uintptr_t getPoolRva = 0;
        std::uintptr_t lookupCIRva = 0;
        std::uintptr_t lookupCSRva = 0;
        std::uintptr_t insertAtHeadRva = 0;
        std::uintptr_t allocEntryRva = 0;
        std::uintptr_t releaseRva = 0;
        std::uintptr_t releaseFreeCallSiteRva = 0;
        std::uintptr_t mmDeallocRva = 0;
        std::string error;
    };

    StringPoolMatch FindAndVerifyStringPool(const match::PeImageView& img);

    void Install(const match::PeImageView& img, const Config& cfg);
    void OnInputLoaded();
    void LogSummary(const char* when);
    void Teardown(const char* when);
    bool IsInstalled() noexcept;
}  // namespace plo::strpool
