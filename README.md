# Faster Save & Startup Loading

`FasterSaveAndStartupLoading.dll` is an open-source SKSE64 plugin for Skyrim SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`. One DLL covers all three without Address Library, CommonLib, vcpkg, an ESP, or scripts. Nothing goes into your save.

Version `2.1.0` expands the plugin from ten to sixteen engine optimizations for startup, main-menu boot, and save loading on heavy load orders. I built them after profiling LoreRim and Nolvus Awakening and chasing down where the engine burns seconds doing linear scans, repeated `snprintf` formatting, lock-free `mfence` walks, or redundant I/O. Every hook inspects `SkyrimSE.exe`'s import table or verifies exact machine-code structure at load time, checks its own answers against the vanilla engine while you play, and shuts itself off if anything disagrees.

## What it fixes

1. **PluginFileMap.** When you load a long playthrough, Skyrim re-reads records from `.esm`, `.esp`, and `.esl` files through C stdio in roughly 2 KB chunks, and keeps every plugin open twice inside UCRT's 8,192 `FILE*` stream limit. At `kMessage_PostPostLoad`, this hook patches `SkyrimSE.exe`'s stdio import table and serves read-only binary plugin opens from a 65,536-slot virtual mapped stream pool backed by `MapViewOfFile`. That gives RAM-speed reads while consuming zero UCRT `FILE*` slots, breaking the 8,192 stream ceiling that causes false "Save is corrupt" errors on 3,500+ plugin lists. It verifies the first 4,096 reads and then 1 in 256 against Win32 `ReadFile`, degrades seamlessly to `ReadFile` on paging errors, and watches the IAT for mid-session overwrites. Set `BypassStreamCeiling=0` under `[PluginFileMap]` to fall back to UCRT-backed streams.
2. **EnableParentIndex.** During data load, Skyrim walks each parent reference's `ExtraEnableStateChildren` linked list from the head before adding a child. Big lists hit 52,398 children on LoreRim and 38,664 on Nolvus. This module keeps a per-list hash set, temporarily hides the tail so vanilla allocates and inserts on a 1-node list, verifies the result, and puts the tail back. With the default `ActiveAfterDataLoad=0`, it turns off and frees its sets at `kDataLoaded`.
3. **BSStringPoolFast.** Skyrim interns millions of narrow strings during startup into 65,536 linked-list buckets. This module adds per-stripe open-addressed hash tables for case-insensitive and case-sensitive lookups using SSE4.2 CRC32C when the CPU supports it. Background threads warm the case-sensitive maps at `kInputLoaded`. A per-bucket head pointer lets unsampled misses skip linear duplicate walks in O(1) unless another path touches the bucket head. At `kPreLoadGame`, `kNewGame`, or `kSaveGame`, the plugin tears down and frees all 96 to 128 MiB of index memory.
4. **DynamicCastCache.** This hook patches `VCRUNTIME140.dll!__RTDynamicCast` in `SkyrimSE.exe`'s IAT and caches pointer adjustments in a lock-free 4,096-slot per-thread table. It only caches casts whose vtable lives in `SkyrimSE.exe` and whose RTTI locator has zero construction displacement and no virtual inheritance, and reads the object vtable inside SEH so invalid pointers fall back to the CRT's normal handling. With the default `KeepActiveInGame=0`, it disables itself and restores the IAT slot at `kDataLoaded`.
5. **ModListIndex.** Startup calls `TESFile::CheckMastersChanged`, `TESDataHandler::LookupModByName`, and `TESFile::ResolveMasters` hundreds of thousands of times on linear plugin lists. This module caches master file-size stats and indexes `TESDataHandler::files`, then frees its maps at `kDataLoaded`.
6. **SourceListFastMiss.** `SourceList::InternAppend` scans the global source-file table linearly on every unique form-source combination. This module adds an O(1) hash index that syncs external table appends, so it works underneath `LoadAccel` and speeds up its miss path. Freed at `kDataLoaded`.
7. **LargeRefErase.** `LargeRefData::RemoveFormID` scans every cell bucket in a worldspace to zero out a FormID. This module keeps a per-worldspace inverted index synchronized with `Clear`, `LoadRNAM`, and `Append`, and runs the exact vanilla swap-zero loop only on cells that contain the FormID. It works underneath `LoadAccel` and frees at `kDataLoaded`.
8. **AudioFileFoundFast.** During loose-file scanning, the audio event sink runs `_splitpath_s` and path rewrites on hundreds of thousands of non-audio files. This stateless fast path filters extensions directly and handles `.wav`, `.xwm`, and `.fuz` aliases without the heavy path parsing. It reads the stream reference-count offset straight out of the binary, `+0x0C` on SE and `+0x10` on AE.
9. **IniSettingGetFast.** Startup queries `INISettingCollection::GetSetting` on a linked list thousands of times. This module caches settings in a hash map, rebuilds if the list head changes, and frees the cache at `kDataLoaded`.
10. **EsmBgPrefetch.** Between `kInputLoaded` and `kDataLoaded`, a low-priority Win32 thread reads core BSAs and plugin files sequentially into the Windows page cache ahead of `TESDataHandler`. It caps reads at `MaxPrefetchMB`, default 2048 MiB, and skips completely when free physical RAM is below `MinFreeRamMB`, default 4096 MiB. If your Skyrim install sits on a spinning HDD, set `Enabled=0` under `[EsmBgPrefetch]`.
11. **ActiveEffectCompareFast.** During save load, `ActiveEffect::CompareForSort` formats `"%c%.30s%.1f%.1f"` with `snprintf` twice on every comparison inside `MagicTarget::LoadGame`, even when the first characters of the effect names already differ. This module compares up to 30 ASCII characters case-insensitively first and delegates ties, prefixes, and non-ASCII text to the vanilla function. Works on SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`.
12. **IOManagerFastMap.** Skyrim's `IOManager` tracks pending tasks in a 24-bucket hazard-pointer linked list that executes full memory fences on every lookup and mutation. On AE `1.6.x` and `1.7.x`, this module replaces the map vtable slots, `Clear`, and unified `GetNext` with an `SRWLOCK`-protected ordered bucket map while keeping exact `NiPointer<IOTask>` reference counting and count parity. On SE `1.5.97`, where `GetFirst` and `GetNext` use a split ABI, this module skips itself cleanly.
13. **InlinedModLookupFast.** On AE `1.6.x` and `1.7.x`, `TESDataHandler::CompileFiles` runs an inlined linear `_stricmp` loop over `TESDataHandler::files`. This module replaces that loop with an incrementally synced O(1) index, falls back to linear `_stricmp` for non-ASCII names, verifies results against linear lookup, and frees the map at `kDataLoaded`.
14. **RegionListFastLookup.** During data load, `TESRegionList::LookupByID` walks the region linked list linearly for every lookup. This module wraps the single call site with a `FormID` hash cache, watches head and tail links for mutations, verifies sampled results against vanilla, and frees the cache at `kDataLoaded`. Works on SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`.
15. **FormArray718BatchReverse.** On AE `1.6.x` and `1.7.x`, `TESDataHandler::ConstructObject` inserts forms at index 0 of the `+0x718` `BSTArray`, turning per-plugin loads into O(N^2) memmoves. This module switches the inlined index calculation to append at the back during `ConstructObjectList`, reverses and rotates the new slice once per plugin to reproduce exact vanilla order, and resets the flag at `kDataLoaded`.
16. **AllFormsTablePresize.** On heavy AE `1.6.x` and `1.7.x` load orders, Skyrim's `AllForms` hash table triggers repeated multi-hundred-thousand-entry rehashes while loading plugins. When at least `MinPlugins`, default 500, are present, this module calls Skyrim's own grow function once before `LoadFiles` to reach `TargetCapacity`, default 2,097,152 buckets. Small load orders skip presizing and use zero extra RAM.

## Measured results

I measured `2.0.0` with interleaved warm A/B runs on a Ryzen 7 5800X3D with 32 GB RAM, running alongside `LoadAccel`. Baseline A is the stock engine plus `LoadAccel`; B adds `FasterSaveAndStartupLoading 2.0.0`. Every run reported 0 mismatches, `CLEAN` audits in `LoadAccel.log`, a clean main-menu-only exit, and a clean `New Game` teardown.

| Modlist | Runtime | Active plugins | Startup to main menu | Data load | Save load | Mismatches |
|---|---|---|---|---|---|---|
| LoreRim, Save174 | AE `1.6.1170` | 3,502 | 88.4 s -> 70.1 s, -18.3 s | 33.5 s -> 17.6 s, -15.9 s | 28.5 s -> 18.0 s, -10.5 s | 0 |
| Nolvus Awakening, Save4 | SE `1.5.97` | 3,717 | 82.8 s -> 73.1 s, -9.7 s | 31.2 s -> 18.9 s, -12.4 s | 30.7 s -> 26.2 s, -4.5 s | 0 |

In prototype testing on LoreRim AE `1.6.1170`, the six new `2.1.0` modules shaved another ~1.1 s off startup and ~2.2 s off save load on top of `2.0.x`: about 1.4 s on save load from `ActiveEffectCompareFast`, 0.3 s on startup and 0.8 s on save load from `IOManagerFastMap`, 0.4 s on startup from `InlinedModLookupFast`, 0.2 s from `RegionListFastLookup`, 0.15 s from `FormArray718BatchReverse`, plus eliminating `AllForms` rehash stalls during plugin loading.

On Nolvus, `Save4` is an early save with about 0.32M plugin reads. On late-game Nolvus `Save10`, which triggers 2.30M plugin reads totaling 4.78 GiB, `PluginFileMap` alone dropped save load from 56.8 s to 44.5 s, saving 12.3 s or 22%.

## Where it helps and where it does not

The gains show up on heavy load orders of 1,000 to 4,000+ plugins, where startup scanning, string interning, enable-parent walks, mod-list lookups, and save-load plugin re-reads add up to tens of seconds. On a tiny load order or a cold Windows file cache, disk texture reads and Windows Defender still dominate.

`PluginFileMap` keeps about 1 GiB of read-only, file-backed virtual address space mapped while Skyrim runs. Windows can reclaim clean file-backed pages at no pagefile cost, though it will not let another program delete or overwrite active `.esm`, `.esp`, or `.esl` files until Skyrim exits. At `kDataLoaded`, the plugin frees the startup tables for `EnableParentIndex`, `ModListIndex`, `InlinedModLookupFast`, `RegionListFastLookup`, `SourceListFastMiss`, `LargeRefErase`, and `IniSettingGetFast`, and turns off `FormArray718BatchReverse` and `DynamicCastCache`. `BSStringPoolFast` frees its tables at `kPreLoadGame`, `kNewGame`, or `kSaveGame`.

## Configuration

Settings live in `Data\SKSE\Plugins\FasterSaveAndStartupLoading.ini`. Every module has its own `Enabled=0/1` toggle. The file is optional; these are the defaults.

```ini
[PluginFileMap]
Enabled=1
BypassStreamCeiling=1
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
KeepActiveInGame=0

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

