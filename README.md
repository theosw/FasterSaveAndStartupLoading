# Faster Save & Startup Loading

`FasterSaveAndStartupLoading.dll` is an open-source SKSE64 plugin for Skyrim SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`. One DLL covers all three without Address Library, CommonLib, vcpkg, an ESP, or scripts. Nothing goes into your save.

Version `2.0.0` grows the original two fixes, `PluginFileMap` and `EnableParentIndex`, to ten engine optimizations for startup, main-menu boot, and save loading on heavy load orders. I built them after profiling LoreRim and Nolvus Awakening and chasing down where the engine burns seconds doing linear scans or redundant I/O. Every hook inspects `SkyrimSE.exe`'s import table or verifies exact machine-code structure at load time, checks its own answers against the vanilla engine while you play, and shuts itself off if anything disagrees.

## What it fixes

1. **PluginFileMap.** When you load a long playthrough, Skyrim re-reads records from `.esm`, `.esp`, and `.esl` files through C stdio in roughly 2 KB chunks. At `kMessage_PostPostLoad`, this hook patches `SkyrimSE.exe`'s stdio import table and serves read-only binary plugin reads straight from `MapViewOfFile` views with a per-thread stream cache. It checks the first 4,096 reads and then 1 in 256 against real UCRT `fseek` and `fread`, and watches the IAT for mid-session overwrites.
2. **EnableParentIndex.** During data load, Skyrim walks each parent reference's `ExtraEnableStateChildren` linked list from the head before adding a child. Big lists hit 52,398 children on LoreRim and 38,664 on Nolvus. This module keeps a per-list hash set, temporarily hides the tail so vanilla allocates and inserts on a 1-node list, verifies the result, and puts the tail back. With the default `ActiveAfterDataLoad=0`, it turns off and frees its sets at `kDataLoaded`.
3. **BSStringPoolFast.** Skyrim interns millions of narrow strings during startup into 65,536 linked-list buckets. This module adds per-stripe open-addressed hash tables for case-insensitive and case-sensitive lookups using SSE4.2 CRC32C when the CPU supports it. Background threads warm the case-sensitive maps at `kInputLoaded`. A per-bucket head pointer lets unsampled misses skip linear duplicate walks in O(1) unless another path touches the bucket head. At `kPreLoadGame` or `kNewGame`, the plugin tears down and frees all 96 to 128 MiB of index memory.
4. **DynamicCastCache.** This hook patches `VCRUNTIME140.dll!__RTDynamicCast` in `SkyrimSE.exe`'s IAT and caches pointer adjustments in a lock-free 4,096-slot per-thread table. It only caches casts whose vtable lives in `SkyrimSE.exe` and whose RTTI locator has zero construction displacement and no virtual inheritance. On LoreRim and Nolvus it serves 12M to 18M+ casts at 96.7% to 99.8% hit rates.
5. **ModListIndex.** Startup calls `TESFile::CheckMastersChanged`, `TESDataHandler::LookupModByName`, and `TESFile::ResolveMasters` hundreds of thousands of times on linear plugin lists. This module caches master file-size stats and indexes `TESDataHandler::files`, then frees its maps at `kDataLoaded`.
6. **SourceListFastMiss.** `SourceList::InternAppend` scans the global source-file table linearly on every unique form-source combination. This module adds an O(1) hash index that syncs external table appends, so it works underneath `LoadAccel` and speeds up its miss path. Freed at `kDataLoaded`.
7. **LargeRefErase.** `LargeRefData::RemoveFormID` scans every cell bucket in a worldspace to zero out a FormID. This module keeps a per-worldspace inverted index synchronized with `Clear`, `LoadRNAM`, and `Append`, and runs the exact vanilla swap-zero loop only on cells that contain the FormID. It works underneath `LoadAccel` and frees at `kDataLoaded`.
8. **AudioFileFoundFast.** During loose-file scanning, the audio event sink runs `_splitpath_s` and path rewrites on hundreds of thousands of non-audio files. This stateless fast path filters extensions directly and handles `.wav`, `.xwm`, and `.fuz` aliases without the heavy path parsing. It reads the stream reference-count offset straight out of the binary, `+0x0C` on SE and `+0x10` on AE.
9. **IniSettingGetFast.** Startup queries `INISettingCollection::GetSetting` on a linked list thousands of times. This module caches settings in a hash map, rebuilds if the list head changes, and frees the cache at `kDataLoaded`.
10. **EsmBgPrefetch.** Between `kInputLoaded` and `kDataLoaded`, a low-priority Win32 thread reads core BSAs and plugin files sequentially into the Windows page cache ahead of `TESDataHandler`. It caps reads at `MaxPrefetchMB`, default 2048 MiB, and skips completely when free physical RAM is below `MinFreeRamMB`, default 4096 MiB. If your Skyrim install sits on a spinning HDD, set `Enabled=0` under `[EsmBgPrefetch]`.

## Measured results

I measured `2.0.0` with interleaved warm A/B runs on a Ryzen 7 5800X3D with 32 GB RAM, running alongside `LoadAccel`. Baseline A is the stock engine plus `LoadAccel`; B adds `FasterSaveAndStartupLoading 2.0.0`. Every run reported 0 mismatches across all ten modules, `CLEAN` audits in `LoadAccel.log`, a clean main-menu-only exit, and a clean `New Game` teardown.

| Modlist | Runtime | Active plugins | Startup to main menu | Data load | Save load | Mismatches |
|---|---|---|---|---|---|---|
| LoreRim, Save174 | AE `1.6.1170` | 3,502 | 88.4 s -> 70.1 s, -18.3 s | 33.5 s -> 17.6 s, -15.9 s | 28.5 s -> 18.0 s, -10.5 s | 0 |
| Nolvus Awakening, Save4 | SE `1.5.97` | 3,717 | 82.8 s -> 73.1 s, -9.7 s | 31.2 s -> 18.9 s, -12.4 s | 30.7 s -> 26.2 s, -4.5 s | 0 |

Adding the O(1) expected-head miss-walk guard to `BSStringPoolFast` shaved another 2 to 3 seconds off LoreRim data load in follow-up live runs, bringing `loading_menu` to `kDataLoaded` down to 12.4 to 13.8 s with 1 miss walk across 1.36M misses and 0 mismatches.

On Nolvus, `Save4` is an early save with about 0.32M plugin reads. On late-game Nolvus `Save10`, which triggers 2.30M plugin reads totaling 4.78 GiB, `PluginFileMap` alone dropped save load from 56.8 s to 44.5 s, saving 12.3 s or 22%.

Live counters from single full runs on `2.0.0`:

- **LoreRim on `1.6.1170`, SKSE `2.2.6`.** `DynamicCastCache` hit 18.7M casts at 99.75%. `BSStringPoolFast` handled 4.51M CI and 297k CS lookups with 1 miss walk, then freed 96.0 MiB at `kPreLoadGame`. `PluginFileMap` mapped 3,502 files totaling 1.04 GiB and served 1.70M reads totaling 3.60 GiB. `ModListIndex` handled 130.5k `LookupModByName`, 18.5k `ResolveMasters`, and 3,270 `CheckMastersChanged` calls. `EnableParentIndex` skipped 86.5k walks. `AudioFileFoundFast` saw 199.6k calls, `SourceListFastMiss` saw 39.7k, `LargeRefErase` cleared 54.3k slots across 4,686 calls, and `EsmBgPrefetch` warmed 1,240 MiB in 0.63 s. Zero mismatches, zero crashes.
- **Nolvus Awakening on `1.5.97`, SKSE `2.0.20`.** `DynamicCastCache` hit 12.0M casts at 99.81%. `BSStringPoolFast` handled 6.00M CI and 279k CS lookups, then freed 128.0 MiB at `kPreLoadGame`. `PluginFileMap` mapped 3,717 files totaling 1.08 GiB and served 320k reads totaling 1.06 GiB. `ModListIndex` handled 44.3k `LookupModByName`, 15.5k `ResolveMasters`, and 3,498 `CheckMastersChanged` calls. `EnableParentIndex` skipped 74.7k walks. `AudioFileFoundFast` saw 514.3k calls, `SourceListFastMiss` saw 41.9k, `LargeRefErase` cleared 50.5k slots across 3,625 calls, and `EsmBgPrefetch` warmed 1,458 MiB in 3.32 s. Zero mismatches, zero crashes.

## Where it helps and where it does not

The gains show up on heavy load orders of 1,000 to 4,000+ plugins, where startup scanning, string interning, enable-parent walks, mod-list lookups, and save-load plugin re-reads add up to tens of seconds. On a tiny load order or a cold Windows file cache, disk texture reads and Windows Defender still dominate.

`PluginFileMap` keeps about 1 GiB of read-only, file-backed virtual address space mapped while Skyrim runs. Windows can reclaim clean file-backed pages at no pagefile cost, though it will not let another program delete or overwrite active `.esm`, `.esp`, or `.esl` files until Skyrim exits. At `kDataLoaded`, the plugin frees the startup tables for `EnableParentIndex`, `ModListIndex`, `SourceListFastMiss`, `LargeRefErase`, and `IniSettingGetFast`. `BSStringPoolFast` frees its tables at `kPreLoadGame` or `kNewGame`.

## Configuration

Settings live in `Data\SKSE\Plugins\FasterSaveAndStartupLoading.ini`. Every module has its own `Enabled=0/1` toggle. The file is optional; these are the defaults.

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

Automated CTest suites run all seven structural code matchers and both IAT checks against real unpacked SE `1.5.97`, AE `1.6.1170`, and AE `1.7.104` binaries. Other `1.6.x` and `1.7.x` builds like `1.6.640`, GOG `1.6.1179`, and `1.7.99` work whenever structural verification passes. If another mod or a future update already modified a target function, only that module turns off and logs why.

- **LoadAccel.** Tested together on LoreRim `1.6.1170` and Nolvus `1.5.97` with 0 mismatches and `CLEAN` audits in `LoadAccel.log`. `SourceListFastMiss` and `LargeRefErase` sit underneath `LoadAccel` and speed up its cache-miss and fallback paths, cutting `LoadAccel`'s own engine time from about 3.0 s down to 0.15 to 0.31 s.
- **SSE Engine Fixes.** Tested together on LoreRim and Nolvus. `PluginFileMap` does not remove Skyrim's own `FILE*` handles, so keep `MaxStdio = 8192` on 512+ plugin lists.
- **Faster USVFS and S.L.A.C.K.** Tested together on LoreRim and Nolvus with 0 mismatches. S.L.A.C.K. targets `.skse` cosaves inside `skse64_*.dll`, separate from what this plugin hooks.
- **SLOPPY Save Corruption Fix (`StreamCeilingFix.dll`).** Both SLOPPY and `PluginFileMap` hook `SkyrimSE.exe`'s stdio IAT. Because SLOPPY patches during `SKSEPlugin_Load` and `PluginFileMap` waits until `kMessage_PostPostLoad`, `PluginFileMap` spots SLOPPY, logs its DLL name, and disables only itself while the other nine modules keep running.
- **VEH crash loggers.** `PluginFileMap` wraps mapped reads in SEH (`EXCEPTION_IN_PAGE_ERROR`) to catch storage faults, though vectored-exception crash loggers run before SEH handlers on genuine I/O paging faults.

## Building and testing

You need Visual Studio 2022 with C++ desktop tools, CMake 3.21+, and Python 3 with `pefile` (`pip install pefile`) for the packaging metadata check.

Optional real-image matcher tests read paths from `PLO_TEST_EXE_1597`, `PLO_TEST_EXE_161170` or `PLO_TEST_DUMP_DIR_161170`, and `PLO_TEST_EXE_17104`.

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
