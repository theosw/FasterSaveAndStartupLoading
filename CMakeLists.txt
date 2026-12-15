cmake_minimum_required(VERSION 3.21)
project(FasterSaveAndStartupLoading VERSION 2.1.0 LANGUAGES CXX)

option(PLO_BUILD_STANDALONE "Also build standalone PluginFileMap.dll and EnableParentIndex.dll" OFF)
option(PLO_BUILD_TESTS "Build automated C++ unit & binary verification tests" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    # Static CRT (/MT) keeps the SKSE DLL completely self-contained with zero VC redistributable surprises.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

function(plo_apply_compiler_flags target)
    if(MSVC)
        target_compile_options(${target} PRIVATE
            /W4 /WX /permissive- /Zc:preprocessor /Zi
            $<$<CONFIG:Release>:/O2>
        )
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_link_options(${target} PRIVATE
            /DEBUG
            /PDBALTPATH:%_PDB%
            $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>
        )
    endif()
endfunction()

# ---- Reusable static core libraries (also linked directly by unit tests) ----
add_library(plo_pfm_core STATIC
    src/plugin_file_map/mapped_stream_table.cpp
)
target_include_directories(plo_pfm_core PUBLIC src)
plo_apply_compiler_flags(plo_pfm_core)

add_library(plo_epi_core STATIC
    src/enable_parent_index/add_child_matcher.cpp
    src/enable_parent_index/enable_parent_core.cpp
)
target_include_directories(plo_epi_core PUBLIC src)
plo_apply_compiler_flags(plo_epi_core)

add_library(plo_v2_modules STATIC
    src/active_effect_compare/active_effect_compare.cpp
    src/all_forms_presize/all_forms_presize.cpp
    src/audio_file_found/audio_file_found.cpp
    src/dynamic_cast_cache/dynamic_cast_cache.cpp
    src/esm_bg_prefetch/esm_bg_prefetch.cpp
    src/form_array_batch/form_array_batch.cpp
    src/ini_setting_fast/ini_setting_fast.cpp
    src/inlined_mod_lookup/inlined_mod_lookup.cpp
    src/io_manager_fast/io_manager_fast.cpp
    src/large_ref_erase/large_ref_erase.cpp
    src/mod_list_index/mod_list_index.cpp
    src/region_list_fast/region_list_fast.cpp
    src/source_list_fast/source_list_fast.cpp
    src/string_pool_fast/string_pool_fast.cpp
)
target_include_directories(plo_v2_modules PUBLIC src)
plo_apply_compiler_flags(plo_v2_modules)

# ---- Default combined SKSE DLL: FasterSaveAndStartupLoading.dll ----
add_library(FasterSaveAndStartupLoading SHARED
    src/entry_combined.cpp
    src/plugin_file_map/plugin_file_map.cpp
    src/enable_parent_index/enable_parent_index.cpp
)
target_link_libraries(FasterSaveAndStartupLoading PRIVATE plo_pfm_core plo_epi_core plo_v2_modules ole32 shell32)
plo_apply_compiler_flags(FasterSaveAndStartupLoading)

# ---- Optional standalone DLL targets ----
if(PLO_BUILD_STANDALONE)
    add_library(PluginFileMap SHARED
        src/entry_pfm.cpp
        src/plugin_file_map/plugin_file_map.cpp
    )
    target_link_libraries(PluginFileMap PRIVATE plo_pfm_core ole32 shell32)
    plo_apply_compiler_flags(PluginFileMap)

    add_library(EnableParentIndex SHARED
        src/entry_epi.cpp
        src/enable_parent_index/enable_parent_index.cpp
    )
    target_link_libraries(EnableParentIndex PRIVATE plo_epi_core ole32 shell32)
    plo_apply_compiler_flags(EnableParentIndex)
endif()

# ---- Automated unit & binary verification tests ----
if(PLO_BUILD_TESTS)
    enable_testing()

    add_executable(test_plugin_file_map tests/test_plugin_file_map.cpp)
    target_link_libraries(test_plugin_file_map PRIVATE plo_pfm_core)
    plo_apply_compiler_flags(test_plugin_file_map)
    add_test(NAME test_plugin_file_map COMMAND test_plugin_file_map)

    add_executable(test_enable_parent_index tests/test_enable_parent_index.cpp)
    target_link_libraries(test_enable_parent_index PRIVATE plo_epi_core)
    plo_apply_compiler_flags(test_enable_parent_index)
    add_test(NAME test_enable_parent_index COMMAND test_enable_parent_index)

    add_executable(test_v2_cores tests/test_v2_cores.cpp)
    target_link_libraries(test_v2_cores PRIVATE plo_v2_modules ole32 shell32)
    plo_apply_compiler_flags(test_v2_cores)
    add_test(NAME test_v2_cores COMMAND test_v2_cores)

    add_executable(test_v21_cores tests/test_v21_cores.cpp)
    target_link_libraries(test_v21_cores PRIVATE plo_v2_modules ole32 shell32)
    plo_apply_compiler_flags(test_v21_cores)
    add_test(NAME test_v21_cores COMMAND test_v21_cores)

    add_executable(test_binary_matcher tests/test_binary_matcher.cpp)
    target_link_libraries(test_binary_matcher PRIVATE plo_epi_core plo_v2_modules ole32 shell32)
    plo_apply_compiler_flags(test_binary_matcher)
    add_test(NAME test_binary_matcher COMMAND test_binary_matcher)
endif()
