#include "active_effect_compare/active_effect_compare.h"
#include "all_forms_presize/all_forms_presize.h"
#include "form_array_batch/form_array_batch.h"
#include "inlined_mod_lookup/inlined_mod_lookup.h"
#include "io_manager_fast/io_manager_fast.h"
#include "region_list_fast/region_list_fast.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    int g_failures = 0;

    void Check(bool cond, const char* expr, int line)
    {
        if (!cond) {
            std::cerr << "FAIL line " << line << ": " << expr << "\n";
            ++g_failures;
        }
    }
#define EXPECT(x) Check((x), #x, __LINE__)

    // =========================================================================
    // 1. ActiveEffectCompareFast tests
    // =========================================================================
    struct FakeNameObj
    {
        const char* text = "";
    };

    struct FakeEffectSetting
    {
        FakeNameObj nameObj{};
    };

    struct FakeActiveEffect
    {
        std::uint8_t pad[0x48]{};
        FakeEffectSetting* effect = nullptr;
        double dur = 10.0;
        double mag = 5.0;
    };

    bool g_aeForceMismatch = false;

    const void* FakeEffGetNameObj(const void* eff)
    {
        return &static_cast<const FakeEffectSetting*>(eff)->nameObj;
    }

    const char* FakeNameObjGetCStr(const void* obj)
    {
        return static_cast<const FakeNameObj*>(obj)->text;
    }

    int FakeVanillaCompare(const void* a, const void* b)
    {
        const auto* aeA = static_cast<const FakeActiveEffect*>(a);
        const auto* aeB = static_cast<const FakeActiveEffect*>(b);
        char bufA[256]{};
        char bufB[256]{};
        std::snprintf(bufA, sizeof(bufA), "%c%.30s%.1f%.1f", 'A', aeA->effect->nameObj.text, aeA->dur, aeA->mag);
        std::snprintf(bufB, sizeof(bufB), "%c%.30s%.1f%.1f", 'A', aeB->effect->nameObj.text, aeB->dur, aeB->mag);
        const int r = _stricmp(bufA, bufB);
        if (g_aeForceMismatch) return (r < 0) ? 1 : -1;
        return r;
    }

    void TestActiveEffectCompareCore()
    {
        // Pure prefix helper checks
        int sign = 0;
        EXPECT(plo::aecmp::FastCompareAsciiPrefix30("Fire Cloak", "frost cloak", sign) && sign < 0);
        EXPECT(plo::aecmp::FastCompareAsciiPrefix30("Waterbreathing", "Absorb Health", sign) && sign > 0);
        // Case-insensitive match up to diff
        EXPECT(plo::aecmp::FastCompareAsciiPrefix30("Fortify HEALTH", "fortify magicka", sign) && sign < 0);
        // Prefix/NUL must fall back (because float suffix follows immediately after NUL!)
        EXPECT(!plo::aecmp::FastCompareAsciiPrefix30("Fire", "Fireball", sign));
        EXPECT(!plo::aecmp::FastCompareAsciiPrefix30("", "Fire", sign));
        // Equal 30-char prefix must fall back (float suffix breaks tie)
        EXPECT(!plo::aecmp::FastCompareAsciiPrefix30(
            "123456789012345678901234567890AAA",
            "123456789012345678901234567890ZZZ", sign));
        // Diff at byte 29 (index 29) still fast-paths!
        EXPECT(plo::aecmp::FastCompareAsciiPrefix30(
            "12345678901234567890123456789A",
            "12345678901234567890123456789B", sign) && sign < 0);
        // Non-ASCII falls back
        EXPECT(!plo::aecmp::FastCompareAsciiPrefix30("\xC3\xA9" "clair", "frost", sign));

        // Core parity & auto-disable on mismatch
        g_aeForceMismatch = false;
        plo::aecmp::ActiveEffectCompareCore core;
        plo::aecmp::ActiveEffectCompareCore::Bindings b{};
        b.origCompare = &FakeVanillaCompare;
        b.effGetNameObj = &FakeEffGetNameObj;
        b.nameObjGetCStr = &FakeNameObjGetCStr;
        b.effectFieldOffset = offsetof(FakeActiveEffect, effect);
        plo::aecmp::Config cfg{};
        cfg.compareFirst = 4;
        cfg.sampleEvery = 10;
        core.Configure(b, cfg);
        core.SetActive(true);

        FakeEffectSetting e1{ { "Fire Damage" } };
        FakeEffectSetting e2{ { "Shock Damage" } };
        FakeEffectSetting e3{ { "Fire" } };
        FakeActiveEffect a1{}; a1.effect = &e1; a1.dur = 60.0;
        FakeActiveEffect a2{}; a2.effect = &e2; a2.dur = 10.0;
        FakeActiveEffect a3{}; a3.effect = &e3; a3.dur = 5.0;

        EXPECT(core.Compare(&a1, &a2) < 0);  // fast + checked
        EXPECT(core.Compare(&a2, &a1) > 0);  // fast + checked
        EXPECT(core.Compare(&a3, &a1) != 0); // prefix -> fallback
        auto st = core.GetStats();
        EXPECT(st.calls == 3 && st.fast == 2 && st.fallback == 1 && st.checks == 2 && st.mismatches == 0);
        EXPECT(core.IsActive());

        // Forced mismatch must return truth and auto-disable
        g_aeForceMismatch = true;
        const int r = core.Compare(&a1, &a2);
        EXPECT(r > 0);  // forced inverted truth
        EXPECT(!core.IsActive());
        st = core.GetStats();
        EXPECT(st.mismatches == 1);
        g_aeForceMismatch = false;
    }

    // =========================================================================
    // 2. IOManagerFastMap tests
    // =========================================================================
    struct FakeIoMapObj
    {
        std::uint8_t pad00[0x10]{};
        std::uint32_t numBuckets = 24;
        std::uint8_t pad14[0x1C]{};
        volatile LONG count = 0;
    };
    static_assert(offsetof(FakeIoMapObj, numBuckets) == 0x10);
    static_assert(offsetof(FakeIoMapObj, count) == 0x30);

    struct FakeIoTask
    {
        int id = 0;
        int refCount = 1;
        bool destroyed = false;
    };

    void FakeIncRef(void* p)
    {
        if (p) ++static_cast<FakeIoTask*>(p)->refCount;
    }

    void FakeDecRef(void* p)
    {
        if (!p) return;
        auto* t = static_cast<FakeIoTask*>(p);
        --t->refCount;
        if (t->refCount == 0) t->destroyed = true;
    }

    bool g_ioOrigClearCalled = false;
    void FakeOrigClear(void*, bool) { g_ioOrigClearCalled = true; }
    bool FakeOrigFind(void*, std::int64_t, void**) { return false; }
    bool FakeOrigInsBkt(void*, std::uint32_t, std::int64_t, void**, bool) { return false; }
    bool FakeOrigIns(void*, std::int64_t, void**, bool) { return false; }
    bool FakeOrigRemKey(void*, std::int64_t) { return false; }
    bool FakeOrigRemVal(void*, std::uint32_t, void**) { return false; }
    bool FakeOrigGetNext(void*, plo::iomgr::IoIter*, std::int64_t*, void**, bool) { return false; }

    void TestIoManagerMapCore()
    {
        // Verify exact HashBucket formula: (key >> 56 & 0xFF) + 4 * (key >> 16 & 0xFF)
        const std::int64_t kBkt0 = (0LL << 56) | (0LL << 16) | 0x1234LL;
        const std::int64_t kBkt5 = (1LL << 56) | (1LL << 16) | 0x0001LL;  // 1 + 4*1 = 5
        const std::int64_t kBkt5b = (1LL << 56) | (1LL << 16) | 0x0009LL; // same bucket 5
        const std::int64_t kBkt19 = (3LL << 56) | (4LL << 16) | 0x0007LL; // 3 + 4*4 = 19
        EXPECT(plo::iomgr::HashBucket(kBkt0) == 0u);
        EXPECT(plo::iomgr::HashBucket(kBkt5) == 5u);
        EXPECT(plo::iomgr::HashBucket(kBkt19) == 19u);

        FakeIoMapObj mgr{};
        void* singletonSlot = &mgr;
        plo::iomgr::IoManagerMapCore core;
        plo::iomgr::IoManagerMapCore::Bindings b{};
        b.origFind = &FakeOrigFind;
        b.origInsBkt = &FakeOrigInsBkt;
        b.origIns = &FakeOrigIns;
        b.origRemKey = &FakeOrigRemKey;
        b.origRemVal = &FakeOrigRemVal;
        b.origClear = &FakeOrigClear;
        b.origGetNext = &FakeOrigGetNext;
        b.incRef = &FakeIncRef;
        b.decRef = &FakeDecRef;
        b.singletonPtrSlot = &singletonSlot;
        plo::iomgr::Config cfg{};
        cfg.sampleEvery = 1;
        core.Configure(b, cfg);
        core.SetActive(true);

        FakeIoTask t1{ 1, 1, false };
        FakeIoTask t2{ 2, 1, false };
        FakeIoTask t3{ 3, 1, false };
        FakeIoTask t4{ 4, 1, false };

        void* v1 = &t1;
        void* v2 = &t2;
        void* v3 = &t3;
        void* v4 = &t4;

        // Insert into 3 buckets
        EXPECT(core.Insert(&mgr, kBkt0, &v1, false));
        EXPECT(core.Insert(&mgr, kBkt5, &v2, false));
        EXPECT(core.Insert(&mgr, kBkt5b, &v3, false));
        EXPECT(core.Insert(&mgr, kBkt19, &v4, false));
        EXPECT(mgr.count == 4);
        EXPECT(t1.refCount == 2 && t2.refCount == 2 && t3.refCount == 2 && t4.refCount == 2);

        // Duplicate insert with replace=false must fail without changing refcounts
        EXPECT(!core.Insert(&mgr, kBkt0, &v2, false));
        EXPECT(mgr.count == 4);
        EXPECT(t1.refCount == 2 && t2.refCount == 2);

        // Duplicate insert with replace=true must swap and decrement old refcount
        FakeIoTask t1New{ 10, 1, false };
        void* v1New = &t1New;
        EXPECT(core.Insert(&mgr, kBkt0, &v1New, true));
        EXPECT(mgr.count == 4);
        EXPECT(t1.refCount == 1);
        EXPECT(t1New.refCount == 2);

        // Find must increment refcount and decrement any prior outTask
        void* out = &t2;  // simulate caller holding a ref to t2
        FakeIncRef(&t2);  // refCount = 3
        EXPECT(core.Find(&mgr, kBkt0, &out));
        EXPECT(out == &t1New);
        EXPECT(t2.refCount == 2);
        EXPECT(t1New.refCount == 3);
        FakeDecRef(out);  // caller releases -> refCount = 2

        // Iterate across all buckets with advanceBucket=true (must visit all 4 keys in ascending bucket/key order)
        plo::iomgr::IoIter it{};
        std::vector<std::int64_t> seenKeys;
        std::int64_t ok = 0;
        void* ov = nullptr;
        while (core.GetNext(&mgr, &it, &ok, &ov, true)) {
            seenKeys.push_back(ok);
        }
        if (ov) FakeDecRef(ov);
        EXPECT(seenKeys.size() == 4);
        EXPECT(seenKeys[0] == kBkt0 && seenKeys[1] == kBkt5 && seenKeys[2] == kBkt5b && seenKeys[3] == kBkt19);
        EXPECT((it.flags & 2u) != 0u);  // exhausted flag set

        // Iterate single bucket 5 with advanceBucket=false (must return 2 items then stop at bucket 6)
        plo::iomgr::IoIter itSingle{};
        itSingle.bucket = 5;
        std::vector<std::int64_t> bkt5Keys;
        ov = nullptr;
        while (core.GetNext(&mgr, &itSingle, &ok, &ov, false)) {
            bkt5Keys.push_back(ok);
        }
        if (ov) FakeDecRef(ov);
        EXPECT(bkt5Keys.size() == 2 && bkt5Keys[0] == kBkt5 && bkt5Keys[1] == kBkt5b);
        EXPECT(itSingle.bucket == 6u);

        // RemoveByKey and RemoveByValueInBucket (vt[6] owns & destroys its by-value NiPointer<IOTask> arg!)
        EXPECT(core.RemoveByKey(&mgr, kBkt5));
        EXPECT(t2.refCount == 1 && mgr.count == 3);

        // Simulate caller passing a by-value NiPointer copy on HIT: caller incRefs before call,
        // callee decrements BOTH the erased map entry AND the by-value parameter!
        FakeIncRef(&t3);  // caller copy (+1 -> refCount=3)
        EXPECT(core.RemoveByValueInBucket(&mgr, 5u, &v3));
        EXPECT(t3.refCount == 1 && mgr.count == 2);

        // Simulate caller passing a by-value NiPointer copy on MISS: callee must still release the parameter!
        FakeIncRef(&t3);  // caller copy (+1 -> refCount=2)
        EXPECT(!core.RemoveByValueInBucket(&mgr, 5u, &v3));
        EXPECT(t3.refCount == 1 && mgr.count == 2);

        // Clear must release remaining tasks and zero mgr.count
        g_ioOrigClearCalled = false;
        core.Clear(&mgr, true);
        EXPECT(g_ioOrigClearCalled);
        EXPECT(mgr.count == 0);
        EXPECT(t1New.refCount == 1 && t4.refCount == 1);
        const auto st = core.GetStats();
        EXPECT(st.liveCount == 0 && st.mismatches == 0 && st.checks > 0);
    }

    // =========================================================================
    // 3. InlinedModLookupFast tests
    // =========================================================================
    struct FakeTesFile
    {
        std::uint8_t pad[0x58]{};
        char name[64]{};
    };

    void TestInlinedModLookupCore()
    {
        FakeTesFile f1{}, f2{}, f3{};
        std::strcpy(f1.name, "Skyrim.esm");
        std::strcpy(f2.name, "Update.esm");
        std::strcpy(f3.name, "MyMod.esp");

        plo::inlinedmod::SimpleListNode n3{ &f3, nullptr };
        plo::inlinedmod::SimpleListNode n2{ &f2, nullptr };
        plo::inlinedmod::SimpleListNode n1{ &f1, &n2 };

        plo::inlinedmod::InlinedModLookupCore core;
        plo::inlinedmod::InlinedModLookupCore::Bindings b{};
        b.fileNameOffset = 0x58;
        plo::inlinedmod::Config cfg{};
        cfg.compareFirst = 10;
        cfg.sampleEvery = 2;
        core.Configure(b, cfg);
        core.SetActive(true);

        EXPECT(core.Lookup(&n1, "SKYRIM.ESM") == &f1);
        EXPECT(core.Lookup(&n1, "update.esm") == &f2);
        EXPECT(core.Lookup(&n1, "mymod.esp") == nullptr);

        // Append n3 to tail -> incremental sync must see it without full rebuild!
        n2.next = &n3;
        EXPECT(core.Lookup(&n1, "MYMOD.ESP") == &f3);
        auto st = core.GetStats();
        EXPECT(st.rebuilds == 1 && st.hits == 3 && st.misses == 1 && st.mismatches == 0);

        // Remove tail n3 (prevTail->next becomes nullptr) -> must rebuild without dereferencing n3!
        n2.next = nullptr;
        EXPECT(core.Lookup(&n1, "MYMOD.ESP") == nullptr);
        st = core.GetStats();
        EXPECT(st.rebuilds == 2 && st.mismatches == 0);

        // Non-ASCII query falls back cleanly to linear _stricmp
        EXPECT(core.Lookup(&n1, "\xC4" "mod.esp") == nullptr);

        core.Teardown();
        EXPECT(!core.IsActive());
        // Still works via linear fallback after teardown
        EXPECT(core.Lookup(&n1, "update.esm") == &f2);
    }

    // =========================================================================
    // 4. RegionListFastLookup tests
    // =========================================================================
    struct FakeRegion
    {
        std::uint8_t pad[0x14]{};
        std::uint32_t formID = 0;
    };

    struct FakeRegionList
    {
        std::uint64_t vtable = 0;
        plo::regionlist::SimpleListNode head{};
    };

    void* FakeVanillaRegionLookup(void* rl, std::uint32_t fid)
    {
        if (!rl) return nullptr;
        auto* head = &static_cast<FakeRegionList*>(rl)->head;
        for (auto* n = head; n; n = n->next) {
            if (n->item && static_cast<FakeRegion*>(n->item)->formID == fid) {
                return n->item;
            }
        }
        return nullptr;
    }

    void TestRegionListCacheCore()
    {
        FakeRegion r1{}, r2{}, r3{};
        r1.formID = 0x00012345u;
        r2.formID = 0x0006789Au;
        r3.formID = 0x000BCDEFu;

        plo::regionlist::SimpleListNode n3{ &r3, nullptr };
        plo::regionlist::SimpleListNode n2{ &r2, nullptr };
        FakeRegionList list{};
        list.head = { &r1, &n2 };

        plo::regionlist::RegionListCacheCore core;
        plo::regionlist::RegionListCacheCore::Bindings b{};
        b.origLookup = &FakeVanillaRegionLookup;
        plo::regionlist::Config cfg{};
        cfg.compareFirst = 8;
        cfg.sampleEvery = 4;
        core.Configure(b, cfg);
        core.SetActive(true);

        EXPECT(core.LookupById(&list, 0x00012345u) == &r1);
        EXPECT(core.LookupById(&list, 0x0006789Au) == &r2);
        EXPECT(core.LookupById(&list, 0x000BCDEFu) == nullptr);
        EXPECT(core.GetStats().rebuilds == 1);

        // Append tail node -> tail mutation check triggers rebuild!
        n2.next = &n3;
        EXPECT(core.LookupById(&list, 0x000BCDEFu) == &r3);
        EXPECT(core.GetStats().rebuilds == 2);
        EXPECT(core.GetStats().mismatches == 0);

        // Remove tail node -> prevTail->next != m_tail triggers rebuild without touching removed tail!
        n2.next = nullptr;
        EXPECT(core.LookupById(&list, 0x000BCDEFu) == nullptr);
        EXPECT(core.GetStats().rebuilds == 3);
        EXPECT(core.GetStats().mismatches == 0);

        core.Teardown();
        EXPECT(!core.IsActive());
        EXPECT(core.LookupById(&list, 0x0006789Au) == &r2);
    }

    // =========================================================================
    // 5. FormArray718BatchReverse tests
    // =========================================================================
    void TestFormArrayBatchReverse()
    {
        // Compare multi-plugin batched append+reverse+rotate against exact vanilla index-0 front inserts!
        std::vector<void*> vanilla;
        std::vector<void*> batched;

        const std::vector<std::vector<int>> plugins = {
            {},                        // 0 items
            { 10 },                    // 1 item
            { 20, 21, 22, 23 },        // 4 items on non-empty array
            { 30, 31 },                // 2 items
            { 40 },                    // 1 item
            { 50, 51, 52, 53, 54, 55 } // 6 items
        };

        for (const auto& plug : plugins) {
            const auto preCount = static_cast<std::uint32_t>(batched.size());
            for (int v : plug) {
                auto* ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(v));
                vanilla.insert(vanilla.begin(), ptr);
                batched.push_back(ptr);
            }
            const auto newCount = static_cast<std::uint32_t>(batched.size());
            if (!batched.empty()) {
                plo::formbatch::BatchReverseAndRotate(batched.data(), preCount, newCount);
            }
            EXPECT(batched == vanilla);
        }
        // Exception unwind during ConstructObjectList must still clear *appendFlag, repair order, and clear m_inCall
        {
            struct FakeDH
            {
                std::uint8_t pad[0x718]{};
                plo::formbatch::BstPtrArray arr{};
            } dh{};
            std::vector<void*> storage = {
                reinterpret_cast<void*>(0x10),
                reinterpret_cast<void*>(0x20),
                reinterpret_cast<void*>(0x30),
                reinterpret_cast<void*>(0x40),
            };
            dh.arr.data = storage.data();
            dh.arr.cap = 4;
            dh.arr.size = 2;  // preCount = 2: [0x10, 0x20]
            std::uint8_t flag = 0;

            plo::formbatch::FormArrayBatchCore core;
            plo::formbatch::FormArrayBatchCore::Bindings b{};
            b.appendFlag = &flag;
            b.origConstructObjList = [](void* rawDh, void*, std::uint8_t) -> std::uintptr_t {
                auto* d = static_cast<FakeDH*>(rawDh);
                d->arr.size = 4;  // appended [0x30, 0x40], then throws!
                throw 42;
            };
            core.Configure(b, {});
            core.SetActive(true);
            bool caught = false;
            try {
                core.ConstructObjectList(&dh, nullptr, 0);
            } catch (int) {
                caught = true;
            }
            EXPECT(caught);
            EXPECT(flag == 0);
            // Expected vanilla index-0 insert order: 0x40, 0x30, 0x10, 0x20
            EXPECT(storage[0] == reinterpret_cast<void*>(0x40));
            EXPECT(storage[1] == reinterpret_cast<void*>(0x30));
            EXPECT(storage[2] == reinterpret_cast<void*>(0x10));
            EXPECT(storage[3] == reinterpret_cast<void*>(0x20));
        }
    }

    // =========================================================================
    // 6. AllFormsTablePresize tests
    // =========================================================================
    struct FakeAllFormsHashMap
    {
        std::uint32_t pad00 = 0;
        std::uint32_t capacity = 262144u;  // +0x04
    };

    void FakeGrow(void* hm)
    {
        auto* m = static_cast<FakeAllFormsHashMap*>(hm);
        m->capacity = (m->capacity == 0u) ? 8u : (m->capacity * 2u);
    }

    void TestAllFormsTablePresize()
    {
        // CountPlugins (normal + null-item self-cycle termination)
        plo::allforms::SimpleListNode nodes[5]{};
        for (int i = 0; i < 5; ++i) {
            nodes[i].item = reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1));
            nodes[i].next = (i + 1 < 5) ? &nodes[i + 1] : nullptr;
        }
        EXPECT(plo::allforms::CountPlugins(&nodes[0]) == 5u);

        plo::allforms::SimpleListNode cycleNode{ nullptr, nullptr };
        cycleNode.next = &cycleNode;
        EXPECT(plo::allforms::CountPlugins(&cycleNode, 64u) == 0u);

        // Low plugin count must skip cleanly (no growth)
        FakeAllFormsHashMap hmSmall{ 0, 65536u };
        plo::allforms::Config cfg{};
        cfg.minPlugins = 500;
        cfg.targetCapacity = 2097152u;
        const auto rLow = plo::allforms::RunPresize(&hmSmall, 120u, cfg, &FakeGrow);
        EXPECT(!rLow.ran && rLow.skippedLowPlugins && hmSmall.capacity == 65536u);

        // Zero-initialized capacity grows 0 -> 8 -> ... -> 2097152 cleanly
        FakeAllFormsHashMap hmZero{ 0, 0u };
        const auto rZero = plo::allforms::RunPresize(&hmZero, 1500u, cfg, &FakeGrow);
        EXPECT(rZero.ran && rZero.oldCap == 0u && rZero.finalCap == 2097152u && hmZero.capacity == 2097152u);

        // Heavy plugin count grows 262144 -> 524288 -> 1048576 -> 2097152 in 3 steps
        FakeAllFormsHashMap hmHeavy{ 0, 262144u };
        const auto rHeavy = plo::allforms::RunPresize(&hmHeavy, 1500u, cfg, &FakeGrow);
        EXPECT(rHeavy.ran && !rHeavy.skippedLowPlugins && rHeavy.steps == 3);
        EXPECT(rHeavy.oldCap == 262144u && rHeavy.finalCap == 2097152u && hmHeavy.capacity == 2097152u);

        // Clamp bounds check
        EXPECT(plo::allforms::ClampTargetCapacity(1024u) == 65536u);
        EXPECT(plo::allforms::ClampTargetCapacity(99999999u) == 4194304u);
    }
}  // namespace

int main()
{
    TestActiveEffectCompareCore();
    TestIoManagerMapCore();
    TestInlinedModLookupCore();
    TestRegionListCacheCore();
    TestFormArrayBatchReverse();
    TestAllFormsTablePresize();

    if (g_failures == 0) {
        std::cout << "test_v21_cores: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_v21_cores: " << g_failures << " FAILED\n";
    return 1;
}
