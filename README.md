# Backup Verifier

Backup verification and synchronization for Windows in **C++17 + SDL3**.
Comparison reads the two trees (e.g. USB drive or NAS folder via SMB).
**GUI synchronization can replace and permanently delete files**, including on A
for reverse actions. Check the source, destination and deletion counts before confirming.
During a scan, synchronization or recheck, the path fields, folder pickers and
snapshot/session loaders are locked. Editing a path afterwards keeps the previous
results visible and exportable. Restore the original paths or run a new comparison
to enable synchronization and rechecks again. A bare drive letter such as `D:`
means the drive root `D:\` in the GUI and CLI.

Current state: **Phases 1-5 completed** (Win32 enumeration, indexing, presence/size comparison,
CLI, SDL3 GUI with progress and thread pool, SHA-256 for content, **NTFS MFT scanner with MFT vs Win32 benchmark,
binary snapshot with offline comparison, persistent SHA-256 cache, offline device handling, and files modified
during scan**).

Declared priority: **correctness > security > reliability > performance > aesthetics**.

Encoding note: many text files in this repository were saved with corrupted encoding; this README is
rewritten in clean UTF-8.

---

## 1. How NTFS MFT scanning works

The NTFS via **Master File Table** scanning is implemented (Phase 4) in
`src/Filesystem/MftEnumerator.cpp`. The flow is:

```text
Volume NTFS
   |--> MFT (direct $MFT file record reading)
   |--> path reconstruction (from $FILE_NAME parent reference)
   v
