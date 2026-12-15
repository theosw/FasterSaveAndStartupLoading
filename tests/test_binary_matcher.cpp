#include "active_effect_compare/active_effect_compare.h"
#include "all_forms_presize/all_forms_presize.h"
#include "audio_file_found/audio_file_found.h"
#include "common/matcher_utils.h"
#include "common/pe_utils.h"
#include "enable_parent_index/add_child_matcher.h"
#include "form_array_batch/form_array_batch.h"
#include "ini_setting_fast/ini_setting_fast.h"
#include "inlined_mod_lookup/inlined_mod_lookup.h"
#include "io_manager_fast/io_manager_fast.h"
#include "large_ref_erase/large_ref_erase.h"
#include "mod_list_index/mod_list_index.h"
#include "plugin_file_map/import_classifier.h"
#include "region_list_fast/region_list_fast.h"
#include "source_list_fast/source_list_fast.h"
#include "string_pool_fast/string_pool_fast.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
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

    // Portable fixture 1: SkyrimSE.exe SE 1.5.97 AddChild @ RVA 0x115220 (SE ID 11603)
    const std::uint8_t kAddChild_1_5_97[] = {
        0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48,
        0xc7, 0x44, 0x24, 0x20, 0xfe, 0xff, 0xff, 0xff, 0x4c, 0x8b, 0xf2, 0x48, 0x8b, 0xe9, 0x44, 0x8b,
        0x05, 0xc3, 0x21, 0x38, 0x03, 0x65, 0x48, 0x8b, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0xb9, 0x68,
        0x07, 0x00, 0x00, 0x4e, 0x8b, 0x3c, 0xc0, 0x4c, 0x03, 0xf9, 0x41, 0x8b, 0x3f, 0x89, 0x7c, 0x24,
        0x70, 0x41, 0xc7, 0x07, 0x61, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x5d, 0x10, 0x48, 0x89, 0x5c, 0x24,
        0x78, 0x48, 0x8b, 0xcb, 0xe8, 0xd7, 0x20, 0xaf, 0x00, 0x90, 0x41, 0x83, 0x3e, 0x00, 0x0f, 0x84,
        0x22, 0x01, 0x00, 0x00, 0x48, 0x89, 0x9c, 0x24, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xcb, 0xe8,
        0x3c, 0x20, 0xaf, 0x00, 0x90, 0xba, 0x37, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xcd, 0xe8, 0xde, 0x21,
        0xff, 0xff, 0x48, 0x8b, 0xf0, 0x48, 0x85, 0xdb, 0x74, 0x09, 0x48, 0x8b, 0xcb, 0xe8, 0xde, 0x22,
        0xaf, 0x00, 0x90, 0x45, 0x33, 0xe4, 0x48, 0x85, 0xf6, 0x75, 0x68, 0x83, 0x3d, 0x46, 0x84, 0xda,
        0x01, 0x02, 0x74, 0x13, 0x48, 0x8d, 0x15, 0x3d, 0x84, 0xda, 0x01, 0x48, 0x8d, 0x0d, 0xae, 0x7f,
        0xda, 0x01, 0xe8, 0xf9, 0xd3, 0xae, 0x00, 0x45, 0x33, 0xc9, 0x45, 0x33, 0xc0, 0x41, 0x8d, 0x51,
        0x20, 0x48, 0x8d, 0x0d, 0x98, 0x7f, 0xda, 0x01, 0xe8, 0x73, 0xcf, 0xae, 0x00, 0x48, 0x8b, 0xf0,
        0x48, 0x89, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc0, 0x74, 0x18, 0x4c, 0x89, 0x60,
        0x08, 0x48, 0x8d, 0x05, 0x58, 0x6f, 0x41, 0x01, 0x48, 0x89, 0x06, 0x44, 0x89, 0x66, 0x10, 0x4c,
        0x89, 0x66, 0x18, 0xeb, 0x03, 0x49, 0x8b, 0xf4, 0x48, 0x8b, 0xd6, 0x48, 0x8b, 0xcd, 0xe8, 0x6d,
        0xc6, 0x01, 0x00, 0x48, 0x83, 0xc6, 0x10, 0x48, 0x8b, 0xc6, 0x74, 0x11, 0x41, 0x8b, 0x0e, 0x90,
        0x39, 0x08, 0x74, 0x72, 0x48, 0x8b, 0x40, 0x08, 0x48, 0x85, 0xc0, 0x75, 0xf3, 0x41, 0x8b, 0x06,
        0x85, 0xc0, 0x74, 0x62, 0x44, 0x39, 0x26, 0x74, 0x5b, 0x83, 0x3d, 0xb8, 0x83, 0xda, 0x01, 0x02,
        0x74, 0x13, 0x48, 0x8d, 0x15, 0xaf, 0x83, 0xda, 0x01, 0x48, 0x8d, 0x0d, 0x20, 0x7f, 0xda, 0x01,
        0xe8, 0x6b, 0xd3, 0xae, 0x00, 0x45, 0x33, 0xc9, 0x45, 0x33, 0xc0, 0x41, 0x8d, 0x51, 0x10, 0x48,
        0x8d, 0x0d, 0x0a, 0x7f, 0xda, 0x01, 0xe8, 0xe5, 0xce, 0xae, 0x00, 0x48, 0x8b, 0xd0, 0x48, 0x89,
        0x44, 0x24, 0x78, 0x48, 0x85, 0xc0, 0x74, 0x0a, 0x8b, 0x0e, 0x89, 0x08, 0x4c, 0x89, 0x60, 0x08,
        0xeb, 0x03, 0x49, 0x8b, 0xd4, 0x48, 0x8b, 0x46, 0x08, 0x48, 0x89, 0x42, 0x08, 0x48, 0x89, 0x56,
        0x08, 0x41, 0x8b, 0x06, 0x89, 0x06, 0x48, 0x85, 0xdb, 0x74, 0x09, 0x48, 0x8b, 0xcb, 0xe8, 0xed,
        0x21, 0xaf, 0x00, 0x90, 0x41, 0x89, 0x3f, 0x48, 0x83, 0xc4, 0x30, 0x41, 0x5f, 0x41, 0x5e, 0x41,
        0x5c, 0x5f, 0x5e, 0x5d, 0x5b, 0xc3,
    };
    static_assert(sizeof(kAddChild_1_5_97) == 0x1A6);

    // Portable fixture 2: SkyrimSE.exe AE 1.6.1170 AddChild @ RVA 0x1603B0 (AE ID 11749)
    const std::uint8_t kAddChild_1_6_1170[] = {
        0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48,
        0xc7, 0x44, 0x24, 0x20, 0xfe, 0xff, 0xff, 0xff, 0x4c, 0x8b, 0xf2, 0x48, 0x8b, 0xe9, 0x44, 0x8b,
        0x05, 0xa3, 0x04, 0x49, 0x03, 0x65, 0x48, 0x8b, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0xb9, 0x68,
        0x07, 0x00, 0x00, 0x4e, 0x8b, 0x3c, 0xc0, 0x4c, 0x03, 0xf9, 0x41, 0x8b, 0x3f, 0x89, 0x7c, 0x24,
        0x70, 0x41, 0xc7, 0x07, 0x61, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x5d, 0x18, 0x48, 0x89, 0x5c, 0x24,
        0x78, 0x48, 0x8b, 0xcb, 0xe8, 0x37, 0x8d, 0xb6, 0x00, 0x90, 0x41, 0x83, 0x3e, 0x00, 0x0f, 0x84,
        0x02, 0x01, 0x00, 0x00, 0xba, 0x37, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xcd, 0xe8, 0x2f, 0x8e, 0x01,
        0x00, 0x48, 0x8b, 0xf0, 0x45, 0x33, 0xe4, 0x48, 0x85, 0xc0, 0x75, 0x68, 0x83, 0x3d, 0x9d, 0x0d,
        0x49, 0x03, 0x02, 0x74, 0x13, 0x48, 0x8d, 0x15, 0x94, 0x0d, 0x49, 0x03, 0x48, 0x8d, 0x0d, 0x9d,
        0x0d, 0x49, 0x03, 0xe8, 0x38, 0x42, 0xb6, 0x00, 0x45, 0x33, 0xc9, 0x45, 0x33, 0xc0, 0x41, 0x8d,
        0x51, 0x20, 0x48, 0x8d, 0x0d, 0x87, 0x0d, 0x49, 0x03, 0xe8, 0x62, 0x3c, 0xb6, 0x00, 0x48, 0x8b,
        0xf0, 0x48, 0x89, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc0, 0x74, 0x18, 0x4c, 0x89,
        0x60, 0x08, 0x48, 0x8d, 0x05, 0x97, 0x06, 0x61, 0x01, 0x48, 0x89, 0x06, 0x44, 0x89, 0x66, 0x10,
        0x4c, 0x89, 0x66, 0x18, 0xeb, 0x03, 0x49, 0x8b, 0xf4, 0x48, 0x8b, 0xd6, 0x48, 0x8b, 0xcd, 0xe8,
        0x4c, 0x86, 0x01, 0x00, 0x48, 0x83, 0xc6, 0x10, 0x48, 0x8b, 0xc6, 0x74, 0x10, 0x41, 0x8b, 0x0e,
        0x39, 0x08, 0x74, 0x72, 0x48, 0x8b, 0x40, 0x08, 0x48, 0x85, 0xc0, 0x75, 0xf3, 0x41, 0x8b, 0x06,
        0x85, 0xc0, 0x74, 0x62, 0x44, 0x39, 0x26, 0x74, 0x5b, 0x83, 0x3d, 0x10, 0x0d, 0x49, 0x03, 0x02,
        0x74, 0x13, 0x48, 0x8d, 0x15, 0x07, 0x0d, 0x49, 0x03, 0x48, 0x8d, 0x0d, 0x10, 0x0d, 0x49, 0x03,
        0xe8, 0xab, 0x41, 0xb6, 0x00, 0x45, 0x33, 0xc9, 0x45, 0x33, 0xc0, 0x41, 0x8d, 0x51, 0x10, 0x48,
        0x8d, 0x0d, 0xfa, 0x0c, 0x49, 0x03, 0xe8, 0xd5, 0x3b, 0xb6, 0x00, 0x48, 0x8b, 0xd0, 0x48, 0x89,
        0x44, 0x24, 0x78, 0x48, 0x85, 0xc0, 0x74, 0x0a, 0x8b, 0x0e, 0x89, 0x08, 0x4c, 0x89, 0x60, 0x08,
        0xeb, 0x03, 0x49, 0x8b, 0xd4, 0x48, 0x8b, 0x46, 0x08, 0x48, 0x89, 0x42, 0x08, 0x48, 0x89, 0x56,
        0x08, 0x41, 0x8b, 0x06, 0x89, 0x06, 0x48, 0x85, 0xdb, 0x74, 0x09, 0x48, 0x8b, 0xcb, 0xe8, 0x6d,
        0x8e, 0xb6, 0x00, 0x90, 0x41, 0x89, 0x3f, 0x48, 0x83, 0xc4, 0x30, 0x41, 0x5f, 0x41, 0x5e, 0x41,
        0x5c, 0x5f, 0x5e, 0x5d, 0x5b, 0xc3,
    };
    static_assert(sizeof(kAddChild_1_6_1170) == 0x186);

    // Portable fixture 3: SkyrimSE.exe AE 1.7.104 AddChild @ RVA 0x165940
    const std::uint8_t kAddChild_1_7_104[] = {
        0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48,
        0xc7, 0x44, 0x24, 0x20, 0xfe, 0xff, 0xff, 0xff, 0x4c, 0x8b, 0xf2, 0x48, 0x8b, 0xe9, 0x44, 0x8b,
        0x05, 0x13, 0x49, 0x53, 0x03, 0x65, 0x48, 0x8b, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0xb9, 0x68,
        0x07, 0x00, 0x00, 0x4e, 0x8b, 0x3c, 0xc0, 0x4c, 0x03, 0xf9, 0x41, 0x8b, 0x3f, 0x89, 0x7c, 0x24,
        0x70, 0x41, 0xc7, 0x07, 0x61, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x5d, 0x18, 0x48, 0x89, 0x5c, 0x24,
        0x78, 0x48, 0x8b, 0xcb, 0xe8, 0x37, 0xd9, 0xb7, 0x00, 0x90, 0x41, 0x83, 0x3e, 0x00, 0x0f, 0x84,
        0x02, 0x01, 0x00, 0x00, 0xba, 0x37, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xcd, 0xe8, 0x8f, 0x8e, 0x01,
        0x00, 0x48, 0x8b, 0xf0, 0x45, 0x33, 0xe4, 0x48, 0x85, 0xc0, 0x75, 0x68, 0x83, 0x3d, 0xd5, 0x52,
        0x53, 0x03, 0x02, 0x74, 0x13, 0x48, 0x8d, 0x15, 0xcc, 0x52, 0x53, 0x03, 0x48, 0x8d, 0x0d, 0x3d,
        0x4e, 0x53, 0x03, 0xe8, 0x38, 0x8e, 0xb7, 0x00, 0x45, 0x33, 0xc9, 0x45, 0x33, 0xc0, 0x41, 0x8d,
        0x51, 0x20, 0x48, 0x8d, 0x0d, 0x27, 0x4e, 0x53, 0x03, 0xe8, 0x62, 0x88, 0xb7, 0x00, 0x48, 0x8b,
        0xf0, 0x48, 0x89, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00, 0x48, 0x85, 0xc0, 0x74, 0x18, 0x4c, 0x89,
        0x60, 0x08, 0x48, 0x8d, 0x05, 0xaf, 0x43, 0x68, 0x01, 0x48, 0x89, 0x06, 0x44, 0x89, 0x66, 0x10,
        0x4c, 0x89, 0x66, 0x18, 0xeb, 0x03, 0x49, 0x8b, 0xf4, 0x48, 0x8b, 0xd6, 0x48, 0x8b, 0xcd, 0xe8,
        0xbc, 0x86, 0x01, 0x00, 0x48, 0x83, 0xc6, 0x10, 0x48, 0x8b, 0xc6, 0x74, 0x10, 0x41, 0x8b, 0x0e,
        0x39, 0x08, 0x74, 0x72, 0x48, 0x8b, 0x40, 0x08, 0x48, 0x85, 0xc0, 0x75, 0xf3, 0x41, 0x8b, 0x06,
        0x85, 0xc0, 0x74, 0x62, 0x44, 0x39, 0x26, 0x74, 0x5b, 0x83, 0x3d, 0x48, 0x52, 0x53, 0x03, 0x02,
        0x74, 0x13, 0x48, 0x8d, 0x15, 0x3f, 0x52, 0x53, 0x03, 0x48, 0x8d, 0x0d, 0xb0, 0x4d, 0x53, 0x03,
        0xe8, 0xab, 0x8d, 0xb7, 0x00, 0x45, 0x33, 0xc9, 0x45, 0x33, 0xc0, 0x41, 0x8d, 0x51, 0x10, 0x48,
        0x8d, 0x0d, 0x9a, 0x4d, 0x53, 0x03, 0xe8, 0xd5, 0x87, 0xb7, 0x00, 0x48, 0x8b, 0xd0, 0x48, 0x89,
        0x44, 0x24, 0x78, 0x48, 0x85, 0xc0, 0x74, 0x0a, 0x8b, 0x0e, 0x89, 0x08, 0x4c, 0x89, 0x60, 0x08,
        0xeb, 0x03, 0x49, 0x8b, 0xd4, 0x48, 0x8b, 0x46, 0x08, 0x48, 0x89, 0x42, 0x08, 0x48, 0x89, 0x56,
        0x08, 0x41, 0x8b, 0x06, 0x89, 0x06, 0x48, 0x85, 0xdb, 0x74, 0x09, 0x48, 0x8b, 0xcb, 0xe8, 0x6d,
        0xda, 0xb7, 0x00, 0x90, 0x41, 0x89, 0x3f, 0x48, 0x83, 0xc4, 0x30, 0x41, 0x5f, 0x41, 0x5e, 0x41,
        0x5c, 0x5f, 0x5e, 0x5d, 0x5b, 0xc3,
    };
    static_assert(sizeof(kAddChild_1_7_104) == 0x186);

    void WriteRelCall(std::vector<std::uint8_t>& text, std::uintptr_t textRva, std::size_t off, std::uintptr_t targetRva)
    {
        text[off] = 0xE8;
        const auto rel = static_cast<std::int32_t>(static_cast<std::intptr_t>(targetRva) - static_cast<std::intptr_t>(textRva + off + 5));
        std::memcpy(text.data() + off + 1, &rel, 4);
    }

    void TestPortableBodyFixturesAndNegativeCases()
    {
        // 1. SE 1.5.97 portable fixture
        {
            const auto m = plo::epi::VerifyAddChildFunctionBody(kAddChild_1_5_97, sizeof(kAddChild_1_5_97), 0x115220);
            EXPECT(m.found);
            EXPECT(m.addChildLen == 0x1A6);
            EXPECT(m.addChildHash == 0x460169590BC44C40ull);
            EXPECT(m.listLockOffset == 0x10);
            EXPECT(m.headOffset == 0x10);
            EXPECT(m.lockWriteRva == 0xC07350);
            EXPECT(m.getByTypeRva == 0x107480);
            EXPECT(m.unlockWriteRva == 0xC075A0);
        }

        // 2. AE 1.6.1170 portable fixture
        {
            const auto m = plo::epi::VerifyAddChildFunctionBody(kAddChild_1_6_1170, sizeof(kAddChild_1_6_1170), 0x1603B0);
            EXPECT(m.found);
            EXPECT(m.addChildLen == 0x186);
            EXPECT(m.addChildHash == 0x5E677147BC01E125ull);
            EXPECT(m.listLockOffset == 0x18);
            EXPECT(m.headOffset == 0x10);
            EXPECT(m.lockWriteRva == 0xCC9140);
            EXPECT(m.getByTypeRva == 0x179250);
            EXPECT(m.unlockWriteRva == 0xCC9390);
        }

        // 3. AE 1.7.104 portable fixture
        {
            const auto m = plo::epi::VerifyAddChildFunctionBody(kAddChild_1_7_104, sizeof(kAddChild_1_7_104), 0x165940);
            EXPECT(m.found);
            EXPECT(m.addChildLen == 0x186);
            EXPECT(m.addChildHash == 0xBAB1915597D6BEDBull);
            EXPECT(m.listLockOffset == 0x18);
            EXPECT(m.headOffset == 0x10);
            EXPECT(m.lockWriteRva == 0xCE32D0);
            EXPECT(m.getByTypeRva == 0x17E840);
            EXPECT(m.unlockWriteRva == 0xCE3520);
        }

        // Negative cases: wrong ExtraDataType, wrong lock offset, altered old-handle copy, altered insert link
        std::vector<std::uint8_t> mutated(std::begin(kAddChild_1_6_1170), std::end(kAddChild_1_6_1170));
        mutated[0x65] = 0x52;
        EXPECT(!plo::epi::VerifyAddChildFunctionBody(mutated.data(), mutated.size(), 0x1603B0).found);

        mutated.assign(std::begin(kAddChild_1_6_1170), std::end(kAddChild_1_6_1170));
        mutated[0x4B] = 0x20;
        EXPECT(!plo::epi::VerifyAddChildFunctionBody(mutated.data(), mutated.size(), 0x1603B0).found);

        // Alter `mov ecx, [rsi]` (0x8B 0x0E) old-head-handle copy right before link sequence
        mutated.assign(std::begin(kAddChild_1_6_1170), std::end(kAddChild_1_6_1170));
        EXPECT(mutated[0x148] == 0x8B && mutated[0x149] == 0x0E);
        mutated[0x148] = 0x90;
        EXPECT(!plo::epi::VerifyAddChildFunctionBody(mutated.data(), mutated.size(), 0x1603B0).found);

        mutated.assign(std::begin(kAddChild_1_6_1170), std::end(kAddChild_1_6_1170));
        mutated[0x15E] ^= 0x01;
        EXPECT(!plo::epi::VerifyAddChildFunctionBody(mutated.data(), mutated.size(), 0x1603B0).found);

        // Synthetic .text with .pdata: verify genuine Caller 1 & Caller 2 accepted AND stray mid-instruction E8 ignored!
        constexpr std::uintptr_t kTextRva = 0x1000;
        constexpr std::size_t kTextSize = 0xD00000;
        std::vector<std::uint8_t> synth(kTextSize, 0xCC);
        const std::size_t fnOff = 0x1603B0 - kTextRva;
        std::memcpy(synth.data() + fnOff, kAddChild_1_6_1170, sizeof(kAddChild_1_6_1170));

        // Caller 1 pattern: 48 8D 4B 70 48 8D 55 D8 E8 <rel>
        const std::size_t c1Off = 0x1585FB - kTextRva;
        const std::uint8_t c1Pre[] = { 0x48, 0x8D, 0x4B, 0x70, 0x48, 0x8D, 0x55, 0xD8 };
        std::memcpy(synth.data() + c1Off - sizeof(c1Pre), c1Pre, sizeof(c1Pre));
        WriteRelCall(synth, kTextRva, c1Off, 0x1603B0);

        // Caller 2 pattern: 48 8B D0 48 8D 4E 70 E8 <rel>
        const std::size_t c2Off = 0x2C5B9C - kTextRva;
        const std::uint8_t c2Pre[] = { 0x48, 0x8B, 0xD0, 0x48, 0x8D, 0x4E, 0x70 };
        std::memcpy(synth.data() + c2Off - sizeof(c2Pre), c2Pre, sizeof(c2Pre));
        WriteRelCall(synth, kTextRva, c2Off, 0x1603B0);

        // Bogus mid-instruction E8 inside .pdata (no caller context) -> MUST be ignored, NOT patched!
        const std::size_t bogusOff = 0x300100 - kTextRva;
        WriteRelCall(synth, kTextRva, bogusOff, 0x1603B0);

        std::vector<plo::pe::RuntimeFuncRange> pdata = {
            { 0x1580C0, 0x159000 },
            { 0x1603B0, 0x1603B0 + sizeof(kAddChild_1_6_1170) },
            { 0x2C59D0, 0x2C6000 },
            { 0x300000, 0x300200 },
        };

        const auto sm = plo::epi::FindAndVerifyAddChild(synth.data(), kTextRva, synth.size(), &pdata);
        EXPECT(sm.found);
        EXPECT(sm.callSiteRvas.size() == 2);
        EXPECT(sm.callSiteRvas[0] == 0x1585FB);
        EXPECT(sm.callSiteRvas[1] == 0x2C5B9C);
        EXPECT(sm.tailJumpCount == 0);
        EXPECT(sm.ignoredNonCallerHits == 1);

        // Negative .pdata body bound: truncating AddChild's .pdata range before its epilogue must reject it
        {
            auto truncPdata = pdata;
            truncPdata[1].endRva -= 8;
            EXPECT(!plo::epi::FindAndVerifyAddChild(synth.data(), kTextRva, synth.size(), &truncPdata).found);
        }

        // Negative .pdata caller bound: caller 1's .pdata starting only 2 bytes before E8 must reject caller context
        {
            auto tightCallerPdata = pdata;
            tightCallerPdata[0].beginRva = 0x1585FB - 2;
            EXPECT(!plo::epi::FindAndVerifyAddChild(synth.data(), kTextRva, synth.size(), &tightCallerPdata).found);
        }

        // E9 tail-jump inside a .pdata function MUST increment tailJumpCount even without caller-context prefix
        {
            auto synthTail = synth;
            const std::size_t jmpOff = 0x300120 - kTextRva;
            synthTail[jmpOff] = 0xE9;
            const auto rel = static_cast<std::int32_t>(
                static_cast<std::intptr_t>(0x1603B0) - static_cast<std::intptr_t>(kTextRva + jmpOff + 5));
            std::memcpy(synthTail.data() + jmpOff + 1, &rel, 4);
            const auto tm = plo::epi::FindAndVerifyAddChild(synthTail.data(), kTextRva, synthTail.size(), &pdata);
            EXPECT(tm.found);
            EXPECT(tm.tailJumpCount == 1);
        }
    }

    void TestStdioImportClassifier()
    {
        auto makeScan = [](const char* dll, const std::vector<const char*>& names) {
            plo::pe::ImportScanResult scan;
            scan.ok = true;
            for (const char* nm : names) {
                scan.entries.push_back({ dll, nm, nullptr, 0 });
            }
            return scan;
        };

        // Real 34-import list from SkyrimSE 1.5.97
        const auto scan1597 = makeScan("api-ms-win-crt-stdio-l1-1-0.dll", {
            "__stdio_common_vsnprintf_s", "_getcwd", "__stdio_common_vsprintf_s", "feof", "_set_fmode",
            "fwrite", "fflush", "ftell", "fseek", "fread", "fopen", "fopen_s", "fclose", "__p__commode",
            "__stdio_common_vfprintf", "__acrt_iob_func", "__stdio_common_vswscanf", "__stdio_common_vsprintf_p",
            "__stdio_common_vfscanf", "__stdio_common_vfprintf_p", "__stdio_common_vfprintf_s",
            "__stdio_common_vswprintf_p", "__stdio_common_vsnwprintf_s", "__stdio_common_vswprintf_s",
            "__stdio_common_vfwscanf", "fgets", "__stdio_common_vfwprintf", "__stdio_common_vfwprintf_s",
            "__stdio_common_vfwprintf_p", "__stdio_common_vsprintf", "_wfopen_s", "__stdio_common_vswprintf",
            "rewind", "__stdio_common_vsscanf"
        });
        const auto v1597 = plo::pfm::ValidateStdioImports(scan1597);
        EXPECT(v1597.ok);
        EXPECT(v1597.hookable.size() == 20);
        EXPECT(v1597.allowlistedCount == 14);

        // Real 42-import list from SkyrimSE 1.6.1170 and 1.7.104
        const auto scanAE = makeScan("api-ms-win-crt-stdio-l1-1-0.dll", {
            "fopen_s", "__stdio_common_vsprintf_s", "__stdio_common_vsprintf", "__stdio_common_vfwprintf",
            "__stdio_common_vfwprintf_s", "__stdio_common_vfwprintf_p", "__stdio_common_vfwscanf", "fgets",
            "__stdio_common_vswprintf_s", "__stdio_common_vsnwprintf_s", "__stdio_common_vsscanf",
            "__acrt_iob_func", "__stdio_common_vswscanf", "__stdio_common_vfprintf",
            "__stdio_common_vswprintf", "__stdio_common_vswprintf_p", "rewind", "_wfopen_s", "fflush",
            "_get_stream_buffer_pointers", "__p__commode", "_set_fmode", "fgetc", "fgetpos", "fputc",
            "fread", "__stdio_common_vsnprintf_s", "fsetpos", "_fseeki64", "fwrite", "setvbuf", "ungetc",
            "__stdio_common_vfprintf_s", "__stdio_common_vfprintf_p", "fopen", "fseek", "feof", "ftell",
            "_getcwd", "__stdio_common_vfscanf", "__stdio_common_vsprintf_p", "fclose"
        });
        const auto vAE = plo::pfm::ValidateStdioImports(scanAE);
        EXPECT(vAE.ok);
        EXPECT(vAE.hookable.size() == 28);
        EXPECT(vAE.allowlistedCount == 14);

        // _fcloseall must be classified as Hooked (NOT AllowedNonStream!)
        EXPECT(plo::pfm::ClassifyImport("api-ms-win-crt-stdio-l1-1-0.dll", "_fcloseall") == plo::pfm::ImportClass::Hooked);
        // Unhandled stream-taking API in api-set or direct ucrtbase must be rejected as UnknownRisk
        EXPECT(plo::pfm::ClassifyImport("api-ms-win-crt-stdio-l1-1-0.dll", "tmpfile_s") == plo::pfm::ImportClass::UnknownRisk);
        EXPECT(plo::pfm::ClassifyImport("ucrtbase.dll", "tmpfile") == plo::pfm::ImportClass::UnknownRisk);
        EXPECT(plo::pfm::ClassifyImport("ucrtbase.dll", "_getc_nolock") == plo::pfm::ImportClass::UnknownRisk);
        EXPECT(plo::pfm::ClassifyImport("ucrtbase.dll", "_getwc_nolock") == plo::pfm::ImportClass::UnknownRisk);
        // Non-stdio direct ucrtbase import (malloc) is ignored cleanly
        EXPECT(plo::pfm::ClassifyImport("ucrtbase.dll", "malloc") == plo::pfm::ImportClass::Ignore);

        // Missing OFT, ordinal, delay-load flags must cause refusal
        auto badScan = scanAE;
        badScan.hasMissingOftStdio = true;
        EXPECT(!plo::pfm::ValidateStdioImports(badScan).ok);
        badScan = scanAE;
        badScan.hasOrdinalStdio = true;
        EXPECT(!plo::pfm::ValidateStdioImports(badScan).ok);
        badScan = scanAE;
        badScan.hasDelayLoadStdio = true;
        EXPECT(!plo::pfm::ValidateStdioImports(badScan).ok);
    }

    std::vector<std::uint8_t> LoadPeVirtualImage(const std::filesystem::path& path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) return {};
        std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (raw.size() < sizeof(IMAGE_DOS_HEADER)) return {};
        const auto* nt = plo::pe::GetNtHeaders(raw.data());
        if (!nt) return {};
        std::vector<std::uint8_t> img(nt->OptionalHeader.SizeOfImage, 0);
        const std::size_t hdrSize = nt->OptionalHeader.SizeOfHeaders < raw.size() ? nt->OptionalHeader.SizeOfHeaders : raw.size();
        std::memcpy(img.data(), raw.data(), hdrSize);
        const auto* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if (sec->SizeOfRawData == 0 || sec->PointerToRawData >= raw.size()) continue;
            const std::size_t copyLen =
                (sec->PointerToRawData + sec->SizeOfRawData <= raw.size()) ? sec->SizeOfRawData : (raw.size() - sec->PointerToRawData);
            if (sec->VirtualAddress + copyLen <= img.size()) {
                std::memcpy(img.data() + sec->VirtualAddress, raw.data() + sec->PointerToRawData, copyLen);
            }
        }
        return img;
    }

    struct V21Expected
    {
        std::uintptr_t aeCompare = 0;
        std::uintptr_t aeEffGetName = 0;
        std::uintptr_t aeNameGetCStr = 0;
        std::uintptr_t regLookup = 0;
        std::uintptr_t regCallSite = 0;
        bool expectAeOnlyModules = false;
        std::uintptr_t inlinedLoopStart = 0;
        std::uintptr_t inlinedLoopEnd = 0;
        std::uintptr_t arr718IdxSite = 0;
        std::uintptr_t arr718Col = 0;
        std::uintptr_t arr718LoadFiles = 0;
        std::uintptr_t allFormsPtr = 0;
        std::uintptr_t allFormsGrow = 0;
        std::uintptr_t ioVtable = 0;
        std::uintptr_t ioMgrPtr = 0;
        std::uintptr_t ioClear = 0;
        std::uintptr_t ioGetNext = 0;
    };

    void VerifyAllMatchersOnImage(
        const char* label,
        const plo::match::PeImageView& view,
        std::uintptr_t expAddChild,
        std::size_t expLockOff,
        std::uintptr_t expCall0,
        std::uintptr_t expCall1,
        std::uintptr_t expSpLookupCI,
        std::uintptr_t expSpLookupCS,
        std::uintptr_t expSpReleaseFree,
        std::uintptr_t expAudioSink,
        std::size_t expAudioStreamRefOff,
        std::uintptr_t expCheckMasters,
        std::uintptr_t expAddFiles,
        std::uintptr_t expLookupMod,
        std::uintptr_t expResolveMasters,
        std::uintptr_t expSlInternAppend,
        std::uintptr_t expLargeRefRemove,
        std::uintptr_t expLargeRefClear,
        std::uintptr_t expIniGetSetting,
        const V21Expected& v21)
    {
        const auto m = plo::epi::FindAndVerifyAddChild(
            view.text.data, view.text.rva, view.text.size, &view.pdata);
        EXPECT(m.found);
        EXPECT(m.addChildRva == expAddChild);
        EXPECT(m.listLockOffset == expLockOff);
        EXPECT(m.tailJumpCount == 0);
        EXPECT(m.callSiteRvas.size() == 2);
        if (m.callSiteRvas.size() == 2) {
            EXPECT(m.callSiteRvas[0] == expCall0);
            EXPECT(m.callSiteRvas[1] == expCall1);
        }

        const auto sp = plo::strpool::FindAndVerifyStringPool(view);
        EXPECT(sp.found);
        EXPECT(sp.lookupCIRva == expSpLookupCI);
        EXPECT(sp.lookupCSRva == expSpLookupCS);
        EXPECT(sp.releaseFreeCallSiteRva == expSpReleaseFree);

        const auto af = plo::audio::FindAndVerifyAudioFileFound(view);
        EXPECT(af.found);
        EXPECT(af.sinkRva == expAudioSink);
        EXPECT(af.streamRefCountOffset == expAudioStreamRefOff);

        const auto ml = plo::modlist::FindAndVerifyModList(view);
        EXPECT(ml.foundCheckMasters && ml.checkMastersRva == expCheckMasters);
        EXPECT(ml.foundAddFiles && ml.addFilesRva == expAddFiles);
        EXPECT(ml.foundLookupMod && ml.lookupModRva == expLookupMod);
        EXPECT(ml.foundResolveMasters && ml.resolveMastersRva == expResolveMasters);

        const auto sl = plo::sourcelist::FindAndVerifySourceList(view);
        EXPECT(sl.found && sl.internAppendRva == expSlInternAppend);

        const auto lr = plo::largeref::FindAndVerifyLargeRef(view);
        EXPECT(lr.found && lr.removeRva == expLargeRefRemove && lr.clearRva == expLargeRefClear);

        const auto ini = plo::iniset::FindAndVerifyIniGetSetting(view);
        EXPECT(ini.found && ini.getSettingRva == expIniGetSetting);

        // ---- v2.1.0 structural matchers ----
        const auto ae = plo::aecmp::FindAndVerifyActiveEffectCompare(view);
        EXPECT(ae.found);
        EXPECT(ae.compareRva == v21.aeCompare);
        EXPECT(ae.effGetNameObjRva == v21.aeEffGetName);
        EXPECT(ae.nameObjGetCStrRva == v21.aeNameGetCStr);

        const auto reg = plo::regionlist::FindAndVerifyRegionListLookup(view);
        EXPECT(reg.found);
        EXPECT(reg.lookupRva == v21.regLookup);
        EXPECT(reg.callSiteRva == v21.regCallSite);

        const auto iml = plo::inlinedmod::FindAndVerifyInlinedModLookup(view);
        const auto fb = plo::formbatch::FindAndVerifyFormArrayBatch(view);
        const auto afp = plo::allforms::FindAndVerifyAllFormsPresize(view);
        const auto io = plo::iomgr::FindAndVerifyIoManagerFastMap(view);

        if (v21.expectAeOnlyModules) {
            EXPECT(iml.found && iml.loopStartRva == v21.inlinedLoopStart && iml.loopEndRva == v21.inlinedLoopEnd);
            EXPECT(fb.found && fb.idxSiteRva == v21.arr718IdxSite &&
                   fb.constructObjListRva == v21.arr718Col && fb.loadFilesRva == v21.arr718LoadFiles);
            EXPECT(afp.found && afp.loadFilesRva == v21.arr718LoadFiles &&
                   afp.allFormsPtrRva == v21.allFormsPtr && afp.allFormsGrowRva == v21.allFormsGrow);
            EXPECT(io.found && io.vtableRva == v21.ioVtable && io.ioMgrPtrRva == v21.ioMgrPtr &&
                   io.clearRva == v21.ioClear && io.getNextRva == v21.ioGetNext);
        } else {
            // SE 1.5.97 must cleanly fail closed on AE-only modules rather than mis-matching!
            EXPECT(!iml.found);
            EXPECT(!fb.found);
            EXPECT(!afp.found);
            EXPECT(!io.found);
        }

        std::cout << "test_binary_matcher: verified ALL 13 structural matchers on real " << label
                  << " (AddChild +0x" << std::hex << m.addChildRva
                  << ", AeCmp +0x" << ae.compareRva
                  << ", Region +0x" << reg.lookupRva
                  << ", InlMod +0x" << iml.loopStartRva
                  << ", Arr718 +0x" << fb.idxSiteRva
                  << ", AllFormsGrow +0x" << afp.allFormsGrowRva
                  << ", IoMgrVT +0x" << io.vtableRva << std::dec << ")\n";
    }

    // Loads unpacked Ghidra section dumps (.text, .rdata, .pdata) when PLO_TEST_DUMP_DIR_161170 is set.
    bool LoadSectionDumpDir161170(const std::filesystem::path& dir, std::vector<std::uint8_t>& img, plo::match::PeImageView& view)
    {
        auto readBin = [](const std::filesystem::path& p) -> std::vector<std::uint8_t> {
            std::ifstream f(p, std::ios::binary);
            if (!f) return {};
            return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        };
        const auto text = readBin(dir / "sky1170_text.bin");
        const auto rdata = readBin(dir / "sky1170_rdata.bin");
        const auto pdataRaw = readBin(dir / "sky1170_pdata.bin");
        if (text.empty() || rdata.empty() || pdataRaw.empty()) return false;

        constexpr std::uintptr_t kTextRva = 0x1000;
        constexpr std::uintptr_t kRdataRva = 0x174F000;
        img.assign(kRdataRva + rdata.size(), 0);
        std::memcpy(img.data() + kTextRva, text.data(), text.size());
        std::memcpy(img.data() + kRdataRva, rdata.data(), rdata.size());

        view = {};
        view.imageBase = img.data();
        view.text = { img.data() + kTextRva, kTextRva, text.size() };
        view.rdata = { img.data() + kRdataRva, kRdataRva, rdata.size() };
        const std::size_t cnt = pdataRaw.size() / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);
        const auto* tbl = reinterpret_cast<const IMAGE_RUNTIME_FUNCTION_ENTRY*>(pdataRaw.data());
        view.pdata.reserve(cnt);
        for (std::size_t i = 0; i < cnt; ++i) {
            if (tbl[i].BeginAddress < tbl[i].EndAddress) {
                view.pdata.push_back({ tbl[i].BeginAddress, tbl[i].EndAddress });
            }
        }
        return true;
    }

    void TestLocalRealBinariesIfPresent()
    {
        struct Target
        {
            const char* label;
            const wchar_t* envVar;
            std::uintptr_t addChildRva;
            std::size_t lockOff;
            std::uintptr_t call0;
            std::uintptr_t call1;
            std::size_t hookableStdio;
            std::uintptr_t spLookupCI;
            std::uintptr_t spLookupCS;
            std::uintptr_t spReleaseFree;
            std::uintptr_t audioSink;
            std::size_t audioStreamRefOff;
            std::uintptr_t checkMasters;
            std::uintptr_t addFiles;
            std::uintptr_t lookupMod;
            std::uintptr_t resolveMasters;
            std::uintptr_t slInternAppend;
            std::uintptr_t largeRefRemove;
            std::uintptr_t largeRefClear;
            std::uintptr_t iniGetSetting;
            V21Expected v21;
        };
        const Target targets[] = {
            {
                "SE 1.5.97", L"PLO_TEST_EXE_1597",
                0x115220, 0x10, 0x10BC92, 0x2708D2, 20,
                0xC2A590, 0xC29090, 0xC29F5C, 0x4F6910, 0x0C,
                0x17C390, 0x16DBB0, 0x16D1B0, 0x17BA60,
                0x190ED0, 0x2397A0, 0x239830, 0x3104D0,
                { 0x53F5F0, 0x0F85E0, 0x1BAEA0, 0x2029C0, 0x10AE80, false },
            },
            {
                "AE 1.6.1170", L"PLO_TEST_EXE_161170",
                0x1603B0, 0x18, 0x1585FB, 0x2C5B9C, 30,
                0xCEE1F0, 0xCECA70, 0xCEDB0C, 0x552060, 0x10,
                0x1C6D40, 0x1B8C00, 0x1B8180, 0x1C6430,
                0x1DCAB0, 0x28B310, 0x28B380, 0x367270,
                {
                    0x5ADD70, 0x143480, 0x2078B0, 0x24FD30, 0x15759B, true,
                    0x1BA640, 0x1BA66B, 0x1BC5F1, 0x1BB6C0, 0x1B96E0,
                    0x20FBB88, 0x1E2670, 0x19CDBE8, 0x3275DF0, 0xE00610, 0xDFFC60,
                },
            },
            {
                "AE 1.7.104", L"PLO_TEST_EXE_17104",
                0x165940, 0x18, 0x15DB8B, 0x2CBA3C, 30,
                0xEB2BB0, 0xEB1430, 0xEB24CC, 0x559E30, 0x10,
                0x1CC400, 0x1BE1B0, 0x1BD730, 0x1CBAF0,
                0x1E2170, 0x290AE0, 0x290B50, 0x36D8E0,
                {
                    0x5BC8A0, 0x148A10, 0x20D100, 0x2555A0, 0x15CB2B, true,
                    0x1BFBF0, 0x1BFC1B, 0x1C1BA1, 0x1C0C70, 0x1BEC90,
                    0x21A3808, 0x1E7D30, 0x1A68FD8, 0x331F570, 0xFC59F0, 0xFC5040,
                },
            },
        };

        for (const auto& t : targets) {
            wchar_t pathBuf[32768]{};
            const DWORD len = GetEnvironmentVariableW(t.envVar, pathBuf, static_cast<DWORD>(std::size(pathBuf)));
            if (len == 0 || len >= std::size(pathBuf) || !std::filesystem::exists(pathBuf)) {
                std::cout << "test_binary_matcher: SKIPPED real image " << t.label
                          << " (set env var to SkyrimSE.exe path to enable)\n";
                continue;
            }
            std::vector<std::uint8_t> img = LoadPeVirtualImage(pathBuf);
            EXPECT(!img.empty());
            if (img.empty()) continue;

            plo::match::PeImageView view{};
            EXPECT(plo::match::BuildImageView(img.data(), view));
            EXPECT(view.text.data != nullptr && view.text.size > 0x1000000);
            EXPECT(!view.pdata.empty());

            VerifyAllMatchersOnImage(
                t.label, view,
                t.addChildRva, t.lockOff, t.call0, t.call1,
                t.spLookupCI, t.spLookupCS, t.spReleaseFree,
                t.audioSink, t.audioStreamRefOff,
                t.checkMasters, t.addFiles, t.lookupMod, t.resolveMasters,
                t.slInternAppend, t.largeRefRemove, t.largeRefClear, t.iniGetSetting,
                t.v21);

            // Install-order regression test: after AllFormsTablePresize detours LoadFiles prologue,
            // FormArray718BatchReverse MUST still match cleanly!
            if (t.v21.expectAeOnlyModules) {
                std::vector<std::uint8_t> afterAllFormsImg = img;
                afterAllFormsImg[t.v21.arr718LoadFiles] = 0xE9;
                plo::match::PeImageView afterView{};
                EXPECT(plo::match::BuildImageView(afterAllFormsImg.data(), afterView));
                const auto afAfter = plo::allforms::FindAndVerifyAllFormsPresize(afterView);
                EXPECT(!afAfter.found);
                EXPECT(afAfter.failReason != nullptr);
                EXPECT(plo::formbatch::FindAndVerifyFormArrayBatch(afterView).found);

                // Coexistence regression test: simulate SSE Engine Fixes FormCaching=true overwriting
                // ALL E8 call sites inside every AllForms (+0x08) user function (SetFormID / AddToAllForms)
                // to jump outside .text. AllFormsTablePresize MUST still resolve the exact AllForms::grow
                // via the TESForm TU fallback!
                std::vector<std::uint8_t> efImg = img;
                plo::match::PeImageView efView{};
                EXPECT(plo::match::BuildImageView(efImg.data(), efView));
                const auto afRefs = plo::match::FindRipRefs(
                    efView.text.data, efView.text.rva, efView.text.size, t.v21.allFormsPtr);
                std::size_t patchedCalls = 0;
                for (const std::uintptr_t refOp : afRefs) {
                    const std::size_t opOff = refOp - efView.text.rva;
                    const bool isPlus8 = (opOff >= 1 && opOff + 10 <= efView.text.size &&
                        efView.text.data[opOff - 1] == 0x48 &&
                        efView.text.data[opOff] == 0x8B &&
                        efView.text.data[opOff + 1] == 0x0D &&
                        efView.text.data[opOff + 6] == 0x48 &&
                        efView.text.data[opOff + 7] == 0x83 &&
                        efView.text.data[opOff + 8] == 0xC1 &&
                        efView.text.data[opOff + 9] == 0x08);
                    if (!isPlus8) continue;
                    const auto* fn = plo::pe::FindRuntimeFunction(efView.pdata, refOp);
                    if (!fn) continue;
                    const std::size_t fOff = fn->beginRva - efView.text.rva;
                    const std::size_t fLen = fn->endRva - fn->beginRva;
                    const auto calls = plo::match::CollectDirectCalls(
                        efView.text.data + fOff, fn->beginRva, fLen, efView.text.rva, efView.text.size, &efView.pdata);
                    for (const auto& c : calls) {
                        // Redirect every call in AllForms +8 users outside .text (EngineFixes SKSE trampoline)
                        const std::int32_t outOfTextDisp = 0x50000000;
                        std::memcpy(efImg.data() + c.siteRva + 1, &outOfTextDisp, 4);
                        ++patchedCalls;
                    }
                }
                EXPECT(patchedCalls >= 3);
                const auto afEf = plo::allforms::FindAndVerifyAllFormsPresize(efView);
                EXPECT(afEf.found);
                EXPECT(afEf.usedTuFallback);
                EXPECT(afEf.loadFilesRva == t.v21.arr718LoadFiles);
                EXPECT(afEf.allFormsPtrRva == t.v21.allFormsPtr);
                EXPECT(afEf.allFormsGrowRva == t.v21.allFormsGrow);

                // Negative test: if AllForms::grow itself is detoured, TU fallback MUST fail closed!
                efImg[t.v21.allFormsGrow] = 0xE9;
                const auto afBadGrow = plo::allforms::FindAndVerifyAllFormsPresize(efView);
                EXPECT(!afBadGrow.found);
                EXPECT(afBadGrow.failReason != nullptr);
            }

            // Negative regression tests: already-hooked prologues must cause clean rejection!
            {
                std::vector<std::uint8_t> patchedImg = img;
                patchedImg[t.spLookupCS] = 0xE9;
                patchedImg[t.v21.aeCompare] = 0xE9;
                if (t.v21.expectAeOnlyModules) {
                    patchedImg[t.v21.ioGetNext] = 0xE9;
                    patchedImg[t.v21.arr718LoadFiles] = 0xE9;
                }
                plo::match::PeImageView patchedView{};
                EXPECT(plo::match::BuildImageView(patchedImg.data(), patchedView));
                EXPECT(!plo::strpool::FindAndVerifyStringPool(patchedView).found);
                EXPECT(!plo::aecmp::FindAndVerifyActiveEffectCompare(patchedView).found);
                if (t.v21.expectAeOnlyModules) {
                    EXPECT(!plo::iomgr::FindAndVerifyIoManagerFastMap(patchedView).found);
                    EXPECT(!plo::allforms::FindAndVerifyAllFormsPresize(patchedView).found);
                }
            }

            const auto scan = plo::pe::ScanImports(img.data());
            const auto val = plo::pfm::ValidateStdioImports(scan);
            EXPECT(val.ok);
            EXPECT(val.hookable.size() == t.hookableStdio);
            bool hasRtDynCast = false;
            for (const auto& imp : scan.entries) {
                if (imp.funcName == "__RTDynamicCast") hasRtDynCast = true;
            }
            EXPECT(hasRtDynCast);
        }

        // Optional unpacked section-dump verification for AE 1.6.1170
        wchar_t dumpBuf[32768]{};
        const DWORD dlen = GetEnvironmentVariableW(L"PLO_TEST_DUMP_DIR_161170", dumpBuf, static_cast<DWORD>(std::size(dumpBuf)));
        if (dlen > 0 && dlen < std::size(dumpBuf) && std::filesystem::exists(dumpBuf)) {
            std::vector<std::uint8_t> img;
            plo::match::PeImageView view{};
            if (LoadSectionDumpDir161170(dumpBuf, img, view)) {
                const V21Expected v21_161170{
                    0x5ADD70, 0x143480, 0x2078B0, 0x24FD30, 0x15759B, true,
                    0x1BA640, 0x1BA66B, 0x1BC5F1, 0x1BB6C0, 0x1B96E0,
                    0x20FBB88, 0x1E2670, 0x19CDBE8, 0x3275DF0, 0xE00610, 0xDFFC60,
                };
                VerifyAllMatchersOnImage(
                    "AE 1.6.1170 (unpacked dump)", view,
                    0x1603B0, 0x18, 0x1585FB, 0x2C5B9C,
                    0xCEE1F0, 0xCECA70, 0xCEDB0C, 0x552060, 0x10,
                    0x1C6D40, 0x1B8C00, 0x1B8180, 0x1C6430,
                    0x1DCAB0, 0x28B310, 0x28B380, 0x367270,
                    v21_161170);

                // EngineFixes FormCaching coexistence test on AE 1.6.1170 unpacked dump:
                // Overwrite all 3 AllForms::insert call sites (0x1DDC10, 0x1DDC61, 0x1E160E)
                // and both RemoveAt call sites (0x1DDBB8, 0x1E15AC) with out-of-.text jumps.
                {
                    const std::uintptr_t efSites[] = { 0x1DDBB8, 0x1DDC10, 0x1DDC61, 0x1E15AC, 0x1E160E };
                    for (const std::uintptr_t site : efSites) {
                        EXPECT(img[site] == 0xE8);
                        const std::int32_t outOfTextDisp = 0x50000000;
                        std::memcpy(img.data() + site + 1, &outOfTextDisp, 4);
                    }
                    const auto afEf = plo::allforms::FindAndVerifyAllFormsPresize(view);
                    EXPECT(afEf.found);
                    EXPECT(afEf.usedTuFallback);
                    EXPECT(afEf.loadFilesRva == 0x1B96E0);
                    EXPECT(afEf.allFormsPtrRva == 0x20FBB88);
                    EXPECT(afEf.allFormsGrowRva == 0x1E2670);

                    img[0x1E2670] = 0xE9;
                    const auto afBad = plo::allforms::FindAndVerifyAllFormsPresize(view);
                    EXPECT(!afBad.found);
                    EXPECT(afBad.failReason != nullptr);
                }
            }
        }
    }
}  // namespace

int main()
{
    TestPortableBodyFixturesAndNegativeCases();
    TestStdioImportClassifier();
    TestLocalRealBinariesIfPresent();

    if (g_failures == 0) {
        std::cout << "test_binary_matcher: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_binary_matcher: " << g_failures << " FAILED\n";
    return 1;
}
