# Faster Save & Startup Loading

Faster Save & Startup Loading (`FasterSaveAndStartupLoading.dll`) is an open-source SKSE64 plugin that fixes two bottlenecks I found while profiling LoreRim and Nolvus Awakening. One DLL covers Skyrim SE `1.5.97`, AE `1.6.x`, and AE `1.7.x`.

- No ESP, no scripts, and nothing written to your save. You can add or remove it mid-playthrough.
- No Address Library required. The DLL declares `kVersionIndependent_Signatures` and `kVersionIndependentEx_NoStructUse` for AE, plus `SKSEPlugin_Query` for SE `1.5.97`. `PluginFileMap` walks `SkyrimSE.exe`'s import table at runtime, and `EnableParentIndex` verifies the exact machine-code layout in `.text`.
- Built-in verification. Both modules check their work against the vanilla engine while you play and log exact counters to `FasterSaveAndStartupLoading.log`. If anything ever disagrees, that module turns itself off and falls back to vanilla for the rest of the session.

---

## Measured results

The A/B wall-clock numbers below come from back-to-back warm runs on a Ryzen 7 5800X3D with 32 GB RAM using my standalone prototype builds before I combined them into one DLL. I then ran the final combined `1.0.0` DLL through full playtests on both modlists, covering startup, save loading, saving, and clean exit, with 0 mismatches and 0 crashes.

### 1. PluginFileMap, for faster save loads

When you load a long playthrough, Skyrim re-reads records from your `.esm`, `.esp`, and `.esl` files using millions of small `fseek`, `ftell`, and `fread` calls of about 2 KB each. `PluginFileMap` maps read-only binary plugin files into memory with `MapViewOfFile` and serves those reads directly from RAM instead of hitting C stdio millions of times.

**A/B warm-cache save-load timings (standalone prototype builds):**

| Modlist and save | Runtime | Active plugins | Off | On | Delta | Session reads served | Mismatches |
|---|---|---|---|---|---|---|---|
| LoreRim Save174 | AE `1.6.1170` | 3,422 | 26.0 s | **18.0 s** | **-8.0 s (-31%)** | 1.92M (4.08 GiB, incl. data load) | 0 (27,432 checked) |
| Nolvus Awakening Save10 | SE `1.5.97` | 3,688 | 56.8 s | **44.5 s** | **-12.3 s (-22%)** | 2.30M (4.78 GiB, incl. data load) | 0 (28,903 checked) |

**Combined `1.0.0` release playtests covering launch, save load, saving, and exit:**
- LoreRim on `1.6.1170` with SKSE `2.2.6`: 3,502 files mapped totaling 1.04 GiB, 729,137 reads totaling 2.14 GiB, 22,770 UCRT checks, 0 mismatches.
- Nolvus Awakening on `1.5.97` with SKSE `2.0.20`: 3,717 files mapped totaling 1.08 GiB, 320,579 reads totaling 1.36 GiB, 21,174 UCRT checks, 0 mismatches.

**When this helps and when it does not:**
- You will see the biggest drop on large load orders, 1,000 to 4,000+ plugins, with mid-to-late-game saves that re-read millions of modified plugin records.
- Do not expect much on small load orders or fresh character saves. On a brand-new Nolvus save I tested, Skyrim only did about 0.2M plugin reads and spent almost all of its time loading 13 GiB of textures and LOD. On a cold Windows file cache, disk reads and Windows Defender still dominate.
- Active plugins stay mapped as roughly 1 GiB of read-only file-backed virtual address space while Skyrim runs. Windows can reclaim clean file-backed pages without touching the pagefile, though it will not let another tool overwrite or delete active `.esm`, `.esp`, or `.esl` files until the game closes.

### 2. EnableParentIndex, for faster startup

During plugin data load, Skyrim inserts every reference with an enable parent (`XESP`) into its parent's `ExtraEnableStateChildren` singly-linked list, walking the entire list from the head every time to check for duplicates. Heavy modlists commonly disable tens of thousands of references by parenting them to the player, `Skyrim.esm|0x000014`. On LoreRim, that list hits 52,398 children, over 1.3 billion pointer steps. On Nolvus Awakening, it hits 38,664 children.

`EnableParentIndex` keeps a per-list hash set during data load. When a handle is not in the list yet, it temporarily hides the tail by setting `head->next = nullptr`, lets Skyrim's own function check 1 node and do its normal allocation and head-insert, checks that the new head and moved handle look right, and hooks the tail back up. The finished list uses the exact same nodes and allocator as vanilla. By default, `ActiveAfterDataLoad=0` turns it off and frees all hash-set memory at `kDataLoaded` so gameplay runs vanilla.