FileIndex
```

Approach used:

- an NTFS volume has the MFT **fragmented**: `MftStartLcn` identifies only the first extent, so the MFT
  is never read as if it were contiguous from there (it would return wrong physical records). Instead,
  record 0 (`$MFT`) is read and its non-resident `$DATA` attribute decodes the **data-runs**
  (`ParseDataRuns`); each file record is then read physically by traversing the runs in record order.
- the reconstruction is **top-down**: the `$I30` indices of every directory are traversed
  (inline entry in `$INDEX_ROOT` + INDX blocks of `$INDEX_ALLOCATION` read via the data-runs) — the
  same structure used by `FindFirstFileW` — and the `$FILE_NAME` parent-pointers act as a redundant
  source (union). v1 (sole bottom-up chain from parent-pointers) produced incorrect paths on real volumes.
- the **name** of each child is taken from the **`$FILE_NAME`** of its record with namespace priority
  **WIN32 (1)**, fallback WIN32+DOS (3), never DOS (2)/POSIX (0): `$I30` keys can be 8.3 DOS names
  of the same record (e.g. `255C81~1.TMP`), so the index key is never used as display name.
- every **FILE_REFERENCE** is treated as `record_number (48 bit) + sequence (16 bit)`, never as an index:
  for every `$FILE_NAME` and every `$I30` child, `parent.sequence == saved_sequence` is validated;
  a **stale** reference is discarded and the scan reports incomplete instead of producing false paths.
- the **root** is resolved with `FILE_ID_INFO` (Win32) in record+sequence (with
  `GetFileInformationByHandleEx`); the "self-parent" invariant is verified only when the root is
  record 5 of the volume (the only case where it holds).
- directory/reparse points come from **record header flags** (`rec+22`, bit 1 = directory, bit 2 = reparse)
  because the `fileAttributes` field of `$FILE_NAME` is not always set.
- file size comes from the **`$DATA`** attribute (resident: `contentLen` in header; non-resident:
  `realSize`) because `$FILE_NAME`'s `realSize` can be 0 for files materialized with `SetEndOfFile`.
- records no longer **"in use"** (header bit 0x0001 not set) are ignored to exclude stale (deleted)
  records; the system metafile band (records ≤ 23: `$MFT`, `$LogFile`, ...) is never exposed as a
  user entry.
- when the parser **fails to reconstruct the `$I30` of a single directory** (unreachable extension,
  corrupted INDX block, no index, or an unresolved child reference), only that directory's subtree is
  enumerated with `FindFirstFileW`/`FindNextFileW` (`EnumerateWin32Subtree`) and inserted into the
  same tree/flow: the scan remains MFT-backed everywhere else and that directory is not marked incomplete.
  An `enumerate()` returns `false` only if a directory is unreadable with **both** backends: then the
  partial `FileIndex` is discarded and rebuilt from scratch via Win32 fallback (never a partial scan
  that appears valid). `BV_MFT_DEBUG=1` in environment enables a diagnostic trace of every bail-out
  reason (default off).

The MFT is **an optimization, not a dependency**: the program continues to work if the volume is not NTFS,
if MFT access is unavailable, if privileges are missing, if the volume is remote. In all these cases
Win32 fallback is used (see point 4).

## 2. Supported filesystems

| Source                         | Scanner                        |
|--------------------------------|--------------------------------|
| Local NTFS volume              | MFT (Phase 4) / Win32 fallback |
| Local non-NTFS (FAT/exFAT...)  | Win32 enumeration              |
| SMB / NAS (UNC, `\\nas\share`) | Win32 enumeration (via SMB)    |

Filesystem detection happens automatically (`GetVolumeInformationW`); the backend can also be selected
manually (`--enum auto|win32|mft` and GUI toggle). If direct MFT access fails, safe fallback is used.

## 3. When the MFT is used

By default (`backend=Auto`): source and destination **local**, volume **NTFS**, MFT access **available**
(requires an elevated process for raw reading). In every other case it falls back to Win32. No undocumented
hacks; no risk of corrupting the filesystem (all reads are `GENERIC_READ`).

## 4. When Win32 fallback is used

`Win32Enumerator` (src/Filesystem/Win32Enumerator.cpp) does an iterative visit with
`FindFirstFileW`/`FindNextFileW`:

- long paths via `\\?\` prefix (UNC-aware: `\\?\UNC\...`);
- hidden and system files included;
- **reparse point** directory junctions/symlinks registered but **not followed**, guaranteeing no loops;
  file symlinks are reported as entries;
- per-directory errors reported and scan continues.

## 5. How comparison works

Identification is by **relative path** to the root:

```text
D:\Backup\Foto\2025\foto001.jpg     ->  Foto\2025\foto001.jpg
\\NAS\Backup\Foto\2025\foto001.jpg  ->  Foto\2025\foto001.jpg
```

Pipeline (`ScanController`):

```text
Source enumeration -> FileIndex (in memory)
Destination enumeration (streaming, not indexed) -> FileComparator
```

- source is indexed once;
- destination is traversed **without** building a second index (memory limit);
- each destination entry is compared by relative path and removed from the index as it matches
  (matched); what remains is exactly the "missing" set.

Modes:
- **Presence**: only path existence.
- **Size**: presence + size (never reads content).
- **Content** (Phase 3): every file with same path **and** same size is hashed (SHA-256) and compared.

Classified results: `Identical`, `Missing` (source only), `Extra` (destination only),
`SizeMismatch`, `ContentMismatch`, `ReadError`, `AccessDenied`, `ChangedDuringScan`
(Phase 5: file changed between enumeration and content verification).

Memory/speed optimizations:
- destination is streamed (never a second index);
- **identical** entries are only counted; the `problems` vector contains only non-identical (or error) entries;
- **non-empty** missing/extra directories are not reported individually (children suffice);
  only empty directories are reported;
- `unordered_map` for the index; key = "folded" path (case-insensitive), value = `FileEntry` with
  original path (for display/export).

### Case policy

Windows/SMB are case-insensitive. By default the comparison is **case-insensitive**: the key is the path
converted to UPPERCASE with `LCMapStringEx` (locale-invariant). With `--case-sensitive` the key is
the exact path.

## 6. How hashing works

Phase 3: streaming in 1–8 MiB blocks, SHA-256 via Windows CNG (`BCrypt`); a file is not hashed if already
recognizable as different from its size. The hash worker pool is configurable (`Auto`, 1, 2, 4, 8, 16) and
the automatic choice depends on the I/O class of the two roots (local-local, local-network, network-network).

## 7. How concurrency is managed

Configurable thread pool (see `Threading/ThreadPool.{h,cpp}` and `IoClass.h`).
No thread per file: workers process files from a shared queue during the hashing phase.

## 7b. Phase 5 — snapshot, offline comparison, export, cache, advanced errors

### Binary snapshot and offline comparison

The source index can be serialized to disk with `--snapshot-out <file>` (compact binary BVSI format,
magic `0x49535642` v2; the reader also accepts v1).

Snapshots, hash caches and CSV/JSON exports are streamed to a unique temporary file
in the destination directory. The writer flushes and closes it before replacing
the requested file. Allow enough space for both versions. An interrupted process
can leave a `.bv-*.tmp` file. Durability depends on the filesystem and storage device.
In **Content** mode the source is first hashed and the snapshot incorporates SHA-256 digests for each entry.

With `--compare <snapshot> --dest <dest>` the source is not read at all: the index and footprints are
loaded from the snapshot and only the destination is verified (useful when the first device is not connected).
If the snapshot contains no footprints, Content verification is **degraded to Size** (explicitly signaled).

The same offline comparison is available in the **GUI** with the **LOAD SNAP.** button
(the source field is disabled and shown as `[snap] <file>`; a second click restores online mode).

##### BVSI v2 binary format specification

All integers are **little-endian**. `uN` = unsigned N-bit integer; a string is `u64 length + length bytes UTF-8`
(nul terminator never).

```text
Header:
  magic            u32  0x49535642            ("BVSI")
  version          u32  2
  caseSensitive    u8   0 = case-insensitive, 1 = case-sensitive
  sourceRoot       str  absolute source root (UTF-8)
  files            u64  file count (informative; recalculated on read)
  dirs             u64  directory count (informative)
  bytes            u64  total size (informative)
  count            u64  entry count (must be ≤ 2^31)

