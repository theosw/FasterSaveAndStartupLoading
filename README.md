# Faster Save & Startup Loading

`FasterSaveAndStartupLoading.dll` is an open-source SKSE64 plugin for Skyrim SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`. One DLL covers all three without Address Library, CommonLib, vcpkg, an ESP, or scripts. Nothing gets written to your save.

I built this after profiling two heavy modlists, LoreRim and Nolvus Awakening, and finding two places where the engine burns seconds doing avoidable work. Both fixes verify themselves against the real game at runtime and turn themselves off if anything disagrees.

## What it fixes

### PluginFileMap, for faster save loads

When you load a long playthrough, Skyrim re-reads records from your `.esm`, `.esp`, and `.esl` files through C stdio (`fseek`, `ftell`, and `fread`) in roughly 2 KB chunks. On a 3,500-plugin list, a single load can trigger over a million small reads totaling several gigabytes.

`PluginFileMap` patches `SkyrimSE.exe`'s stdio import table atomically at `kMessage_PostPostLoad`. When Skyrim opens a plugin read-only in binary mode, the hook maps it with `MapViewOfFile` and serves reads straight from memory. Mappings are cached by open-handle 128-bit file identity so reopening the same file reuses the view.

I do not trust silent I/O hooks, so `PluginFileMap` checks the first 20,000 reads and then 1 in 256 against the real C runtime. On a checked read, it reads once from UCRT into the caller's buffer and compares the bytes against the mapping while also checking that our import table slots still point to our hooks. If the bytes differ, it returns the authentic UCRT data, turns off new mapping, and hands remaining streams back on their next use or at the next SKSE lifecycle event. If another plugin overwrites one of our IAT slots, the watchdog hands all tracked streams back once locks are released and disables `PluginFileMap`. Because IAT checks happen on sampled reads and lifecycle summaries rather than every read, a mid-session overwrite between checks can execute before the next sampled check.

### EnableParentIndex, for faster startup

During plugin data load, Skyrim walks each parent reference's `ExtraEnableStateChildren` singly-linked list from start to finish before adding a child, checking for duplicates one node at a time. Large modlists often disable tens of thousands of references by parenting them to the player, `Skyrim.esm|0x000014`. On LoreRim, that single list reaches 52,398 children, which means over 1.3 billion pointer hops during startup. On Nolvus Awakening, it reaches 38,664 children.

`EnableParentIndex` scans `.text` using `.pdata` function bounds, verifies `AddChild`'s prologue, lock offset, duplicate loop, full head-insert and old-handle-copy sequence, and epilogue, and wraps its 2 call sites. It keeps a per-list hash set during data load. When a handle is absent, it temporarily clears `head->next`, lets the vanilla function allocate and insert at the head of a 1-node list, checks that the new head and moved handle match, and puts the tail back.

The first 4,096 skipped walks and then 1 in 64 run a full walk first to confirm the handle is really absent. Any mismatch or unexpected insert shape restores the tail via an RAII guard and shuts the feature off for the session. By default, `ActiveAfterDataLoad=0` turns `EnableParentIndex` off and frees its hash sets at `kDataLoaded` so gameplay runs untouched. Setting `ActiveAfterDataLoad=1` is opt-in and only catches external interior list edits on sampled checks.

## Measured results

A/B wall-clock timings below come from back-to-back warm runs on my Ryzen 7 5800X3D with 32 GB RAM using the predecessor standalone builds before I merged them into one DLL.

- **LoreRim Save174 (`1.6.1170`, 3,422 plugins).** Save load dropped from 26.0 s to 18.0 s, saving 8.0 s or 31%, across 1.92M session reads with 0 mismatches.
- **Nolvus Awakening Save10 (`1.5.97`, 3,688 plugins).** Save load dropped from 56.8 s to 44.5 s, saving 12.3 s or 22%, across 2.30M session reads with 0 mismatches.
- **LoreRim startup (`1.6.1170`).** Loading Menu to `kDataLoaded` dropped from 40.4 s to 36.9 s, saving 3.5 s.

After merging and hardening both modules into the combined `1.0.0` DLL, I ran full playtests covering launch, save load, saving, and clean exit on both lists.

- **LoreRim (`1.6.1170`, SKSE `2.2.6`).** `EnableParentIndex` skipped 86,548 walks out of 90,051 calls with a 52,398-child largest list and 5,385 full-walk checks, taking 0.172 s in the wrapper. `PluginFileMap` mapped 3,502 files totaling 1.04 GiB, served 729,137 reads totaling 2.14 GiB across loads and a save, and ran 22,770 UCRT checks. Zero mismatches, zero crashes.
- **Nolvus Awakening (`1.5.97`, SKSE `2.0.20`).** `EnableParentIndex` skipped 74,729 walks out of 80,681 calls with a 38,664-child largest list and 5,200 full-walk checks, taking 0.139 s in the wrapper versus roughly 2.3 s spent in the walk in an earlier stack profile. `PluginFileMap` mapped 3,717 files totaling 1.08 GiB, served 320,579 reads totaling 1.36 GiB, and ran 21,174 UCRT checks. Zero mismatches, zero crashes.

## Where it helps and where it does not

`PluginFileMap` pays off on big load orders, roughly 1,000 plugins and up, with mid-to-late-game saves that re-read millions of modified plugin records. On a tiny load order or a brand-new save, you probably will not notice a difference. On a cold Windows file cache, disk texture reads and Windows Defender still dominate.

Mapping plugins keeps about 1 GiB of read-only, file-backed virtual address space mapped while Skyrim runs. Windows can reclaim clean file-backed pages at no pagefile cost, though it will not let another program delete or overwrite active `.esm`, `.esp`, or `.esl` files until Skyrim exits.

## Configuration

Settings live in `Data\SKSE\Plugins\FasterSaveAndStartupLoading.ini`. The file is optional; these are the defaults.

```ini
[PluginFileMap]
Enabled=1
CompareFirst=20000
SampleEvery=256