| Modlist | Runtime | Vanilla cost | With optimization | Walks skipped | Largest parent list | Mismatches |
|---|---|---|---|---|---|---|
| LoreRim | AE `1.6.1170` | 40.4 s (A/B Loading Menu to `kDataLoaded`) | **36.9 s (-3.5 s)** (A/B) | 86,548 | 52,398 | 0 (5,385 checked) |
| Nolvus Awakening | SE `1.5.97` | ~2.3 s walk in stack profiler | **0.139 s** wrapper time (`1.0.0` live run) | 74,729 | 38,664 | 0 (5,200 checked) |

---

## Requirements and install

- SKSE64 matching your Skyrim build: `2.0.20` for SE `1.5.97`, `2.2.x` for AE `1.6.x`, or `2.3.x` for AE `1.7.99` and `1.7.104`.
- Address Library is not required.
- Install with MO2 or Vortex like any normal SKSE plugin. The archive places `FasterSaveAndStartupLoading.dll` and `FasterSaveAndStartupLoading.ini` inside `SKSE\Plugins\`.

## Configuration

Edit `SKSE\Plugins\FasterSaveAndStartupLoading.ini` if you want to disable one module or change the verification rate.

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

Keep `ActiveAfterDataLoad=0` unless you are testing something specific. Gameplay rarely calls `AddChild`, and turning it off at `kDataLoaded` frees the index memory and avoids tail-hiding during live play.

## Reading your log

After a session, open `FasterSaveAndStartupLoading.log`:
- Steam: `Documents\My Games\Skyrim Special Edition\SKSE\FasterSaveAndStartupLoading.log`
- GOG: `Documents\My Games\Skyrim Special Edition GOG\SKSE\FasterSaveAndStartupLoading.log`

A healthy log shows:
- `[EnableParentIndex] installed: AddChild +0x...; wrapped 2 of 2 call sites [...]; ActiveAfterDataLoad=0`
- `[PluginFileMap] installed: ... stdio import slots patched atomically`
- `[EnableParentIndex] SUMMARY at kDataLoaded: on, ... MISMATCHES 0`
- `[PluginFileMap] SUMMARY at kPostLoadGame: on, ... MISMATCHES 0, pageErrors 0, iatTamper 0`

If another plugin already hooked Skyrim's stdio import table before `kMessage_PostPostLoad`, the log names the conflicting DLL and disables only `PluginFileMap` while `EnableParentIndex` keeps working. If a slot gets overwritten later in the session, the sampled watchdog catches it on the next checked read or SKSE lifecycle summary, logs the DLL name, disables `PluginFileMap`, and hands all tracked streams back to UCRT. If a future Skyrim update changes `AddChild`, `EnableParentIndex` disables itself and leaves `PluginFileMap` alone.

## Compatibility

- **LoadAccel.** Tested together on LoreRim and Nolvus with 0 mismatches. LoadAccel indexes `TESForm` source-file tables and large references, so the two plugins touch completely separate parts of the loader.
- **SSE Engine Fixes.** Tested together on LoreRim and Nolvus. `PluginFileMap` does not replace Skyrim's own `FILE*` handles, so keep `MaxStdio = 8192` enabled on 512+ plugin load orders.
- **S.L.A.C.K.** Separate target. S.L.A.C.K. speeds up `.skse` cosaves inside `skse64_*.dll`, while `PluginFileMap` speeds up `.esm`/`.esp`/`.esl` reads during `.ess` save loads.
- **Faster USVFS.** Tested together on LoreRim and Nolvus with 0 mismatches.
- **SLOPPY Save Corruption Fix (`StreamCeilingFix.dll`).** Both SLOPPY and `PluginFileMap` hook `SkyrimSE.exe`'s stdio IAT. Published SLOPPY patches during `SKSEPlugin_Load`, and `PluginFileMap` defers its install to `kMessage_PostPostLoad`, so `PluginFileMap` yields to SLOPPY while keeping `EnableParentIndex` active. Pick SLOPPY if you hit the 8,192 open-stream ceiling; use `PluginFileMap` with SSE Engine Fixes and `MaxStdio = 8192` if you stay under 8,192 streams and want faster save loads.

## Source code

The full C++20 source, CMake scripts, and automated C++ tests are open source under the MIT License on [GitHub](https://github.com/theosw/FasterSaveAndStartupLoading).