Entries (repeated `count` times):
  path             str  relative path to root (UTF-8, ≤ 2^24 bytes)
  size             u64  file size
  lastWriteTime    u64  FILETIME last modification
  attributes       u32  Win32 attributes (FILE_ATTRIBUTE_*)
  fileId           u64  FileId (informative only)
  isDirectory      u8   0/1
  hasHash          u8   0/1
  reparseKind      u8   ReparseKind value (v2)
  linkTarget       str  UTF-8 target, empty for regular files (v2)
  digest           32 byte SHA-256 (only if hasHash == 1)
```

Robustness constraints applied on read: `magic`/`version` must match, every `count` and `pathLen` has a
sanity bound (disproportionate entries+paths cause the file to be rejected as corrupt); a file truncated
mid-entry is rejected. Header statistics are informative: recalculated at each `addEntry` of every entry.
The format is intended stable, but `version` allows future non-retrocompatible evolutions.

Layout with offsets and sizes (all little-endian):

| Field        | Offset          | Bytes  | Description                       |
|--------------|-----------------|--------|-----------------------------------|
| magic        | 0               | 4      | `0x49535642` ("BVSI")             |
| version      | 4               | 4      | 2 (also reads 1)                  |
| caseSensitive| 8               | 1      | 0/1                               |
| sourceRoot   | 9               | 8 + L  | u64 length + L bytes UTF-8        |
| files        | 17 + L          | 8      | informative                       |
| dirs         | 25 + L          | 8      | informative                       |
| bytes        | 33 + L          | 8      | informative                       |
| count        | 41 + L          | 8      | entry count (≤ 2^31)              |

Where `L` = `sourceRoot` length. Entries follow immediately after the header; for each entry
(`len` = path length), relative offsets from the start of the entry:

| Field         | Relative offset | Bytes                | Description                    |
|---------------|-----------------|----------------------|--------------------------------|
| path          | 0               | 8 + len              | u64 length + path UTF-8        |
| size          | 8 + len         | 8                    | file size                      |
| lastWriteTime | 16 + len        | 8                    | FILETIME last modification     |
| attributes    | 24 + len        | 4                    | `FILE_ATTRIBUTE_*`             |
| fileId        | 28 + len        | 8                    | informative only               |
| isDirectory   | 36 + len        | 1                    | 0/1                            |
| hasHash       | 37 + len        | 1                    | 0/1                            |
| reparseKind   | 38 + len        | 1                    | link type                      |
| linkTarget    | 39 + len        | 8 + T                | length + T bytes UTF-8         |
| digest        | 47 + len + T    | 32 (if hasHash)      | SHA-256                        |

A v2 entry occupies `47 + len + T + (hasHash ? 32 : 0)` bytes. In v1 both
link fields are absent and the optional digest starts at `38 + len`.

### Export CSV / JSON

`--export <file>` writes non-identical entries after scanning. Format inferred from extension
(`.json` = JSON, otherwise CSV) or forced with `--export-format`.
CSV: UTF-8 with BOM (Excel), columns `status,path,size_source,size_destination,hash_source,
hash_destination`, RFC 4180 escaping (comma/quote/newline in names).
JSON: streaming array (one entry at a time, limited memory), RFC 8259 escaping, no BOM; with JSON export
the `slowest_dirs` section is also included (see below).

Directory slower (top-N)

At the end of the scan the CLI prints the directories that took the most time, top 15 per column and
per side (A = source, B = destination), without summing different columns.
`list` and `walk` are top-N **exact** measured directories; `hash` is a top-N **estimated** (see below):
- `listSeconds`: time of FindFirst/FindNext syscalls for directory (Win32 backend);
- `walkSeconds`: time of $I30 resolve + walk-step for directory (MFT backend; **not**
  a pure listing, hence the different name);
- `hashSeconds` (Content mode only): sum of `FileTimings.totalTicks` of files actually read+hashed
  under each directory parent. Hash cache hits are excluded (cost ~zero) and counted separately as global
  `hash cache hits (total run)`, not per-directory.
The `hash` column uses a bounded aggregation (Space-Saving, 64 counters per side): the shown order is
for estimation and may differ from actual for close values; memory constraint is intentional. In offline
the A side comes from the index/snapshot (not from filesystem) and remains without timing; no timing is
saved in the snapshot. The same section is exported in JSON as `slowest_dirs` (`list_a/walk_a/list_b/walk_b/
hash_a/hash_b` + `hash_cache_hits`); CSV export remains unchanged.

### Partial content verification (heuristic)

In Content mode, `--verify-percent <1-100>` (default 100) reads only a fraction of each file above 2 MiB
and `--verify-pattern <edges|center|random>` (default `edges`) chooses the sampling: head+tail, MiB-aligned
central block, or one of the two randomly chosen once per run. Below threshold or at 100% reading is always
complete. `IDENTICO_PARZIALE` means "no difference in the read parts" (counted, not listed) and **does not**
equate to full verification; found differences become `CONTENUTO_DIVERSO_PARZIALE` with actual percentage/pattern.
The cache key includes the actual level (full reads always share the 100/Edges key); snapshot and offline
comparisons always read fully. The JSON reports the run-level section `verify` (`mode`, `percent_requested`,
`pattern`, `random`). The GUI offers three pattern toggles + draggable percentage slider with internal %
and -/+ keys from 1% (0% = Size only) and a run-level banner when the read was actually partial.

### Persistent hash cache

`--hash-cache <file>` reuses SHA-256 digests with a key that includes the absolute path,
size, last-write time, effective verification level and the current file version
(volume serial, file ID and Windows change time). If the version is unavailable,
the file is read without a cache hit. Cache format v3 includes a checksum.
Legacy caches are ignored and rebuilt when new hashes are available. An unreadable,
corrupt or unrecognized cache is preserved and reported. Unchanged caches are not rewritten.

A cache hit reuses the saved digest without reading the file contents again.
Silent corruption (bit rot) that leaves the version metadata unchanged can
therefore go undetected. For an integrity check, run a fresh 100% Content
comparison without `--hash-cache` or `--resume`. Windows and the storage
device may still serve reads from their own caches.

### Advanced errors

- **File modified during scan** (`ChangedDuringScan`): hashing checks enumeration
  metadata against the open file and rechecks it after reading. Content hashing
  opens regular files with read sharing only. A conflicting writer can produce an
  access error, and observed changes invalidate the verdict.
- **Device disconnected** (NAS/USB during operation): Win32 disconnection errors (59, 64, 67, 995, 1167,
  1222, 1231, 1236) abort enumeration and are reported for re-verification; `ACCESS_DENIED` (SMB ACL) is
  not considered a disconnection.

## 8. Known limitations

- Size and content verification cover the unnamed data stream only. Windows
  may copy NTFS alternate data streams (ADS), but differences in named streams
  are neither detected by comparison nor verified after copying.
- Live comparisons and synchronization require separate, non-nested roots.
  The GUI and CLI check before comparison; the executor checks again before
  applying any plan. The checks resolve paths and compare volume and directory
  IDs with ancestors where available. Aliases across network shares may escape
  detection if the server presents different IDs or hides parent directories.
  Avoid exposing the same tree through multiple shares. Offline snapshot
  comparisons are unaffected.
- A directory junction or symlink chosen as a scan root is read through Win32.
  Directory reparse points found below the root are reported as single entries.
- An error on a directory (e.g. access denied) prevents seeing its children:
  the directory is reported with `ReadError`/`AccessDenied` and children are not counted.
- Raw MFT reading requires an **elevated** process (admin / `SeBackup`); without it the MFT backend
  reports "unavailable" and Win32 fallback is used.
- The snapshot incorporates digests only if captured in Content mode; a "Presence"/"Size" snapshot
  allows only presence/size comparison (degraded).
- Offline comparison is based on the state at snapshot time: files modified on the first device after
  capture are not detected (requires re-capture).
- UNC tests executable only with a true network share.

---

## Compilation

### With MSYS2 / MinGW-w64 (used in this repository)

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_CXX_COMPILER=C:/msys64/mingw64/bin/g++.exe
cmake --build build
ctest --test-dir build --output-on-failure
```

