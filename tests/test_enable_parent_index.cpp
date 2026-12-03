#include "enable_parent_index/enable_parent_core.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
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

    struct MockExtra
    {
        void* vtbl = nullptr;
        void* nextExtra = nullptr;
        plo::epi::Node head{ 0, 0, nullptr };
    };
    static_assert(offsetof(MockExtra, head) == 0x10);

    struct MockLock
    {
        int depth = 0;
        int totalAcquires = 0;
    };

    template <std::size_t LockOffset>
    struct MockExtraDataList
    {
        MockExtra* extra = nullptr;
        std::uint8_t pad[LockOffset - sizeof(MockExtra*)]{};
        MockLock lock{};
    };

    MockLock* g_expectedLock = nullptr;
    bool g_simulateBrokenTailInsert = false;
    bool g_simulateBrokenHeadCopy = false;
    std::vector<plo::epi::Node*> g_allocatedNodes;
    std::vector<MockExtra*> g_allocatedExtras;

    void MockLockWrite(void* lockPtr)
    {
        auto* lk = static_cast<MockLock*>(lockPtr);
        if (g_expectedLock) EXPECT(lk == g_expectedLock);
        ++lk->depth;
        ++lk->totalAcquires;
    }

    void MockUnlockWrite(void* lockPtr)
    {
        auto* lk = static_cast<MockLock*>(lockPtr);
        EXPECT(lk->depth > 0);
        --lk->depth;
    }

    template <std::size_t LockOffset>
    void* MockGetByType(void* listPtr, std::uint64_t type)
    {
        EXPECT(type == plo::epi::kExtraEnableStateChildren);
        auto* list = static_cast<MockExtraDataList<LockOffset>*>(listPtr);
        EXPECT(list->lock.depth > 0);
        return list->extra;
    }

    template <std::size_t LockOffset>
    void VanillaAddChild(void* listPtr, std::uint32_t* handlePtr)
    {
        auto* list = static_cast<MockExtraDataList<LockOffset>*>(listPtr);
        MockLockWrite(&list->lock);
        if (handlePtr && *handlePtr != 0) {
            if (!list->extra) {
                list->extra = new MockExtra{};
                g_allocatedExtras.push_back(list->extra);
            }
            plo::epi::Node* head = &list->extra->head;
            bool found = false;
            for (plo::epi::Node* p = head; p; p = p->next) {
                if (p->handle == *handlePtr) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (g_simulateBrokenTailInsert) {
                    plo::epi::Node* end = head;
                    while (end->next) end = end->next;
                    auto* n = new plo::epi::Node{ *handlePtr, 0, nullptr };
                    g_allocatedNodes.push_back(n);
                    end->next = n;
                } else if (head->handle == 0) {
                    head->handle = *handlePtr;
                } else {
                    const std::uint32_t movedHandle = g_simulateBrokenHeadCopy ? 0xBAD0BEEFu : head->handle;
                    auto* n = new plo::epi::Node{ movedHandle, 0, head->next };
                    g_allocatedNodes.push_back(n);
                    head->next = n;
                    head->handle = *handlePtr;
                }
            }
        }
        MockUnlockWrite(&list->lock);
    }

    std::vector<std::uint32_t> DumpList(const MockExtra* extra)
    {
        std::vector<std::uint32_t> out;
        if (!extra) return out;
        for (const plo::epi::Node* p = &extra->head; p; p = p->next) {
            out.push_back(p->handle);
        }
        return out;
    }

    void FreeAllMocks()
    {
        for (auto* n : g_allocatedNodes) delete n;
        g_allocatedNodes.clear();
        for (auto* e : g_allocatedExtras) delete e;
        g_allocatedExtras.clear();
        g_expectedLock = nullptr;
        g_simulateBrokenTailInsert = false;
        g_simulateBrokenHeadCopy = false;
    }

    template <std::size_t LockOffset>
    void TestIdentityAgainstVanilla()
    {
        MockExtraDataList<LockOffset> vanillaList{};
        MockExtraDataList<LockOffset> indexedList{};

        plo::epi::EnableParentIndexCore core;
        plo::epi::EngineBindings b{ &VanillaAddChild<LockOffset>, &MockGetByType<LockOffset>, &MockLockWrite, &MockUnlockWrite, LockOffset, 0x10 };
        core.Configure(b, { true, 256, 16, false });
        core.SetActive(true);

        std::mt19937 rng(0xC0FFEE + static_cast<std::uint32_t>(LockOffset));
        for (int i = 0; i < 4000; ++i) {
            std::uint32_t h = (i % 5 == 0 && i > 0) ? (1u + (rng() % static_cast<std::uint32_t>(i))) : static_cast<std::uint32_t>(i + 100);
            std::uint32_t h1 = h, h2 = h;
            g_expectedLock = &vanillaList.lock;
            VanillaAddChild<LockOffset>(&vanillaList, &h1);
            g_expectedLock = &indexedList.lock;
            core.AddChild(&indexedList, &h2, static_cast<std::size_t>(i & 1));
        }

        EXPECT(vanillaList.lock.depth == 0);
        EXPECT(indexedList.lock.depth == 0);
        EXPECT(DumpList(vanillaList.extra) == DumpList(indexedList.extra));

        const auto st = core.GetStats();
        EXPECT(st.active);
        EXPECT(st.mismatches == 0);
        EXPECT(st.calls == 4000);
        EXPECT(st.siteCalls[0] == 2000);
        EXPECT(st.siteCalls[1] == 2000);
        EXPECT(st.noExtra == 1);
        EXPECT(st.skipped > 2500);
        EXPECT(st.engineWalks > 500);

        // OnDataLoaded disables skipping & frees all sets when activeAfterDataLoad == false
        core.OnDataLoaded();
        EXPECT(!core.IsActive());
        EXPECT(core.GetStats().activeSets == 0);

        // Post-data-load gameplay calls pass directly to vanilla without tail-hiding
        std::uint32_t postH = 999999;
        g_expectedLock = &indexedList.lock;
        core.AddChild(&indexedList, &postH, 1);
        EXPECT(core.GetStats().postDataLoadCalls == 1);
        EXPECT(indexedList.extra->head.handle == 999999);

        FreeAllMocks();
    }

    void TestEmptyHeadMutationsTailAppendAbaAndDataLoadSafety()
    {
        MockExtraDataList<0x18> list{};
        plo::epi::EnableParentIndexCore core;
        plo::epi::EngineBindings b{ &VanillaAddChild<0x18>, &MockGetByType<0x18>, &MockLockWrite, &MockUnlockWrite, 0x18, 0x10 };
        core.Configure(b, { true, 0, 0, false });  // sampling OFF to prove structural signature catches mutations!
        core.SetActive(true);

        list.extra = new MockExtra{};
        g_allocatedExtras.push_back(list.extra);

        std::uint32_t h1 = 10, h2 = 20, h3 = 30, h4 = 40;
        core.AddChild(&list, &h1, 0);
        EXPECT(core.GetStats().emptyHead == 1);
        core.AddChild(&list, &h2, 0);
        core.AddChild(&list, &h3, 0);
        EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 30, 20, 10 }));

        // External head insert -> rebuilds
        std::uint32_t ext = 999;
        VanillaAddChild<0x18>(&list, &ext);
        const auto reb1 = core.GetStats().rebuilds;
        core.AddChild(&list, &h4, 0);
        EXPECT(core.GetStats().rebuilds == reb1 + 1);
        EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 40, 999, 30, 20, 10 }));

        // Tail deletion WITH actual heap deallocation: core must NEVER dereference a freed tail node!
        {
            plo::epi::Node* prev = &list.extra->head;
            while (prev->next && prev->next->next) prev = prev->next;
            plo::epi::Node* deadTail = prev->next;
            prev->next = nullptr;
            // Remove from pool and truly delete (poisoning memory first).
            auto it = std::find(g_allocatedNodes.begin(), g_allocatedNodes.end(), deadTail);
            if (it != g_allocatedNodes.end()) g_allocatedNodes.erase(it);
            std::memset(deadTail, 0xDD, sizeof(plo::epi::Node));
            delete deadTail;

            // Re-inserting deleted tail handle 10 falls back to engine walk via superset invariant without UAF!
            const auto walksBefore = core.GetStats().engineWalks;
            core.AddChild(&list, &h1, 0);
            EXPECT(core.GetStats().engineWalks == walksBefore + 1);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 10, 40, 999, 30, 20 }));
        }

        // 3rd-node removal (changes second->next) -> rebuilds
        {
            plo::epi::Node* node40 = list.extra->head.next;
            plo::epi::Node* node999 = node40->next;
            node40->next = node999->next;
            const auto reb3rd = core.GetStats().rebuilds;
            core.AddChild(&list, &ext, 0);
            EXPECT(core.GetStats().rebuilds == reb3rd + 1);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 999, 10, 40, 30, 20 }));
        }

        // Deep-tail removal behind our back (remove 30, 4th node): superset invariant falls back to engine walk
        {
            plo::epi::Node* node40b = list.extra->head.next->next;
            plo::epi::Node* node30 = node40b->next;
            node40b->next = node30->next;
            const auto walksBefore = core.GetStats().engineWalks;
            core.AddChild(&list, &h3, 0);
            EXPECT(core.GetStats().engineWalks == walksBefore + 1);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 30, 999, 10, 40, 20 }));
        }

        // ABA test on 2nd node handle -> rebuilds cleanly
        {
            const auto rebAba = core.GetStats().rebuilds;
            list.extra->head.next->handle = 8888;
            std::uint32_t h8888 = 8888;
            core.AddChild(&list, &h8888, 0);
            EXPECT(core.GetStats().rebuilds == rebAba + 1);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 30, 8888, 10, 40, 20 }));
        }

        // Extra-data address reuse by a DIFFERENT ExtraDataList owner -> rebuilds cleanly with zero UAF
        {
            MockExtraDataList<0x18> list2{};
            list2.extra = list.extra;  // exact same extra pointer, different owner!
            const auto rebOwner = core.GetStats().rebuilds;
            std::uint32_t h77 = 77;
            core.AddChild(&list2, &h77, 0);
            EXPECT(core.GetStats().rebuilds == rebOwner + 1);
            EXPECT((DumpList(list2.extra) == std::vector<std::uint32_t>{ 77, 30, 8888, 10, 40, 20 }));
        }

        // Post-data-load deep mutation with sampling OFF cannot produce a duplicate because OnDataLoaded disables skipping!
        core.OnDataLoaded();
        list.extra->head.next->next->handle = 5555;
        std::uint32_t h5555 = 5555;
        core.AddChild(&list, &h5555, 1);
        EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 77, 30, 5555, 10, 40, 20 }));

        FreeAllMocks();
    }

    void TestMismatchAndUnexpectedShapeFailSafes()
    {
        // 1. Mid-list silent handle mutation caught by verification check
        {
            MockExtraDataList<0x18> list{};
            plo::epi::EnableParentIndexCore core;
            plo::epi::EngineBindings b{ &VanillaAddChild<0x18>, &MockGetByType<0x18>, &MockLockWrite, &MockUnlockWrite, 0x18, 0x10 };
            core.Configure(b, { true, 100, 1, false });
            core.SetActive(true);

            std::uint32_t h1 = 1, h2 = 2, h3 = 3, h4 = 4;
            core.AddChild(&list, &h1, 0);
            core.AddChild(&list, &h2, 0);
            core.AddChild(&list, &h3, 0);
            core.AddChild(&list, &h4, 0);  // list: 4 -> 3 -> 2 -> 1 (node 2 is neither head, second, nor tail)

            list.extra->head.next->next->handle = 888;
            std::uint32_t h888 = 888;
            core.AddChild(&list, &h888, 0);

            EXPECT(!core.IsActive());
            EXPECT(core.GetStats().mismatches == 1);
            EXPECT(core.GetStats().activeSets == 0);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 4, 3, 888, 1 }));
            FreeAllMocks();
        }

        // 2. Unexpected insert shape restores hidden tail via RAII guard with zero lost nodes
        {
            MockExtraDataList<0x18> list{};
            plo::epi::EnableParentIndexCore core;
            plo::epi::EngineBindings b{ &VanillaAddChild<0x18>, &MockGetByType<0x18>, &MockLockWrite, &MockUnlockWrite, 0x18, 0x10 };
            core.Configure(b, { true, 0, 0, false });
            core.SetActive(true);

            std::uint32_t h1 = 1, h2 = 2, h3 = 3, h4 = 4;
            core.AddChild(&list, &h1, 0);
            core.AddChild(&list, &h2, 0);
            core.AddChild(&list, &h3, 0);

            g_simulateBrokenTailInsert = true;
            core.AddChild(&list, &h4, 0);

            EXPECT(!core.IsActive());
            EXPECT(core.GetStats().mismatches == 1);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 3, 4, 2, 1 }));
            FreeAllMocks();
        }

        // 3. Unexpected moved-handle copy (added->handle != oldHeadHandle) triggers mismatch and restores tail
        {
            MockExtraDataList<0x18> list{};
            plo::epi::EnableParentIndexCore core;
            plo::epi::EngineBindings b{ &VanillaAddChild<0x18>, &MockGetByType<0x18>, &MockLockWrite, &MockUnlockWrite, 0x18, 0x10 };
            core.Configure(b, { true, 0, 0, false });
            core.SetActive(true);

            std::uint32_t h1 = 1, h2 = 2, h3 = 3, h4 = 4;
            core.AddChild(&list, &h1, 0);
            core.AddChild(&list, &h2, 0);
            core.AddChild(&list, &h3, 0);

            g_simulateBrokenHeadCopy = true;
            core.AddChild(&list, &h4, 0);

            EXPECT(!core.IsActive());
            EXPECT(core.GetStats().mismatches == 1);
            EXPECT((DumpList(list.extra) == std::vector<std::uint32_t>{ 4, 0xBAD0BEEFu, 2, 1 }));
            FreeAllMocks();
        }
    }
}  // namespace

int main()
{
    TestIdentityAgainstVanilla<0x10>();  // SE 1.5.97
    TestIdentityAgainstVanilla<0x18>();  // AE 1.6.629+ / 1.7.x
    TestEmptyHeadMutationsTailAppendAbaAndDataLoadSafety();
    TestMismatchAndUnexpectedShapeFailSafes();

    if (g_failures == 0) {
        std::cout << "test_enable_parent_index: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_enable_parent_index: " << g_failures << " FAILED\n";
    return 1;
}
