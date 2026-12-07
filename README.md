# Faster Save & Startup Loading

`FasterSaveAndStartupLoading.dll` is an open-source SKSE64 plugin for Skyrim SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`. One DLL covers all three without Address Library, CommonLib, vcpkg, an ESP, or scripts. Nothing gets written to your save.

Version `2.0.0` expands the original two modules (`PluginFileMap` and `EnableParentIndex`) to ten pure-engine optimizations targeting startup plugin loading, main-menu boot, and save loading on large load orders. Every module targets `SkyrimSE.exe` directly via runtime IAT inspection or structural machine-code verification, verifies itself against the vanilla engine while you play, and turns itself off cleanly if anything disagrees.

## What it fixes

1. **`PluginFileMap`** (save loads and startup reads). Patches `SkyrimSE.exe`'s C stdio import table atomically at `kMessage_PostPostLoad` and serves read-only binary `.esm`, `.esp`, and `.esl` reads straight from read-only `MapViewOfFile` memory views using a per-thread stream cache. Verifies the first 4,096 reads and then 1 in 256 against real UCRT `fseek` + `fread`, plus checks that IAT slots remain intact.
2. **`EnableParentIndex`** (startup data load). Eliminates O(N^2) duplicate walks on `ExtraEnableStateChildren` singly-linked lists during plugin load (up to 52,398 children on LoreRim and 38,664 on Nolvus) via a per-list hash index and temporary tail-hiding. Frees its tables at `kDataLoaded` by default (`ActiveAfterDataLoad=0`).
3. **`BSStringPoolFast`** (startup and main-menu string interning). Indexes Skyrim's 65,536-bucket narrow `BSStringPool` with per-stripe open-addressed case-insensitive and case-sensitive hash tables (using SSE4.2 CRC32C when supported, with automatic CPUID fallback). Warms case-sensitive stripe tables on background threads at `kInputLoaded`, tracks frees via the `Release` deallocator call site, and tears down and frees all index memory at `kPreLoadGame` or `kNewGame`.
4. **`DynamicCastCache`** (startup and gameplay RTTI). Patches `VCRUNTIME140.dll!__RTDynamicCast` in `SkyrimSE.exe`'s IAT with a lock-free 4,096-slot per-thread cache guarded to `SkyrimSE.exe` vtables and non-virtual, zero-construction-displacement RTTI locators. Serves 12M to 18M+ casts at 96.7% to 99.8% hit rates.
5. **`ModListIndex`** (startup mod list and master resolution). Speeds up `TESFile::CheckMastersChanged` by memoizing master file-size checks, and replaces O(N^2) linear walks in `TESDataHandler::LookupModByName` and `TESFile::ResolveMasters` with a synchronized index over `TESDataHandler::files`. Freed at `kDataLoaded`.
6. **`SourceListFastMiss`** (startup `TESForm` source-file lists). Replaces linear scans in `SourceList::InternAppend` with an O(1) hash index that syncs external appends automatically so it composes cleanly underneath `LoadAccel`. Freed at `kDataLoaded`.
7. **`LargeRefErase`** (startup worldspace large references). Builds a per-worldspace inverted index over `LargeRefData::RemoveFormID` (invalidated on `Clear`/`LoadRNAM` and updated on `Append`) to replace full-worldspace scans with exact swap-zero erases. Composes cleanly underneath `LoadAccel` and frees at `kDataLoaded`.
8. **`AudioFileFoundFast`** (startup loose-file audio scan). Stateless fast path for `BSResourceFileFoundEvent` audio sink checks (`.wav`, `.xwm`, `.fuz`), avoiding repeated `_splitpath_s` and path-rewriting work for the 135k to 290k non-audio files scanned during boot. Decodes the stream reference-count offset (`+0x0C` on SE, `+0x10` on AE) directly from the binary.
9. **`IniSettingGetFast`** (startup INI lookups). O(1) hash cache for `INISettingCollection::GetSetting` during startup, automatically invalidated if the list head changes and freed at `kDataLoaded`.
10. **`EsmBgPrefetch`** (OS file-cache warmer). Pure Win32 low-priority background reader that streams core BSAs and plugin files sequentially from `kInputLoaded` to `kDataLoaded` so plugin data is already in the Windows page cache when `TESDataHandler` reads it. Respects `MaxPrefetchMB` (default `2048` MiB) and skips automatically if available physical RAM is below `MinFreeRamMB` (default `4096` MiB). If your Skyrim installation is on a spinning HDD, set `Enabled=0` under `[EsmBgPrefetch]`.

## Measured results (`v2.0.0`)

Paired interleaved warm A/B runs (`A1 -> B1 -> A2 -> B2`) on a Ryzen 7 5800X3D with 32 GB RAM, running alongside `LoadAccel` (baseline A = stock engine + `LoadAccel`; B = `FasterSaveAndStartupLoading 2.0.0` + `LoadAccel`). Every run was verified for 0 mismatches across all 10 modules, `CLEAN` audits in `LoadAccel.log`, clean main-menu-only exit, and clean `New Game` teardown.

| Modlist | Runtime | Active plugins | Startup to main menu (A -> B) | Data load (A -> B) | Save load (A -> B) | Mismatches |
|---|---|---|---|---|---|---|
| LoreRim (`Save174`) | AE `1.6.1170` | 3,502 | 88.4 s -> **70.1 s (-18.3 s, -20.7%)** | 33.5 s -> **17.6 s (-15.9 s, -47.5%)** | 28.5 s -> **18.0 s (-10.5 s, -37.0%)** | **0** |
| Nolvus Awakening (`Save4`) | SE `1.5.97` | 3,717 | 82.8 s -> **73.1 s (-9.7 s, -11.7%)** | 31.2 s -> **18.9 s (-12.4 s, -39.6%)** | 30.7 s -> **26.2 s (-4.5 s, -14.7%)** | **0** |

Note on Nolvus save-load scaling: `Save4` in the v2.0 A/B profile is an early-game save with ~0.32M plugin reads. On late-game Nolvus `Save10` (2.30M plugin reads, 4.78 GiB), `PluginFileMap` alone cut save load from 56.8 s to 44.5 s (-12.3 s, -22%).

Sample `2.0.0` live counters from single full runs:
- **LoreRim (`1.6.1170`, SKSE `2.2.6`):** 18.2M `DynamicCastCache` hits (96.87%), 4.91M `BSStringPool` CI + 297k CS lookups (96.0 MiB freed at `kPreLoadGame` / `kNewGame`), 1.92M `PluginFileMap` reads (4.08 GiB), 130.5k `LookupModByName` + 18.5k `ResolveMasters` + 3,270 `CheckMastersChanged` calls, 86.5k `EnableParentIndex` walks skipped, 199.6k `AudioFileFoundFast` calls, 39.7k `SourceListFastMiss` calls, 4,685 `LargeRefErase` calls (54.3k slots cleared), 1,240 MiB warmed by `EsmBgPrefetch` in 0.56 s. Zero mismatches, zero crashes.
- **Nolvus Awakening (`1.5.97`, SKSE `2.0.20`):** 12.0M `DynamicCastCache` hits (99.81%), 6.00M `BSStringPool` CI + 279k CS lookups (128.0 MiB freed at `kPreLoadGame` / `kNewGame`), 320k `PluginFileMap` reads (1.06 GiB), 44.3k `LookupModByName` + 15.5k `ResolveMasters` + 3,498 `CheckMastersChanged` calls, 74.7k `EnableParentIndex` walks skipped, 514.3k `AudioFileFoundFast` calls, 41.9k `SourceListFastMiss` calls, 3,625 `LargeRefErase` calls (50.5k slots cleared), 1,458 MiB warmed by `EsmBgPrefetch` in 3.32 s. Zero mismatches, zero crashes.

## Where it helps and where it does not

The biggest gains show up on heavy load orders (1,000 to 4,000+ plugins), where startup plugin scanning, string interning, enable-parent walks, mod-list lookups, and save-load plugin re-reads add up to tens of seconds. On a small load order or a cold Windows file cache, disk texture/BSA reads and Windows Defender still dominate.

`PluginFileMap` keeps roughly 1 GiB of read-only, file-backed virtual address space mapped while Skyrim runs. Windows can reclaim clean file-backed pages at no pagefile cost, though it will not let another program delete or overwrite active `.esm`, `.esp`, or `.esl` files until Skyrim exits. Startup-only index tables (`EnableParentIndex`, `ModListIndex`, `SourceListFastMiss`, `LargeRefErase`, `IniSettingGetFast`) are freed at `kDataLoaded`, and `BSStringPoolFast` frees its tables at `kPreLoadGame` or `kNewGame`.

## Configuration

Settings live in `Data\SKSE\Plugins\FasterSaveAndStartupLoading.ini`. Every module can be toggled independently (`Enabled=0/1`). The file is optional; these are the defaults:

```ini
[PluginFileMap]
Enabled=1
CompareFirst=4096
SampleEvery=256