[ActiveEffectCompareFast]
Enabled=1
CompareFirst=64
SampleEvery=1024

[IOManagerFastMap]
Enabled=1
SampleEvery=4096

[InlinedModLookupFast]
Enabled=1
CompareFirst=64
SampleEvery=256

[RegionListFastLookup]
Enabled=1
CompareFirst=64
SampleEvery=256

[FormArray718BatchReverse]
Enabled=1

[AllFormsTablePresize]
Enabled=1
MinPlugins=500
TargetCapacity=2097152
```

Logs go to:
- Steam: `Documents\My Games\Skyrim Special Edition\SKSE\FasterSaveAndStartupLoading.log`
- GOG: `Documents\My Games\Skyrim Special Edition GOG\SKSE\FasterSaveAndStartupLoading.log`

## Compatibility

Automated CTest suites run all thirteen structural code matchers and both IAT checks against real unpacked SE `1.5.97`, AE `1.6.1170`, and AE `1.7.104` binaries. Other `1.6.x` and `1.7.x` builds like `1.6.640`, GOG `1.6.1179`, and `1.7.99` work whenever structural verification passes. If another mod or a future update already modified a target function, only that module turns off and logs why.

- **LoadAccel.** Tested together on LoreRim `1.6.1170` and Nolvus `1.5.97` with 0 mismatches and `CLEAN` audits in `LoadAccel.log`. `SourceListFastMiss` and `LargeRefErase` sit underneath `LoadAccel` and speed up its cache-miss and fallback paths, cutting `LoadAccel`'s own engine time from about 3.0 s down to 0.15 to 0.31 s.
- **SSE Engine Fixes.** Tested together on LoreRim and Nolvus. With the default `BypassStreamCeiling=1`, read-only plugin opens consume zero UCRT `FILE*` slots, so you stay well below the 8,192 ceiling even on 4,000+ plugin lists. Keeping `MaxStdio = 8192` enabled is still fine and protects non-plugin files.
- **Faster USVFS and S.L.A.C.K.** Tested together on LoreRim and Nolvus with 0 mismatches. S.L.A.C.K. targets `.skse` cosaves inside `skse64_*.dll`, separate from what this plugin hooks.
- **StreamCeilingFix (`StreamCeilingFix.dll`, SLOPPY Save Corruption Fix).** `PluginFileMap`'s default `BypassStreamCeiling=1` supersedes `StreamCeilingFix` by fixing the 8,192 UCRT `FILE*` ceiling and serving plugin reads from `MapViewOfFile` at the same time. Remove `StreamCeilingFix.dll` if you want both the ceiling bypass and faster save loads. If you leave `StreamCeilingFix.dll` installed, `PluginFileMap` spots it at `kMessage_PostPostLoad`, logs its DLL name, and disables only itself so the other fifteen modules keep running.
- **VEH crash loggers.** `PluginFileMap` wraps mapped reads in SEH (`EXCEPTION_IN_PAGE_ERROR`) to catch storage faults, though vectored-exception crash loggers run before SEH handlers on genuine I/O paging faults.

## Building and testing

You need Visual Studio 2022 with C++ desktop tools, CMake 3.21+, and Python 3 with `pefile` (`pip install pefile`) for the packaging metadata check.

Optional real-image matcher tests read paths from `PLO_TEST_EXE_1597`, `PLO_TEST_EXE_161170` or `PLO_TEST_DUMP_DIR_161170`, and `PLO_TEST_EXE_17104`.

```powershell
# Build the Release DLL and run all 5 C++ test suites
.\build.ps1

# Also build standalone PluginFileMap.dll and EnableParentIndex.dll
.\build.ps1 -Standalone

# Verify DLL exports and PDB GUID, then pack release ZIPs into dist\
.\package.ps1
```

## License

MIT. See [LICENSE](LICENSE).