Produced executables in `build/bin/`:
- `bv_cli.exe` — CLI verifier
- `bv_tests.exe` — test suite
- `bv_testgen.exe` — test tree generator
- `bv_mftbench.exe` — MFT correctness vs Win32 benchmark
- `bv_mftprobe.exe` — MFT/record NTFS diagnostics
- `bv_mftdiag.exe` — MFT vs Win32 comparison on real volume + probe (elevated)

For `bv_mftdiag --churn` and generated MFT benchmarks, `--root` specifies an existing
parent for a new test directory. Use a disposable local directory outside backup trees.
The churn cycles delete only newly created test subdirectories.

#### SDL3 GUI (Phase 2)

```powershell
pacman -S mingw-w64-x86_64-sdl3 mingw-w64-x86_64-sdl3-ttf
cmake -S . -B build_gui -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_CXX_COMPILER=C:/msys64/mingw64/bin/g++.exe `
    -DCMAKE_PREFIX_PATH=C:/msys64/mingw64 -DBUILD_GUI=ON -DBUILD_TESTS=ON
cmake --build build_gui
```

GUI executable: `build_gui/bin/bv_gui.exe`. The packaged `bin/` used by the profiling
scripts is updated separately. At startup the GUI must find the SDL DLLs: add
`C:\msys64\mingw64\bin` to PATH or copy them next to the `.exe`.

The GUI runs the scan on a separate thread, shows progress, progress bar, AVVIA / PAUSA / SNAPSHOT /
ESPORTA CSV / **CARICA SNAP.** (offline comparison), the **"Salva progressi"** checkpoint settings
and hover tooltips explaining each action button, the filterable
problems list (All / Identical /
Missing / Extra / Size / Content / Errors / **Timelines**) with scroll (mouse wheel +
draggable sidebar scrollbar: drag the thumb or click on the track) and the choice of the **enumeration
backend** (Auto / Win32 / MFT). Every result row carries a checkbox in the fixed left gutter;
shift-click on a checkbox selects the whole range from the last clicked row to that one. The
selection bar above the list has a tri-state "Seleziona visibili" checkbox, "Deseleziona", the
selected-row count and the "Azioni sui selezionati" menu. It includes directional sync, the
applicable per-row sync commands and "Riscansiona selezionati". The latter rechecks selected files
with the current verification settings, skips directory rows and keeps completed results if
interrupted. The menu includes selections from other filters. The comparison mode is chosen only
from the verification slider
(0% = Size, 1-99% = Partial Content, 100% = Full Content): Presence and case-sensitive remain available
only from CLI. The Timelines view shows the slowest directories of the run (A/B selector,
Enumeration + Hash panels with "Top-N estimated" note for hash, global hash cache hit count;
in offline the A side explains it comes from the snapshot). At the top the "MatchTable live" section
shows in real time, with two dynamic scale bars, A/B elements waiting to match, peaks, backpressure
threshold as a tick (text only if beyond scale) and the backpressure state (active/inactive,
interventions, total and maximum wait). Every row shows the **full path** of the file
(`FileResult.fullPath`: root + relative path, with only the filename in bold; Missing → source side,
Extra → destination side, errors → failed side if single, otherwise destination as fallback).
Right-click on a row opens a menu with "Open A in Explorer" and/or "Open B in Explorer" (A = source,
B = destination; only the row whose path exists) which opens the file's folder selected in Explorer.
The "Riscansiona" entry (only on live scan file rows) re-verifies that single file with the current GUI
settings (percentage/pattern current, not those of the original scan) and updates the row, without
re-running the full scan. In offline comparison the source does not exist: source line paths show the
registered paths from the snapshot. The SNAPSHOT button captures the source index into a binary file;
EXPORT CSV saves non-identical entries of the last scan (native Windows save dialogs). LOAD SNAP.
opens a selection dialog and verifies **only the destination** against the snapshot (the source is not
read): a second click or choosing a source with Browse returns to online mode.

**Salva progressi** is enabled by default. Checkpoints are written to `%LOCALAPPDATA%\CheckSyncFiles\tmp`
when either threshold is reached (default **1000 entries** or **120 s**). A zero threshold disables
that trigger; setting both to zero leaves only the final automatic save. **Cambia cartella…**
saves a different location for future automatic checkpoints. Starting a comparison removes older
app-managed temporary checkpoints from those folders while keeping the checkpoint being resumed.
Use **Pausa e salva** to keep a permanent copy. Checkpoints must be outside both compared trees.
If a periodic checkpoint write fails, the GUI stops the comparison and reports the cause and
path. It arms **RIPRENDI** with the last usable checkpoint, if any. The interrupted results
cannot be used for sync or trigger standby. A failure during the final save still leaves the
completed results usable. Keep the `.bvss` context and matching `.bvj` journal together.

During a comparison, **PAUSA → Pausa e salva** opens the save dialog, even if automatic checkpoints
are off. Cancelling the dialog leaves the comparison running. After saving, the GUI confirms that
the PC can be switched off and **RIPRENDI** starts from that session without another file dialog.
**Interrompi senza salvare** stops without writing a final checkpoint; existing automatic checkpoints
remain available. After reopening the GUI, **RIPRENDI** lets you select a `.bvss`; pressing **RIPRENDI**
again starts it. Right-click **RIPRENDI** while a session is armed to choose another file or
clear the pending resume. Cancelling the file picker leaves the previous session armed.
Unchanged entries can be reused; unfinished or changed entries are checked again.
**AVVIA** starts a fresh comparison. A resumed offline comparison still requires its original input
snapshot.

“Standby alla fine” applies to the current scan or synchronization. When idle,
checking it only affects future runs. The setting stays checked until you clear it.
Normal comparisons, including those using a loaded snapshot, request sleep
even with file errors or unreadable subfolders. Unreadable subfolders still
block synchronization. A snapshot capture requests sleep even when listing,
hashing or writing the snapshot fails. An unsuccessful capture leaves any previous
snapshot intact. An incomplete resume due to unreadable folders still prevents sleep. Syncs also
request sleep after failed actions or a disk-full stop. Manual cancellation,
aborted scans, rejected roots, empty plans and individual rechecks do not
trigger sleep. The sync summary appears after waking.

Regardless of the checkbox, GUI scans, rechecks, syncs and CLI scans ask Windows
to prevent idle sleep while working. Display timeout and manual sleep remain available.

### Sincronizzazione (A -> B, solo GUI live)

The right-click menu also offers per-row sync actions (live results only, never
with a snapshot): "Copia A -> B" / "Copia B -> A", "Sostituisci con A -> B" /
"Sostituisci con B -> A" (files and links), "Elimina da B", "Crea cartella in
B", "Crea link in B", "Elimina cartella/link da B". Single-row deletes and
replacements require confirmation (default: No). Deletions bypass the Recycle
Bin. The SINCRONIZZA button makes B equal to A: it builds a plan
(create dirs -> delete files/links -> delete dirs deepest first -> copy/replace
files -> create/replace links), shows a summary with counts, estimated
bytes and non-syncable items, and runs only after confirmation, with a
determinate progress bar, current operation, INTERROMPI to stop, and a final
report (completed/failed/skipped). Errors are collected and independent actions
continue; user cancel and disk-full stop the plan (completed actions stay, no
rollback, no backup: destructive steps run only after your confirmation).
Successful actions retire their row through the same updater as "Riscansiona".

Group sync ("Sincronizza A -> B" / "Sincronizza B -> A" in "Azioni sui selezionati")
applies exactly the same per-row matrix to the checked rows only. Ancestor
directory cleanup considers every row of the result set. Each file and link
requires its own action. Cleanup only removes empty directories, deepest
first, and preserves directories still present on the source side.
Explicit group commands (for example "Copia A -> B" or "Elimina da B") show the number of applicable
selected rows. Confirmation lists incompatible rows as skipped, and the command does not schedule
ancestor directory cleanup.

A listing error on either side makes the comparison incomplete and blocks
synchronization. When Win32 can identify the unreadable subtrees, the live
comparison keeps matched results and Missing/Extra outside those subtrees.
Unmatched entries within the subtrees are excluded and counted. JSON exports
include `complete`, `listing_gaps` and `suppressed_under_gaps`.
A failed source listing cannot be saved as a snapshot. Restore access and
repeat the comparison before synchronizing.

Links are tree elements, never followed: file/dir symlinks and junctions are
compared by (kind, target) — absolute targets inside their own root compare
equal when mirrored and are rebased on write — created, replaced and deleted as
units. Other/unknown reparse tags are reported as read errors and never synced.
The executor checks both paths against the scan before each action, including
expected absence, type, file size and available last-write times. It rejects
reparse points at a root or along the path below it. Copies use a unique
`.bvtmp_` sibling and require space for the whole new file. The old regular
file stays in place until the copy passes validation and the rename succeeds.
Full content mismatches also trigger SHA-256 checks on the staged copy and
the old destination before replacement.

**Forza flush** (below SINCRONIZZA) defaults to ON at each launch. For each
regular file copied, Windows must acknowledge `FlushFileBuffers` on the staged
file before publication. A failed flush prevents that copy from being published.
It cannot undo earlier actions, including deletions for type changes. OFF skips
this extra flush and may speed up small-file batches. The setting is fixed for
the duration of a sync and does not change checkpoint or export behavior.
Hardware and network storage determine actual power-loss protection.

Before any action, the executor checks the total bytes to copy against available
space. A known shortage (including zero available bytes) blocks the whole plan.
If the space query fails, execution proceeds and a disk-full error stops the plan.

Keep both trees idle during synchronization. Entries without full hashes
(including Extra files) can change undetected if size and timestamp are
preserved. Path checks cannot exclude every concurrent rename. Type changes
and link replacements may remove an old entry before creating its replacement.
There is no transaction across actions. After an interruption or failure,
repeat the scan. Leftover `.bvtmp_*` files in the destination can appear as Extra.

### With Visual Studio / MSVC and CMake (Windows 11)

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Or opening the project folder directly in Visual Studio 2022 (CMSIS detects `CMakeLists.txt`).
The code uses only standard C++17 + Win32 APIs.

---

## CLI usage

```text
bv_cli --source <path> --dest <path> [--mode presence|size|content]
       [--case-sensitive] [--enum auto|win32|mft] [--threads N] [--progress]
       [--list-problems [--limit N]] [--profile-hash] [--profile-hash-jobs N]
       [--verify-percent <1-100>] [--verify-pattern edges|center|random]
        [--snapshot-out <file>] [--compare <snapshot>] [--hash-cache <file>]
        [--session-out <base>] [--resume <base>]
        [--checkpoint-rows <N>] [--checkpoint-secs <N>]
         [--export <file>] [--export-format csv|json] [--help]