[EnableParentIndex]
Enabled=1
CompareFirst=4096
SampleEvery=64
ActiveAfterDataLoad=0

[BSStringPoolFast]
Enabled=1
CompareFirst=64
SampleEvery=4096
BackgroundCsSeed=1

[DynamicCastCache]
Enabled=1
CompareFirst=128
SampleEvery=1024
ActiveAfterDataLoad=1

[ModListIndex]
Enabled=1
CheckMastersChanged=1
LookupModByName=1
ResolveMasters=1
CompareFirst=64
SampleEvery=256

[SourceListFastMiss]
Enabled=1
CompareFirst=64
SampleEvery=256

[LargeRefErase]
Enabled=1
CompareFirst=64
SampleEvery=256

[AudioFileFoundFast]
Enabled=1
CompareFirst=64
SampleEvery=1024

[IniSettingGetFast]
Enabled=1
CompareFirst=64
SampleEvery=256

[EsmBgPrefetch]
Enabled=1
MaxPrefetchMB=2048
MinFreeRamMB=4096
IncludeCoreBsas=1
```

Logs go to:
- Steam: `Documents\My Games\Skyrim Special Edition\SKSE\FasterSaveAndStartupLoading.log`
- GOG: `Documents\My Games\Skyrim Special Edition GOG\SKSE\FasterSaveAndStartupLoading.log`

## Compatibility

All 7 structural code matchers and both IAT import checks have automated CTest coverage against real unpacked SE `1.5.97`, AE `1.6.1170`, and AE `1.7.104` binaries. Other `1.6.x` and `1.7.x` builds such as `1.6.640`, GOG `1.6.1179`, and `1.7.99` work automatically whenever structural verification passes, and any module whose signature or prologue is already modified by another plugin disables only itself cleanly.

- **LoadAccel.** Tested together on LoreRim (`1.6.1170`) and Nolvus (`1.5.97`) with 0 mismatches and `CLEAN` audits in `LoadAccel.log`. `SourceListFastMiss` and `LargeRefErase` hook the underlying engine helpers that `LoadAccel` delegates to on cache misses and fallback paths, speeding up `LoadAccel`'s own engine time from ~3.0 s to ~0.15-0.31 s without conflict.
- **SSE Engine Fixes.** Tested together on LoreRim and Nolvus. `PluginFileMap` does not remove Skyrim's own `FILE*` handles, so keep `MaxStdio = 8192` enabled on 512+ plugin lists.
- **Faster USVFS and S.L.A.C.K.** Tested together on LoreRim and Nolvus with 0 mismatches. S.L.A.C.K. targets `.skse` cosaves inside `skse64_*.dll`, separate from what this plugin hooks.
- **SLOPPY Save Corruption Fix (`StreamCeilingFix.dll`).** Both SLOPPY and `PluginFileMap` hook `SkyrimSE.exe`'s stdio IAT. Because SLOPPY installs in `SKSEPlugin_Load` and `PluginFileMap` waits until `kMessage_PostPostLoad`, `PluginFileMap` spots SLOPPY, logs its DLL name, and disables only itself while leaving the other nine modules running.
- **VEH crash loggers.** `PluginFileMap` wraps mapped reads in SEH (`EXCEPTION_IN_PAGE_ERROR`) to catch storage faults, though vectored-exception crash loggers run before SEH handlers on genuine I/O paging faults.

## Building and testing

You need Visual Studio 2022 with C++ desktop tools, CMake 3.21+, and Python 3 with `pefile` (`pip install pefile`) for the packaging metadata check.

Optional real-image matcher tests read paths from `PLO_TEST_EXE_1597`, `PLO_TEST_EXE_161170` (or `PLO_TEST_DUMP_DIR_161170`), and `PLO_TEST_EXE_17104`.

```powershell
# Build the Release DLL and run all 4 C++ test suites
.\build.ps1

# Also build standalone PluginFileMap.dll and EnableParentIndex.dll
.\build.ps1 -Standalone

# Verify DLL exports and PDB GUID, then pack release ZIPs into dist\
.\package.ps1
```

## License

MIT. See [LICENSE](LICENSE).
