#include "audio_file_found/audio_file_found.h"
#include "common/matcher_utils.h"
#include "dynamic_cast_cache/dynamic_cast_cache.h"
#include "ini_setting_fast/ini_setting_fast.h"
#include "large_ref_erase/large_ref_erase.h"
#include "mod_list_index/mod_list_index.h"
#include "source_list_fast/source_list_fast.h"
#include "string_pool_fast/string_pool_fast.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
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

    // ---- 1. BSStringPoolFast core structures & SWAR helpers ----
    void TestStringPoolStructures()
    {
        // SWAR ASCII lowercase must match ASCII tolower on every byte 0..255
        for (int b = 0; b < 256; ++b) {
            std::uint64_t w = 0;
            for (int lane = 0; lane < 8; ++lane) {
                w |= static_cast<std::uint64_t>((b + lane) & 0xFF) << (lane * 8);
            }
            const std::uint64_t got = plo::strpool::SwarLower8(w);
            for (int lane = 0; lane < 8; ++lane) {
                const auto in = static_cast<unsigned char>((b + lane) & 0xFF);
                const auto exp = (in >= 'A' && in <= 'Z') ? static_cast<unsigned char>(in + 32) : in;
                const auto out = static_cast<unsigned char>((got >> (lane * 8)) & 0xFF);
                EXPECT(out == exp);
            }
        }

        EXPECT(plo::strpool::EqCI("Skyrim.esm", "SKYRIM.ESM", 10));
        EXPECT(plo::strpool::EqCI("aBcDeFgHiJkLmNoPqRsTuVwXyZ_0123", "abcdefghijklmnopqrstuvwxyz_0123", 31));
        EXPECT(!plo::strpool::EqCI("Skyrim.esm", "Skyrim.esp", 10));
        EXPECT(!plo::strpool::EqCI("Skyrim.esm", "Skyrim.esmX", 10));

        // SpEntryMap: insert, collision chain, backward-shift delete, re-insert, grow, clear
        plo::strpool::SpEntryMap map;
        map.ReserveInitial(16);
        std::vector<plo::strpool::SpEntry> entries(32);
        for (std::size_t i = 0; i < entries.size(); ++i) {
            // Deliberately force hash collisions modulo 16
            const std::uint64_t h = 0x1000ull + (i & 3u);
            map.Insert(h, &entries[i], 16);
        }
        EXPECT(map.used == 32);
        EXPECT(map.slots.size() >= 64);

        // Delete every odd entry and verify all even entries remain reachable with zero broken probe chains
        for (std::size_t i = 1; i < entries.size(); i += 2) {
            map.Remove(0x1000ull + (i & 3u), &entries[i]);
        }
        EXPECT(map.used == 16);
        const std::size_t mask = map.slots.size() - 1u;
        for (std::size_t i = 0; i < entries.size(); i += 2) {
            const std::uint64_t h = 0x1000ull + (i & 3u);
            std::size_t idx = static_cast<std::size_t>(h) & mask;
            bool found = false;
            while (map.slots[idx].entry) {
                if (map.slots[idx].entry == &entries[i]) {
                    found = true;
                    break;
                }
                idx = (idx + 1u) & mask;
            }
            EXPECT(found);
        }
        map.Clear();
        EXPECT(map.used == 0 && map.slots.empty());

        // BucketHeadTracker + VerifyUnsampledMissLocked O(1) miss-walk guard tests
        struct TestSpNode
        {
            plo::strpool::SpEntry hdr{};
            char extra[32]{};
        };
        auto makeNode = [](std::uint32_t bucket, const char* s, bool wide = false) {
            auto n = std::make_unique<TestSpNode>();
            n->hdr.flags = (bucket << 16) | (wide ? plo::strpool::kWideBit : 0u) | 1u;
            n->hdr.length = static_cast<std::uint32_t>(std::strlen(s));
            std::memcpy(n->hdr.text, s, n->hdr.length + 1u);
            return n;
        };

        constexpr std::uint32_t kTestBucket = 0x1234u;
        auto tracker = std::make_unique<plo::strpool::BucketHeadTracker>();
        auto nA = makeNode(kTestBucket, "Alpha");
        auto nB = makeNode(kTestBucket, "Beta");
        auto nExt = makeNode(kTestBucket, "ExternalInsert");
        auto nExtOther = makeNode(kTestBucket, "UnindexedSibling");

        // 1. Seeded bucket [nA]: unsampled miss with unchanged head does 0 linear-walk comparisons.
        plo::strpool::SpEntry* bucketHead = &nA->hdr;
        tracker->OnSeeded(kTestBucket, bucketHead);
        std::uint64_t walkSteps = 0;
        std::vector<plo::strpool::SpEntry*> indexedPrefix;
        auto* dup = plo::strpool::VerifyUnsampledMissLocked(
            *tracker, kTestBucket, bucketHead,
            [](const plo::strpool::SpEntry* e) { return _stricmp(e->text, "Missing") == 0; },
            [&](plo::strpool::SpEntry* e) { indexedPrefix.push_back(e); },
            &walkSteps);
        EXPECT(dup == nullptr);
        EXPECT(walkSteps == 0);

        // 2. Hooked head insert [nB -> nA]: OnInsert updates expectedHead -> 0 linear-walk comparisons.
        nB->hdr.next = bucketHead;
        bucketHead = &nB->hdr;
        tracker->OnInsert(kTestBucket, bucketHead);
        dup = plo::strpool::VerifyUnsampledMissLocked(
            *tracker, kTestBucket, bucketHead,
            [](const plo::strpool::SpEntry* e) { return _stricmp(e->text, "Missing2") == 0; },
            [&](plo::strpool::SpEntry* e) { indexedPrefix.push_back(e); },
            &walkSteps);
        EXPECT(dup == nullptr);
        EXPECT(walkSteps == 0);

        // 3. Head release unlinks nB -> [nA]: OnRelease updates expectedHead -> 0 false-positive walks.
        bucketHead = nB->hdr.next;
        tracker->OnRelease(kTestBucket, &nB->hdr, bucketHead);
        EXPECT(tracker->Expected(kTestBucket) == &nA->hdr);
        dup = plo::strpool::VerifyUnsampledMissLocked(
            *tracker, kTestBucket, bucketHead,
            [](const plo::strpool::SpEntry* e) { return _stricmp(e->text, "Missing3") == 0; },
            [&](plo::strpool::SpEntry* e) { indexedPrefix.push_back(e); },
            &walkSteps);
        EXPECT(dup == nullptr);
        EXPECT(walkSteps == 0);

        // 4. External/unhooked head insert [nExt -> nA]: even if interior node nA is later released,
        // OnRelease must NOT mask the unhooked head, and VerifyUnsampledMissLocked catches nExt deterministically.
        nExt->hdr.next = bucketHead;
        bucketHead = &nExt->hdr;
        // Simulate interior unlink of nA while nExt sits unhooked at head
        nExt->hdr.next = nullptr;
        tracker->OnRelease(kTestBucket, &nA->hdr, bucketHead);
        EXPECT(tracker->NeedsMissWalk(kTestBucket, bucketHead));

        walkSteps = 0;
        dup = plo::strpool::VerifyUnsampledMissLocked(
            *tracker, kTestBucket, bucketHead,
            [](const plo::strpool::SpEntry* e) { return _stricmp(e->text, "externalinsert") == 0; },
            [&](plo::strpool::SpEntry* e) { indexedPrefix.push_back(e); },
            &walkSteps);
        EXPECT(dup == &nExt->hdr);
        EXPECT(walkSteps == 1);

        // 5. External/unhooked head insert of a DIFFERENT string: walking indexes prefix node and resyncs,
        // returning subsequent misses to O(1) with 0 walk comparisons.
        nExtOther->hdr.next = &nExt->hdr;
        bucketHead = &nExtOther->hdr;
        tracker->OnSeeded(kTestBucket, &nExt->hdr);
        indexedPrefix.clear();
        walkSteps = 0;
        dup = plo::strpool::VerifyUnsampledMissLocked(
            *tracker, kTestBucket, bucketHead,
            [](const plo::strpool::SpEntry* e) { return std::strcmp(e->text, "BrandNew") == 0; },
            [&](plo::strpool::SpEntry* e) { indexedPrefix.push_back(e); },
            &walkSteps);
        EXPECT(dup == nullptr);
        EXPECT(walkSteps == 2);
        EXPECT(indexedPrefix.size() == 1 && indexedPrefix[0] == &nExtOther->hdr);
        EXPECT(tracker->Expected(kTestBucket) == bucketHead);

        // Next unsampled miss after resync does 0 comparisons again.
        walkSteps = 0;
        dup = plo::strpool::VerifyUnsampledMissLocked(
            *tracker, kTestBucket, bucketHead,
            [](const plo::strpool::SpEntry* e) { return std::strcmp(e->text, "AnotherNew") == 0; },
            [&](plo::strpool::SpEntry* e) { indexedPrefix.push_back(e); },
            &walkSteps);
        EXPECT(dup == nullptr);
        EXPECT(walkSteps == 0);
    }

    // ---- 2. AudioFileFoundFast classifier parity ----
    void TestAudioPathClassifier()
    {
        auto verifyNonAudio = [](const char* path) {
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath(path, buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::NonAudio);
            char ext[0x100]{};
            _splitpath_s(path, nullptr, 0, nullptr, 0, nullptr, 0, ext, sizeof(ext));
            EXPECT(_strnicmp(ext, ".wav", 4) != 0 && _strnicmp(ext, ".xwm", 4) != 0 && _strnicmp(ext, ".fuz", 4) != 0);
        };
        verifyNonAudio("data\\textures\\armor\\steel.dds");
        verifyNonAudio("data\\meshes\\actors\\character\\male.nif");
        verifyNonAudio("data\\sound\\fx\\readme.txt");
        verifyNonAudio("data\\sound\\fx\\noext");

        {
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath("Data\\Sound\\Voice\\Skyrim.esm\\0001.fuz", buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::FastAlias);
            EXPECT(r.isDataSound);
            EXPECT(std::strcmp(r.aliasPath, "Sound\\Voice\\Skyrim.esm\\0001.fuz") == 0);
        }
        {
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath("DATA\\MUSIC\\explore\\track01.xwm", buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::FastAlias);
            EXPECT(!r.isDataSound);
            EXPECT(std::strcmp(r.aliasPath, "MUSIC\\explore\\track01.xwm") == 0);
        }
        {
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath("music\\combat\\boss.wav", buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::FastAlias);
            EXPECT(std::strcmp(r.aliasPath, "music\\combat\\boss.wav") == 0);
        }
        {
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath("sound\\fx\\click.wav", buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::FastAlias);
            EXPECT(std::strcmp(r.aliasPath, "music\\sound\\fx\\click.wav") == 0);
        }
        {
            // sound\ containing a nested \music\ segment must defer to engine rewriter
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath("sound\\custom\\music\\clip.wav", buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::RewriteFallback);
        }
        {
            // Drive-letter path falls back to full engine sink
            char buf[0x104]{};
            const auto r = plo::audio::ClassifyAndAliasAudioPath("C:\\sound\\clip.wav", buf, sizeof(buf));
            EXPECT(r.kind == plo::audio::AliasKind::FullFallback);
        }
    }

    // ---- 3. IniSettingCacheCore ----
    struct FakeIniSetting
    {
        std::uint64_t pad00[2]{};
        const char* name = nullptr;
    };
    struct FakeIniNode
    {
        void* item = nullptr;
        FakeIniNode* next = nullptr;
    };
    struct FakeIniCollection
    {
        std::uint8_t pad[0x118]{};
        FakeIniNode head{};
    };

    void* FakeOrigIniGet(void* self, const char* name)
    {
        auto* c = static_cast<FakeIniCollection*>(self);
        for (FakeIniNode* n = &c->head; n; n = n->next) {
            if (n->item) {
                auto* s = static_cast<FakeIniSetting*>(n->item);
                if (s->name && _stricmp(s->name, name) == 0) return s;
            }
        }
        return nullptr;
    }

    void TestIniSettingCore()
    {
        FakeIniSetting s1{ {}, "sLanguage:General" };
        FakeIniSetting s2{ {}, "bBorderless:Display" };
        FakeIniSetting s3{ {}, "fFOV:Display" };
        FakeIniNode n2{ &s2, nullptr };
        FakeIniCollection coll{};
        coll.head = { &s1, &n2 };

        plo::iniset::IniSettingCacheCore core;
        core.Configure(&FakeOrigIniGet, 0x118, { true, 4, 2 });
        core.SetActive(true);

        EXPECT(core.GetSetting(&coll, "SLANGUAGE:GENERAL") == &s1);
        EXPECT(core.GetSetting(&coll, "bBorderless:Display") == &s2);
        EXPECT(core.GetSetting(&coll, "Missing:Key") == nullptr);

        // Tail append after cache built -> miss delegates to stock and populates cache
        FakeIniNode n3{ &s3, nullptr };
        n2.next = &n3;
        EXPECT(core.GetSetting(&coll, "fFOV:Display") == &s3);
        EXPECT(core.GetSetting(&coll, "ffov:display") == &s3);
        EXPECT(core.GetStats().mismatches == 0);

        // Head mutation invalidates cache automatically
        FakeIniSetting s4{ {}, "uGridsToLoad:General" };
        FakeIniNode oldHead = coll.head;
        coll.head = { &s4, &oldHead };
        EXPECT(core.GetSetting(&coll, "uGridsToLoad:General") == &s4);
        EXPECT(core.GetStats().mismatches == 0);

        core.Teardown();
        EXPECT(!core.IsActive());
        EXPECT(core.GetSetting(&coll, "sLanguage:General") == &s1);
    }

    // ---- 4. ModListIndexCore (CheckMastersChanged + AddFiles + LookupModByName + ResolveMasters) ----
    struct FakeTesFile
    {
        std::uint8_t pad00[0x58]{};
        char name[0x104]{};
        std::uint8_t pad15C[0x440 - 0x15C]{};
        plo::modlist::SimpleListNode masterNames{};  // +0x440
        plo::modlist::SimpleListNode masterData{};   // +0x450
        std::uint32_t masterCount = 0;               // +0x460
        std::uint32_t pad464 = 0;
        void** masterPtrs = nullptr;                 // +0x468
    };
    static_assert(offsetof(FakeTesFile, name) == 0x58);
    static_assert(offsetof(FakeTesFile, masterNames) == 0x440);
    static_assert(offsetof(FakeTesFile, masterData) == 0x450);
    static_assert(offsetof(FakeTesFile, masterCount) == 0x460);
    static_assert(offsetof(FakeTesFile, masterPtrs) == 0x468);

    struct FakeDataHandler
    {
        std::uint8_t pad[0xD60]{};
        plo::modlist::SimpleListNode files{};
    };

    void* FakeOrigLookupMod(void* dh, const char* modName)
    {
        auto* h = static_cast<FakeDataHandler*>(dh);
        for (auto* n = &h->files; n && n->item; n = n->next) {
            auto* tf = static_cast<FakeTesFile*>(n->item);
            if (_stricmp(tf->name, modName) == 0) return tf;
        }
        return nullptr;
    }

    std::uint8_t FakeOrigCheckMasters(void*) { return 0; }
    std::uint8_t FakeOrigResolveMasters(void*, plo::modlist::SimpleListNode*) { return 0; }

    struct AddFilesTestCtx
    {
        plo::modlist::ModListIndexCore* core = nullptr;
        FakeTesFile* midFile = nullptr;
        plo::modlist::SimpleListNode* midNode = nullptr;
    } g_addCtx;

    std::uint32_t FakeOrigAddFiles(void* dh, const char*, const char*)
    {
        auto* h = static_cast<FakeDataHandler*>(dh);
        // Simulate Skyrim's sorted middle-list insert during AddFiles: first query misses, then inserts midNode.
        EXPECT(g_addCtx.core->LookupModByName(dh, g_addCtx.midFile->name) == nullptr);
        g_addCtx.midNode->item = g_addCtx.midFile;
        g_addCtx.midNode->next = h->files.next;
        h->files.next = g_addCtx.midNode;
        // Second query inside AddFiles must find the newly inserted middle item (via bypass fallback)!
        EXPECT(g_addCtx.core->LookupModByName(dh, g_addCtx.midFile->name) == g_addCtx.midFile);
        return 1;
    }

    void TestModListCore()
    {
        FakeTesFile f1{}, f2{}, f3{};
        std::strcpy(f1.name, "Skyrim.esm");
        std::strcpy(f2.name, "Update.esm");
        std::strcpy(f3.name, "Dawnguard.esm");

        plo::modlist::SimpleListNode n3{ &f3, nullptr };
        plo::modlist::SimpleListNode n2{};
        FakeDataHandler dh{};
        dh.files = { &f1, &n3 };

        int osQueries = 0;
        std::vector<void*> allocs;

        plo::modlist::ModListIndexCore core;
        plo::modlist::ModListIndexCore::Bindings b{};
        b.origCheckMasters = &FakeOrigCheckMasters;
        b.origAddFiles = &FakeOrigAddFiles;
        b.origLookupMod = &FakeOrigLookupMod;
        b.origResolveMasters = &FakeOrigResolveMasters;
        b.queryMasterStat = [&](const char* nm) -> plo::modlist::MasterStat {
            ++osQueries;
            if (_stricmp(nm, "Skyrim.esm") == 0) return { true, 1234u, 0u };
            return { false, 0u, 0u };
        };
        b.allocMasterArray = [&](std::size_t bytes) -> void* {
            void* p = std::malloc(bytes);
            allocs.push_back(p);
            return p;
        };
        b.freeMasterArray = [&](void* p) {
            std::free(p);
        };

        core.Configure(b, { true, true, true, true, 8, 4 });
        core.SetCheckMastersActive(true);
        core.SetLookupActive(true);
        core.SetResolveActive(true);

        // Test CheckMastersChanged memoization
        std::uint32_t sz1[2] = { 1234u, 0u };
        f3.masterNames = { const_cast<char*>("Skyrim.esm"), nullptr };
        f3.masterData = { sz1, nullptr };
        EXPECT(core.CheckMastersChanged(&f3) == 0);
        const int afterFirst = osQueries;
        EXPECT(afterFirst == 1);
        // Disable verification temporarily by checking mismatch=0 and cached return
        EXPECT(core.CheckMastersChanged(&f3) == 0);
        EXPECT(core.GetStats().mcMismatches == 0);

        // Test AddFiles sorted middle-insert guard
        g_addCtx = { &core, &f2, &n2 };
        core.AddFiles(&dh, "Data", "*.esm");
        EXPECT(core.LookupModByName(&dh, "update.esm") == &f2);
        EXPECT(core.LookupModByName(&dh, "DAWNGUARD.ESM") == &f3);
        EXPECT(core.LookupModByName(&dh, "Missing.esp") == nullptr);

        // Test ResolveMasters
        plo::modlist::SimpleListNode m2{ const_cast<char*>("update.esm"), nullptr };
        f3.masterNames = { const_cast<char*>("Skyrim.esm"), &m2 };
        f3.masterCount = 2;
        f3.masterPtrs = nullptr;
        EXPECT(core.ResolveMasters(&f3, &dh.files) == 1);
        EXPECT(f3.masterPtrs != nullptr);
        EXPECT(f3.masterPtrs[0] == &f1);
        EXPECT(f3.masterPtrs[1] == &f2);
        EXPECT(core.GetStats().lookupMismatches == 0);
        EXPECT(core.GetStats().resolveMismatches == 0);

        core.Teardown();
        std::free(f3.masterPtrs);
    }

    // ---- 5. SourceListIndexCore ----
    struct FakeSlTable
    {
        std::vector<plo::sourcelist::SourceList*> items;
        std::vector<std::unique_ptr<const void*[]>> arrays;
        std::vector<std::unique_ptr<plo::sourcelist::SourceList>> objs;
        plo::sourcelist::SourceList** dataPtr = nullptr;
        std::uint32_t count = 0;

        plo::sourcelist::SourceList* Append(const std::vector<const void*>& elems)
        {
            auto arr = std::make_unique<const void*[]>(elems.size());
            for (std::size_t i = 0; i < elems.size(); ++i) arr[i] = elems[i];
            auto obj = std::make_unique<plo::sourcelist::SourceList>();
            obj->data = arr.get();
            obj->count = static_cast<std::uint32_t>(elems.size());
            auto* raw = obj.get();
            arrays.push_back(std::move(arr));
            objs.push_back(std::move(obj));
            items.push_back(raw);
            dataPtr = items.data();
            count = static_cast<std::uint32_t>(items.size());
            return raw;
        }
    };

    FakeSlTable* g_slTbl = nullptr;
    plo::sourcelist::SourceList* FakeOrigInternAppend(plo::sourcelist::SourceList* existing, const void* add)
    {
        std::vector<const void*> v(existing->data, existing->data + existing->count);
        v.push_back(add);
        return g_slTbl->Append(v);
    }

    void TestSourceListCore()
    {
        FakeSlTable tbl;
        g_slTbl = &tbl;
        const void* fA = reinterpret_cast<const void*>(0x1000);
        const void* fB = reinterpret_cast<const void*>(0x2000);
        const void* fC = reinterpret_cast<const void*>(0x3000);
        auto* listA = tbl.Append({ fA });

        plo::sourcelist::SourceListIndexCore core;
        plo::sourcelist::SourceListIndexCore::Bindings b{};
        b.origInternAppend = &FakeOrigInternAppend;
        b.tableDataPtr = &tbl.dataPtr;
        b.tableCountPtr = &tbl.count;
        b.appendNew = [&](plo::sourcelist::SourceList* ex, const void* add, std::int32_t& outIdx) {
            std::vector<const void*> v(ex->data, ex->data + ex->count);
            v.push_back(add);
            outIdx = static_cast<std::int32_t>(tbl.count);
            return tbl.Append(v);
        };
        core.Configure(b, { true, 16, 4 });
        core.SetActive(true);

        // alreadyPresent returns existing directly
        EXPECT(core.InternAppend(listA, fA) == listA);
        // Fast miss creates [A, B]
        auto* listAB = core.InternAppend(listA, fB);
        EXPECT(listAB && listAB->count == 2 && listAB->data[0] == fA && listAB->data[1] == fB);
        // Hit returns exact same [A, B]
        EXPECT(core.InternAppend(listA, fB) == listAB);
        // Simulate external append [A, C] (e.g. LoadAccel / another caller) -> SyncLocked picks it up!
        auto* extAC = tbl.Append({ fA, fC });
        EXPECT(core.InternAppend(listA, fC) == extAC);
        EXPECT(core.GetStats().mismatches == 0);
        EXPECT(core.GetStats().externalSync >= 2);

        // Table shrink must auto-disable safely
        tbl.count = 1;
        (void)core.InternAppend(listA, fB);
        EXPECT(!core.IsActive());
        core.Teardown();
    }

    // ---- 6. LargeRefIndexCore ----
    void FakeHashU32(std::uint32_t* out, std::uint32_t key)
    {
        *out = key * 2654435761u;
    }

    struct FakeWorldLargeRef
    {
        std::uint8_t pad00[0x08]{};
        plo::largeref::LargeRefMap map08{};  // +0x08
        std::uint8_t pad30[0x68 - (0x08 + sizeof(plo::largeref::LargeRefMap))]{};
        plo::largeref::LargeRefMap map68{};  // +0x68
    };
    static_assert(offsetof(FakeWorldLargeRef, map08) == 0x08);
    static_assert(offsetof(FakeWorldLargeRef, map68) == 0x68);

    plo::largeref::LargeRefIndexCore* g_lrReentrantCore = nullptr;
    void FakeLrClear(void*) {}
    void FakeLrLoadRnam(void* self, void*)
    {
        // Simulate reentrant engine LoadRNAM -> Clear call to verify recursive CRITICAL_SECTION never deadlocks.
        if (g_lrReentrantCore) {
            g_lrReentrantCore->Clear(self);
        }
    }
    void FakeLrAppend(void*, std::uint32_t, std::uint32_t, std::uint32_t) {}
    void FakeLrRemove(void*, std::uint32_t) {}

    void TestLargeRefCore()
    {
        // 1. Direct EraseFromArrayExact parity (including duplicate FormIDs in one cell array)
        std::uint32_t arr[6] = { 5, 0xAA, 0xBB, 0xAA, 0xCC, 0xAA };
        const std::uint32_t cleared = plo::largeref::LargeRefIndexCore::EraseFromArrayExact(arr, 0xAA);
        EXPECT(cleared == 3);
        EXPECT(arr[0] == 5);  // engine keeps header count unchanged, zeroing vacated tail slots
        // Remaining nonzero entries must be 0xBB and 0xCC, tail 3 slots zero
        EXPECT((arr[1] == 0xBB && arr[2] == 0xCC) || (arr[1] == 0xCC && arr[2] == 0xBB));
        EXPECT(arr[3] == 0 && arr[4] == 0 && arr[5] == 0);

        // 2. Full worldspace inverted index test
        FakeWorldLargeRef world{};
        plo::largeref::LargeRefBucket sentinel{};
        std::array<plo::largeref::LargeRefBucket, 8> buckets68{};
        std::array<plo::largeref::LargeRefBucket, 8> buckets08{};

        std::uint32_t cellArr68[4] = { 3, 0x1001, 0x1002, 0x1003 };
        std::uint32_t cellArr08[3] = { 2, 0x1002, 0x1004 };
        const std::uint32_t cellKey = 0x00010002u;
        std::uint32_t h = 0;
        FakeHashU32(&h, cellKey);
        buckets68[h & 7u] = { cellKey, 0, cellArr68, &sentinel };
        buckets08[h & 7u] = { cellKey, 0, cellArr08, &sentinel };

        world.map68.capacity = 8;
        world.map68.sentinel = &sentinel;
        world.map68.entries = buckets68.data();
        world.map08.capacity = 8;
        world.map08.sentinel = &sentinel;
        world.map08.entries = buckets08.data();

        plo::largeref::LargeRefIndexCore core;
        plo::largeref::LargeRefIndexCore::Bindings b{};
        b.origClear = &FakeLrClear;
        b.origLoadRnam = &FakeLrLoadRnam;
        b.origAppend = &FakeLrAppend;
        b.origRemove = &FakeLrRemove;
        b.hashU32 = &FakeHashU32;
        core.Configure(b, { true, 16, 1 });
        core.SetActive(true);

        core.RemoveFormID(&world, 0x1002);
        EXPECT(core.GetStats().mismatches == 0);
        EXPECT(core.GetStats().slotsCleared == 2);
        EXPECT(core.GetStats().builds == 1);

        // Absent FormID -> fast no-op
        core.RemoveFormID(&world, 0x9999);
        EXPECT(core.GetStats().mismatches == 0);

        // Append updates existing index
        cellArr08[2] = 0x1005;
        core.Append(&world, 0x1005, 0, cellKey);
        core.RemoveFormID(&world, 0x1005);
        EXPECT(core.GetStats().mismatches == 0);
        EXPECT(core.GetStats().appendUpdates == 1);

        // LoadRNAM reentrantly calls Clear while holding the recursive CRITICAL_SECTION
        g_lrReentrantCore = &core;
        core.LoadRnam(&world, nullptr);
        g_lrReentrantCore = nullptr;
        EXPECT(core.GetStats().clearInvalidations == 1);

        // Rebuild and test non-reentrant LoadRNAM invalidation
        core.RemoveFormID(&world, 0x1001);
        core.LoadRnam(&world, nullptr);
        EXPECT(core.GetStats().rnamInvalidations == 1);

        core.Teardown();
        EXPECT(!core.IsActive());
    }

    // ---- 7. MeasureSafePrologueLen unit checks ----
    void TestPrologueMeasurer()
    {
        // Standard MSVC prologues from SkyrimSE.exe
        const std::uint8_t p1[] = { 0x40, 0x56, 0x48, 0x83, 0xEC, 0x20 };  // push rsi; sub rsp, 20h -> 6 B
        EXPECT(plo::match::MeasureSafePrologueLen(p1, sizeof(p1)) == 6);

        const std::uint8_t p2[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57 };  // mov [rsp+8], rbx -> 5 B
        EXPECT(plo::match::MeasureSafePrologueLen(p2, sizeof(p2)) == 5);

        const std::uint8_t p3[] = { 0x4C, 0x8B, 0xDC, 0x45, 0x89, 0x4B, 0x20 };  // mov r11, rsp; mov [r11+20h], r9d -> 7 B
        EXPECT(plo::match::MeasureSafePrologueLen(p3, sizeof(p3)) == 7);

        const std::uint8_t p4[] = { 0x40, 0x53, 0x48, 0x81, 0xEC, 0x80, 0x04, 0x00, 0x00 };  // push rbx; sub rsp, 480h -> 9 B
        EXPECT(plo::match::MeasureSafePrologueLen(p4, sizeof(p4)) == 9);

        // Already-hooked prologue (E9 jump) MUST be rejected!
        const std::uint8_t hooked[] = { 0xE9, 0x11, 0x22, 0x33, 0x44, 0x90 };
        EXPECT(plo::match::MeasureSafePrologueLen(hooked, sizeof(hooked)) == 0);

        // RIP-relative mov inside first 5 bytes MUST be rejected!
        const std::uint8_t ripRel[] = { 0x48, 0x8B, 0x05, 0x11, 0x22, 0x33, 0x44 };
        EXPECT(plo::match::MeasureSafePrologueLen(ripRel, sizeof(ripRel)) == 0);
    }

    // ---- 8. DynamicCastCache SEH vtable read guard ----
    void TestDynamicCastSehRead()
    {
        void* sentinelVt = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x12345678ull));
        void* fakeObj = sentinelVt;
        const void* outVt = nullptr;
        EXPECT(plo::dyncast::TryReadVtable(&fakeObj, &outVt));
        EXPECT(outVt == sentinelVt);

        // Unreadable / PAGE_NOACCESS pointer must return false via SEH instead of hard-crashing.
        void* guardPage = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        EXPECT(guardPage != nullptr);
        if (guardPage) {
            outVt = sentinelVt;
            EXPECT(!plo::dyncast::TryReadVtable(guardPage, &outVt));
            VirtualFree(guardPage, 0, MEM_RELEASE);
        }
    }
}  // namespace

int main()
{
    TestStringPoolStructures();
    TestAudioPathClassifier();
    TestIniSettingCore();
    TestModListCore();
    TestSourceListCore();
    TestLargeRefCore();
    TestPrologueMeasurer();
    TestDynamicCastSehRead();

    if (g_failures == 0) {
        std::cout << "test_v2_cores: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_v2_cores: " << g_failures << " FAILED\n";
    return 1;
}