```

Exit codes: `0` for a completed run (comparison differences are reported in the results),
`1` for invalid arguments (including identical or nested roots), `2` for an incomplete
scan or an unreachable root, and `3` for failure to
write a requested export, snapshot or session after a completed scan, or a cache error.

Use distinct file paths outside both live trees for exports, caches, snapshots and
sessions, including `.bvj` and `.bvss.prev` sidecars. Overlapping outputs are rejected
with code `1`. A resume may update its own session. Content snapshot capture fails
if a regular file cannot be hashed, preserving any previous snapshot. For offline
comparison of a metadata-only snapshot, JSON records `mode_requested`,
`mode_effective` and `degraded`. `complete` describes scan completion; `verify.mode`
under `slowest_dirs` is `none` when content verification is disabled.

New sessions use schema 3: a common generation links each journal record to its
context. A mismatch forces re-verification. Versions predating schema 3 cannot
read new sessions. Schema 1 and 2 sessions still load with a verified journal prefix,
and Content verdicts without the required
version evidence are reverified when resumed. If the initial enumeration
is incomplete, the resume stops. If an unreadable subtree is found only
during the second pass, earlier rows outside that subtree can still be reused
and the final comparison stays incomplete.

During a long scan with `--session-out`, `--checkpoint-rows N` and/or
`--checkpoint-secs N` flush finalized rows to the session files periodically,
so a crash, reboot or cancellation loses at most one interval of work; the
interrupted session stays resumable with `--resume`. Cancelling a run with an
active `--session-out` still saves whatever was finalized (`Interrupted`
state). Roots are remembered: `--resume <base>` fills in a missing `--source`
/ `--dest` from the session file (explicit flags always win). Every save
accumulates wall time (`runMillis`), so a resumed run reports time since the
very first run as well as its own. A resumed run can itself refresh the snapshot (`--resume` with
`--snapshot-out`) or verify offline against one (`--resume` with `--compare`):
in the offline case the source device is not needed and remainder digests come
from the snapshot.

Examples:

```powershell
# normal verification with export and cache
bv_cli --source D:\Backup --dest \\NAS\Backup --mode content --enum auto `
       --list-problems --hash-cache C:\temp\hash.bin --export C:\temp\out.csv

# source snapshot (content + digest)
bv_cli --source D:\Backup --mode content --snapshot-out D:\snap\backup.bin

# offline verification against snapshot (first device not needed)
bv_cli --compare D:\snap\backup.bin --dest E:\Backup --mode content

# resumable session: save every finalized row, then skip unchanged files
bv_cli --source D:\Backup --dest E:\Backup --mode content --session-out D:\sess\run1
bv_cli --source D:\Backup --dest E:\Backup --mode content --resume D:\sess\run1
```