[EnableParentIndex]
Enabled=1
CompareFirst=4096
SampleEvery=64
ActiveAfterDataLoad=0
```

Logs go to:
- Steam: `Documents\My Games\Skyrim Special Edition\SKSE\FasterSaveAndStartupLoading.log`
- GOG: `Documents\My Games\Skyrim Special Edition GOG\SKSE\FasterSaveAndStartupLoading.log`

## Compatibility

The binary matcher has automated tests against SE `1.5.97` (`lockOff 0x10`), AE `1.6.1170` (`lockOff 0x18`), and AE `1.7.104` (`lockOff 0x18`). Other `1.6.x` and `1.7.x` builds such as `1.6.640`, GOG `1.6.1179`, and `1.7.99` work whenever structural verification passes and disable cleanly if an update changes the code.

- **SLOPPY Save Corruption Fix (`StreamCeilingFix.dll`).** Both SLOPPY and `PluginFileMap` hook `SkyrimSE.exe`'s stdio IAT. Because SLOPPY installs in `SKSEPlugin_Load` and `PluginFileMap` waits until `kMessage_PostPostLoad`, `PluginFileMap` spots SLOPPY, logs its DLL name, and disables only itself while leaving `EnableParentIndex` running. Use SLOPPY if you hit the 8,192 open-stream cap; use `PluginFileMap` with SSE Engine Fixes if you stay below that cap and want faster save loads.
- **SSE Engine Fixes.** Tested together on LoreRim and Nolvus. `PluginFileMap` does not remove Skyrim's own `FILE*` handles, so keep `MaxStdio = 8192` enabled on 512+ plugin lists.
- **LoadAccel and Faster USVFS.** Tested together on LoreRim and Nolvus with 0 mismatches. LoadAccel indexes `TESForm` source-file tables and large references, which is separate from what this plugin touches.
- **S.L.A.C.K.** Separate target. S.L.A.C.K. speeds up `.skse` cosaves inside `skse64_*.dll`, while `PluginFileMap` speeds up `.esm`/`.esp`/`.esl` re-reads during `.ess` loads.
- **VEH crash loggers.** `PluginFileMap` wraps mapped reads in SEH (`EXCEPTION_IN_PAGE_ERROR`) to catch storage faults, though vectored-exception crash loggers run before SEH handlers on genuine I/O paging faults.

## Building and testing

You need Visual Studio 2022 with C++ desktop tools, CMake 3.21+, and Python 3 with `pefile` (`pip install pefile`) for the packaging metadata check.

Optional real-image matcher tests read paths from `PLO_TEST_EXE_1597`, `PLO_TEST_EXE_161170`, and `PLO_TEST_EXE_17104`.

```powershell
# Build the Release DLL and run all 3 C++ test suites
.\build.ps1

# Also build standalone PluginFileMap.dll and EnableParentIndex.dll
.\build.ps1 -Standalone

# Verify DLL exports and PDB GUID, then pack release ZIPs into dist\
.\package.ps1
```

## License

MIT. See [LICENSE](LICENSE).