## Test tree generator

```text
bv_testgen <root> [--fixture] [--differing] [--stress N] [--large MB]
```

- `--fixture`: an tree identical to itself;
- `--differing`: creates `src/` and `dst/` with known differences;
- `--stress N`: N small files distributed across 100 directories;
- `--large MB`: sparse files from MB MiB in `src/` and `dst/`.

## Test results

Run `ctest --test-dir build -V` to see individual results. `bv_tests` reports
passed/executed, failures, skips and total registrations. Check `[SKIP]` lines:
raw MFT tests need an elevated process on NTFS. Symbolic link tests require
permission to create symlinks (e.g. Developer Mode or an elevated process).
ACL tests probe for the expected denial before checking the application.
CTest runs the unit suite and CLI regression script separately.

## Structure

```text
src/
  main_cli.cpp            CLI (Phase 1)
  main_gui.cpp            entry GUI SDL3 (Phase 2)
  ScanController.h/.cpp   orchestration scan (chooses/fallback backend)
  Filesystem/             enumeration, file index, BVSI and atomic output
  Sync/                   planning, validation, execution and staged copies
  Session/                checkpoints, recovery and resume
  Profiling/              directory and hash timings
  Export/                 CSV and JSON writers
  Errors.h                device disconnect error detection (Phase 5)
  UI/AppUI.{h,cpp}        SDL3 GUI (render, input, scan thread)
  UI/Utf.{h,cpp}          UTF-8/16 conversion for SDL
  Threading/ThreadPool.{h,cpp}, IoClass.h
  Hashing/
    Sha256.cpp            SHA-256 CNG/BCrypt (Phase 3)
    HashCache.h/.cpp      persistent SHA-256 cache (Phase 5)
    HashUtil.h            hash computation utilities
    PartialRead.h         partial content read planning (Phase 5)
  Comparison/
    ScanMode.h            Presence / Size / Content
    ComparisonResult.h    Status, FileResult (with fullPath: dest for Extra,
                          source for Missing, failed side for errors),
                          Stats, ResultSet
    FileComparator.h/.cpp live and offline comparison (Phase 5)
    SingleVerify.h/.cpp   selected file verification
    ConcurrentComparer.h  per-shard concurrent comparison orchestration
    MatchTable.h          live match table with throttle, backpressure,
                          cancellation and pending/peak tracking
  ScanOrchestrator.h/.cpp scan lifecycle: start/finish/cancel/reap workers
  Util/
    StrictNumbers.h       strict numeric parsing, overflow protection
tests/
  TestHarness.h, TestTree.h/.cpp, test_main.cpp
  TestHelpers.h/.cpp      shared fixtures and cleanup
  test_session.cpp, test_resume.cpp, test_reparse.cpp, test_sync.cpp, test_ui_logic.cpp
  test_hash.cpp           hash unit tests (Phase 3)
  test_orchestrator.cpp   orchestrator test suite (Phase 5)
  test_pathutil.cpp       path utility unit tests
  test_index.cpp          file index case-policy unit tests
  test_threadpool.cpp     thread pool unit tests
  test_scan.cpp           enumeration and compare unit tests
  test_mft.cpp            MFT synthetic parser and merge unit tests (Phase 4)
tools/
  testgen.cpp, mftbench.cpp, mftprobe.cpp, mftdiag.cpp
```

## Roadmap

All development phases (1-5) have been completed. The project is feature-complete with:
- CLI verification (Phase 1)
- SDL3 GUI with progress, filtering, thread pool, stop (Phase 2)
- SHA-256 content hashing (Phase 3)
- NTFS MFT scanner + MFT vs Win32 benchmark (Phase 4)
- Binary snapshot + offline comparison, persistent cache, device handling, files modified during scan (Phase 5)

Further work may include UI enhancements, additional filesystem support, or performance optimizations,
but the core verification pipeline is complete.

The detailed structure is also in `HANDOFF.md`.
