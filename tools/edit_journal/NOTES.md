# Edit journal: Phase 0 notes

Base: tag `10.0.7` (`69cafb907e`), branch `edit-journal`; ported to `11.0.0-rc1` (`119962927d`)
on branch `edit-journal-11` (see "Port to KiCad 11" at the end). Corrections to the design doc
(docs/features/KiCad Edit Journal - Design Doc.pdf) are marked **Correction**.

## Build

The host (Ubuntu 22.04) cannot build 10.0.x: libgit2 >= 1.5 is required and jammy ships 1.1,
and most -dev packages are missing. The build runs in an Ubuntu 24.04 container:

    docker build -t kicad-ej-build -f tools/edit_journal/build.Dockerfile tools/edit_journal
    mkdir -p build/docker && cd build/docker
    docker run --rm -u $(id -u):$(id -g) -v $PWD/../..:$PWD/../.. -w $PWD kicad-ej-build \
        cmake -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DKICAD_BUILD_QA_TESTS=ON \
              -DKICAD_SCRIPTING_WXPYTHON=OFF -DKICAD_USE_EGL=OFF -DKICAD_SIGNAL_INTEGRITY=OFF ../..
    docker run ... kicad-ej-build ninja kicad kicad-cli pcbnew eeschema

SQLite3 was **not** a KiCad dependency (only an optional ODBC QA test mentions it). Added
`find_package( SQLite3 REQUIRED )` in the top-level CMakeLists.txt and linked `SQLite::SQLite3`
into the `common` static library.

## Symbols (all confirmed in 10.0.7)

| Concept | Symbol | Location |
|---|---|---|
| Base commit | `COMMIT` | `include/commit.h`, `common/commit.cpp` |
| PCB commit | `BOARD_COMMIT::Push` | `pcbnew/board_commit.cpp:189` |
| Schematic commit | `SCH_COMMIT::Push` -> `pushSchEdit` | `eeschema/sch_commit.cpp:156`, `:481` |
| Undo entry | `PICKED_ITEMS_LIST`, `ITEM_PICKER` | `include/undo_redo_container.h` |
| Change type | `UNDO_REDO` (`CHANGED`, `NEWITEM`, `DELETED`, ...) | same |
| Stable id | `KIID` (`EDA_ITEM::m_Uuid`) | `include/kiid.h` |
| Item serializer | `PCB_IO_KICAD_SEXPR::Format( const BOARD_ITEM* )`, `SCH_IO_KICAD_SEXPR::Format( SCH_SELECTION*, ... )` | `pcbnew/pcb_io/kicad_sexpr/`, `eeschema/sch_io/kicad_sexpr/` |
| PCB undo/redo | `PCB_BASE_EDIT_FRAME::RestoreCopyFromUndoList/RedoList`, `RollbackFromUndo` | `pcbnew/undo_redo.cpp` |
| SCH undo/redo | `SCH_EDITOR_CONTROL::Undo/Redo` (not in the frame), `SCH_EDIT_FRAME::RollbackSchematicFromUndo` | `eeschema/tools/sch_editor_control.cpp`, `eeschema/schematic_undo_redo.cpp` |

## Hook points (as implemented)

1. `BOARD_COMMIT::Push`: right after `frame->SaveCopyInUndoList / AppendCopyToUndoList`.
   The local `undoList` holds every picker, including teardrop and connectivity entries added
   late in Push. For each picker the live item is the after-state and the picker link is the
   before-copy (`MakeImage` clone). Before-copies are available here; confirmed.
2. `SCH_COMMIT::pushSchEdit`: after `RecalculateConnections`. **Correction:** the schematic
   connectivity cleanup (wire merge/split, junctions) appends pickers directly to the top undo
   command (`SCHEMATIC::RecalculateConnections(..., lastChangeList)`), not to the commit's
   local list. The hook therefore journals the top undo command, which `SaveCopyInUndoList(...,
   aAppend=false)` always creates fresh for this commit.
   **WITHDRAWN 2026-10-21:** wrong. `aLastChangeList` is only read; cleanup stages its changes
   on the commit being pushed after the undo entry was stored, and `clear()` drops them. See
   "Review corrections (2026-10-21)" below.
3. Undo/redo: one-line calls after the command is popped, in the five functions above.
   Undo and redo events are written one row per referenced commit (an undo command can hold
   several commits through `APPEND_UNDO`): undo in reverse order, redo in forward order.
4. Mapping undo commands to journal events: `PICKED_ITEMS_LIST` gained a
   `std::vector<uint64_t> JournalEvents()` member (the only header change outside the new files
   besides settings). The command object itself moves between the undo and redo stacks and dies
   with them, so no pointer map can go stale. `AppendCopyToUndoList` pops and re-pushes the
   same object, so appended commits extend its list. Event references are session sequence
   numbers; the writer thread translates them to database ids.
5. Open / save: `PCB_EDIT_FRAME::OpenProjectFiles` and `SavePcbFile` (`pcbnew/files.cpp`),
   `SCH_EDIT_FRAME::OpenProjectFiles` and `SaveProject` (`eeschema/files-io.cpp`). Snapshots
   store the board or every schematic screen file, plus the `.kicad_pro` (net classes and
   most design rules live there).
6. Frame destructors close the journal so the writer thread is joined before kiface unload.

## Item granularity

- PCB: `BOARD_COMMIT::undoLevelItem` already maps footprint children to their footprint and
  table cells to the table. The one exception is removal of a footprint child in the board
  editor (`BOARD_COMMIT::Stage` CHT_REMOVE branch, e.g. hiding a field): the journal records it
  as a `modify` of the parent footprint; the before-state is a detached clone of the footprint
  with the child swapped back to its pre-edit image.
- SCH: `SCH_COMMIT::undoLevelItem` maps fields, pins and sheet pins to their parent.
- `item_type` holds `EDA_ITEM::GetClass()` (e.g. `PCB_TRACK`, `SCH_SYMBOL`). **Correction:**
  KiCad has no `KICAD_T` -> string helper; the class name is equally unambiguous.
- `sheet` holds the **screen file** relative to the project, not a sheet path. **Correction:**
  items live on screens; a screen reused by several sheet instances holds each item once, so
  the screen is the unit replay must patch.
- Not journaled: `PCB_NETINFO_T`, markers, page settings / drawing-sheet proxy items, grid and
  drill origins, schematic `REPEAT_ITEM` pickers, commits with `SKIP_UNDO`, and zone-fill
  commits (`ZONE_FILL_OP`; fills are derived data, replay refills).

## Serialization

- PCB: `PCB_IO_KICAD_SEXPR( CTL_FOR_BOARD ).Format( item )` into a `STRING_FORMATTER`.
  Zones are cloned and `UnFill()`ed before formatting. `PCB_FIELD_T` cannot be formatted on
  its own (handled through the footprint).
- PCB parse: **Correction:** `PCB_IO_KICAD_SEXPR::Parse` (the clipboard path) only accepts a
  whole `(kicad_pcb ...)` or `(footprint ...)` at top level. Board-level items must be wrapped
  in `(kicad_pcb (version N) (generator ...) ...)`. Do **not** parse with `aAppendToMe` set:
  append mode regenerates every KIID (`CurStrToKIID`, `m_appendToExisting`). Parse into a
  scratch board, then move items to the target board and remap nets by name (nets are written
  by name since the 10.0 format).
- SCH: `SCH_IO_KICAD_SEXPR::Format( SCH_SELECTION*, path, schematic, formatter,
  aForClipboard=false )` writes file-format output for one item, including a `(lib_symbols)`
  block for symbols and all symbol instances. Parse back with
  `SCH_IO_KICAD_SEXPR::LoadContent( reader, scratchSheet )`.

## Local history (.history)

`common/local_history.cpp::isKiCadProjectFile` archives every `*.kicad_*` file, which would
have pulled `foo.kicad_journal` and its `-wal`/`-shm` files into `.history`, and a restore would
have moved the journal aside. Added two exclusions there (archive filter and restore-protected
entries).

## Rendering spikes

- Offscreen: `KIGFX::CAIRO_PRINT_GAL::Create( opts, wxImage*, dpi )`
  (`common/gal/cairo/cairo_print.cpp:281`) renders into a cairo image surface with no window.
  `eeschema/tools/sch_editor_control.cpp:252-358` (`renderSelectionToBitmap`) is a working
  schematic example. Pixels are copied into the `wxImage` when the GAL is destroyed.
- Canvas capture: `EDA_DRAW_PANEL_GAL::GetScreenshot` (`common/draw_panel_gal.cpp:696`) ->
  `OPENGL_GAL::GetScreenshot` (`glReadPixels`). Needs a live GL canvas.

## kicad-cli

Commands are `CLI::COMMAND` subclasses registered in `kicad/kicad_cli.cpp`; they build a `JOB`
and call `KIWAY::ProcessJob( FACE_PCB | FACE_SCH, job )`, which reaches
`PCBNEW_JOBS_HANDLER` / `EESCHEMA_JOBS_HANDLER::Register( "type", handler, configurator )`.

## Paths that change the design without `Push`

Covered only by save snapshots (the design doc already accepts this gap): direct
`SaveCopyInUndoList` callers that edit after saving the copy, board setup / net classes written to
the project file, and commits pushed with `SKIP_UNDO`.

## Corrections found during implementation (2026-10-19 / 2026-10-20)

Each entry overrides the matching statement above or in the design doc. Root-cause write-ups:
`docs/debugging/2026-10-19_journal-snapshot-kiids.md`, `docs/debugging/2026-10-20_journal-gui-roundtrip.md`.

- **Snapshots are the in-memory design, not the files on disk.** Files written without UUIDs
  (legacy formats, hand-edited files) get fresh random KIIDs on every load, so a disk copy
  would not match the KIIDs the following commits reference. Open and save snapshots run the
  normal file formatter on the loaded `BOARD` / every `SCH_SCREEN`. The `.kicad_pro` is still
  read from disk. A snapshot identical to the previous one for the same file is not stored.
- **Delete before-state is the removed item, not the picker link.** Undo of a delete re-inserts
  the removed object itself; the link is a `Clone()`, and cloning a footprint gives its default
  fields new KIIDs. Exception: groups (`PCB_GROUP`, `SCH_GROUP`). Push removes members from the
  live group before the hook runs, so only the link still lists them.
- **Schematic symbol deletes carry their own library symbol.** `SCH_SCREEN::Remove` prunes a
  library symbol no other symbol uses, so `Format( SCH_SELECTION* )` would write an empty
  `(lib_symbols)`. `SCH_EDIT_JOURNAL::FormatItem` writes it from `GetLibSymbolRef()`.
- **Component classes must be re-resolved after moving footprints between boards.** A parsed
  footprint points into the scratch board's `COMPONENT_CLASS_MANAGER`; the applier collects the
  class names, then calls `ResolveComponentClassNames()` on the target board.
- **The virtual root screen is never journaled.** Patching it replaced top-level sheets and left
  `SCHEMATIC::m_topLevelSheets` dangling (SIGSEGV in `RefreshHierarchy`).
- **Offscreen paper orientation.** `CAIRO_PRINT_GAL` rotates landscape paper unless
  `SetNativePaperSize( size, GetPrintCtx()->HasNativeLandscapeRotation() )` is used; without it
  every frame was mis-framed.
- **Canvas capture has an alpha channel.** `GetScreenshot` returns the GL buffer with alpha;
  frames are composited over the canvas background color, otherwise the background is black.
- **Zone fills differ after replay by design.** Replay refills zones (`--no-refill` skips it).
  A fresh fill of identical outlines is not byte-identical to fills stored years ago in a file;
  compare boards with `(filled_polygon ...)` stripped.

## Decisions on the design doc's open questions

- Journal location: next to the project, `<project>.kicad_journal` (plus SQLite `-wal`/`-shm`).
  It is excluded from `.history` and is not part of the project archive.
- Enabling: `edit_journal.enabled` in `kicad_common.json` (default off) or `KICAD_EDIT_JOURNAL=1`
  in the environment. There is no preferences page yet.
- Ratsnest: hidden in the replay window and not drawn in either video renderer.
- PCB and schematic events share one journal file but replay and export separately
  (`kicad-cli pcb replay`, `kicad-cli sch replay`, one window per editor).
- Schematic video renders one sheet (`--sheet`, default root). The replay window follows the
  sheet of the first item changed by the current event.
- Video encoding: ffmpeg through a pipe, never linked. PNG frames when ffmpeg is missing.

## Measurements (Phase 6)

`PcbEditJournal/CommitOverheadBenchmark` on `demos/video` (189 footprints), RelWithDebInfo:

| Case | Result |
|---|---|
| 1134 single-footprint commits | median 0.073 ms, max 1.15 ms per commit (UI thread) |
| 10-track commit | 0.043 ms |
| all footprints in one commit | 24 ms |
| replayer, 1137 events: first seek to end / back 1000 events | 1247 ms / 521 ms |

Crash test (`kill -9` of pcbnew mid-session): `PRAGMA integrity_check` ok, all committed events
present, replay ok.

## Review corrections (2026-10-21)

An adversarial review of the whole feature found the problems below; each is fixed and has a
regression test. Root causes and the procedure are in
`docs/debugging/2026-10-21_journal-adversarial-review.md`.

Hooks and capture:
- **Schematic connectivity cleanup was never journaled** (withdraws hook note 2 above). The hook
  now runs before cleanup; cleanup runs on its own local `SCH_COMMIT` (as the undo path already
  did) and is journaled as a separate, untagged "Clean Up Connections" commit, after commits
  and after undo/redo. KiCad's own undo does not revert cleanup either, so the replayed state
  follows the editor.
- **"Update PCB from Schematic" was not journaled** whenever it added footprints: it pushes with
  `ZONE_FILL_OP`, which the hook skipped. The flag is no longer skipped; changes whose before
  and after are identical (fill-only, since fills are stripped) are dropped instead.
- **Footprint child deletes** (text, graphics, pads) recorded the footprint without the child as
  the before-state. The child image is now put back.
- **Mandatory field KIIDs**: every footprint before-state came from a clone, whose Reference,
  Value, Datasheet and Description fields get new KIIDs. They are now given the live
  footprint's KIIDs.
- **Generators (tuning patterns)** were treated as plain items: deletes lost their members and
  replay stripped members, so patterns vanished from saved replays. Any `PCB_GROUP` subclass is
  now handled as a group.
- **Undo tags restart**: sequence numbers were per journal instance, so a tag left on an undo
  command could name a later instance's commit. They are now process-wide. An undo whose tags
  cannot be resolved (made before the journal opened, before a Save As, or outside the commit
  system) logs a resync snapshot after the undo. Commits with nothing to journal are tagged
  `NOTHING_JOURNALED` so their undo does not trigger a resync.
- Undo hooks in pcbnew moved after `PutDataInPreviousState` (so a resync snapshot shows the
  result); the schematic side has `OnEditFinished` after it, because its cleanup runs inside.
- **Paths that pop the undo list without the undo hook**: Backspace while drawing, cancelled
  footprint placement. Hooked.
- **Edits outside the commit system** now log a snapshot: Edit Track & Via Properties, net
  rename in the net inspector, Board Setup, action plugins, schematic sheet file relink, top-level
  sheets from the hierarchy pane, Page Settings, Schematic Setup, and any commit or undo that
  creates, deletes or relinks a sheet.
- **File > New / schematic import** kept logging into the previous project's journal. Every hook
  now checks that the journal belongs to the frame's current project and that recording is
  still enabled; otherwise it closes the journal.
- **Exceptions**: every hook runs inside `EDIT_JOURNAL::RunHook`, which catches everything,
  closes the journal and shows an info bar. The writer thread catches exceptions too.
- **Write failures** (lock held elsewhere, disk full) are counted and shown once on the editor's
  info bar; locked writes retry, and closing abandons the queue after the first failure so the
  UI never waits on every queued record.
- **Quit without destroying the frame**: KiCad can exit before the editor frame is destroyed, so
  the journal was never closed and the `-wal` file stayed beside it. `doCloseWindow` now closes
  it; saves also checkpoint the log into the journal file.

Replay:
- **Use-after-free in the replay window**: the board's connectivity kept deleted items (the
  "hidden" ratsnest was not hidden: board visibility setters do nothing without a project).
  The applier now keeps connectivity in sync and the window hides the ratsnest on the view.
  Schematic replay freed grouped items without unlinking them from their group; fixed, and
  group membership is rebuilt from the groups' member lists.
- **The replay canvas was bound to the live editor** through its parent window: it reset the
  editor's tools on every schematic step and wrote its view state. The replay window is now a
  top-level frame with its own display options; the editor closes it (and releases its model
  at once) when it closes or opens another project.
- **Project switches**: `SETTINGS_MANAGER::LoadProject( aSetActive )` unloads the first loaded
  project, which can be the replay's private project. Replay windows are closed before the
  editor loads another project. The applier also refuses to fall back to the active project
  (`EESCHEMA_HELPERS::LoadSchematic` would hand back, and later free, the open schematic).
- Each schematic snapshot loads into a fresh folder and project: a failed load keeps the current
  state, stale sheet files never leak into a later state, and project settings are reread.
- Sheets outside the project folder (`../shared/x.kicad_sch`) replay inside the private work
  folder; absolute sheet paths are skipped. Deleted sub-sheets are kept aside so undo restores
  their content. New sheet files resolve from the parent sheet's folder.
- The temp folder is created with `mkdtemp` (private, unpredictable).
- Applying a state that does not parse keeps the item (both editors); reads that fail are
  reported instead of replaying a partial event; snapshots without files are not anchors;
  keyframes are capped at 256 MB.
- Before-states of changed symbols carry their own library definition ("Update Symbols from
  Library" replaces the screen's under the same name).

Video and CLI:
- **ffmpeg was started through a shell** (`popen`) with the file name in quotes: `$()` and
  backticks in a name ran commands, and a stray quote or an ffmpeg failure killed KiCad with
  SIGPIPE. It is now started with `posix_spawnp` and an argument list (`file:` prefix), and
  SIGPIPE is ignored during export; failures end the export with an error.
- **`sch replay --output`** joined snapshot keys to the output folder unchecked and overwrote a
  real sheet outside it. Keys are now resolved component by component and must stay inside;
  the project folder itself is refused, as is the project's own board for `pcb replay -o`.
  Output files are written through a temporary file.
- `--fps` 1..240, `--size` sides 16..8192, `--events-per-second` 0.1..1000 (NaN rejected).
  Renderer exceptions become an error exit instead of terminating.
- GUI export: the overwrite prompt now covers the name with `.mp4` appended; a failed or
  cancelled export removes the partial file; exceptions are caught.

Measured on this build: all journal tests pass in RelWithDebInfo and under ASan (Debug); the
benchmark timing limits apply to optimized builds only.

Not fixed (known limitations):
- Changes made through dialogs that edit the project file without saving it (net classes in
  Board Setup) reach the snapshot only when the project file is written to disk.
- A generator's `(name ...)` is not restored by KiCad's own loader, so it does not replay.
- Two KiCad instances editing the same project (lock warning bypassed) write interleaved event
  streams that replay as one.
- The schematic offscreen renderer resolves fields against the root sheet path, so references
  on sub-sheets can render as "?".


## Snapshot storage (2026-10-22)

Schema 2 (`JOURNAL_SNAPSHOT_CODEC`, `common/journal_snapshot_codec.cpp`). Before it, every open,
save and resync snapshot stored the full design text: a 6-event StickHub session (1.06 MB board)
gave a 2.7 MB journal, about one design copy per save.

- `snapshots` gains `encoding` (`raw`, `zstd`, `zstd-delta`) and `base_event`. A delta is zstd
  (level 6, long-distance matching, window covering prefix + content, frame checksum) with the
  previous snapshot of the same file as `ZSTD_CCtx_refPrefix`.
- The writer keeps the newest decoded snapshot of each file (`m_snapshots`, loaded at `Open` from
  this editor's rows) as the next base. It is updated only after the transaction commits, so a
  failed write never becomes a base. Compression runs before `BEGIN`, outside the write lock.
- After `MAX_CHAIN` (50) deltas a file is stored in full again. A base that does not decode at
  `Open` also starts a new chain, so a damaged journal is not built on.
- The replayer resolves chains with a per-file memo of the last decoded version, so reading
  snapshots in order decodes each delta once. A missing, corrupt or out-of-order base
  (`base_event >= event_id`), or an unknown encoding, sets the read error; nothing is guessed.
- Dedupe of unchanged reopens now compares against the decoded cache instead of reading blobs.
- v1 journals: the replayer detects the columns (`PRAGMA table_info`) and reads v1 read-only;
  the writer migrates v1 to v2 with `ALTER TABLE` in one transaction. `stored > 2` is refused.
- `ZSTD_WINDOWLOG_MIN/MAX` need `ZSTD_STATIC_LINKING_ONLY`; the codec uses its own bounds (10,
  30) and refuses delta inputs over 1 GiB (falls back to a full zstd copy).

Measured (`EditJournal/DeltaSnapshotsStaySmall`, 1 MB of board-like text, 21 saves with 3 edits
between each): full copy 185,765 bytes, 20 deltas 3,523 bytes in total, largest 197 bytes.
Before: 21 x 1,048,606 = 22 MB.

GUI check (2026-10-22, Xvfb, `demos/stickhub`, two sessions per editor on the same project):

| | Board (1.04 MB) | Schematic (0.42 MB) |
|---|---|---|
| first snapshot (full) | 186,145 bytes | 44,021 bytes |
| each save | 104 bytes | 150 / 159 bytes |
| reopen of the saved design | 277 bytes (delta) | nothing stored |
| journal after 2 sessions | 2.0 MB | 86 KB |
| schema 1, one session | 2.7 MB | 0.7 MB |

The board journal is dominated by the two "delete all" commits (about 0.7 MB of item text each);
commit rows are not compressed. The board reopen delta is item order only: the board as loaded
lists the same items (sorted token sets equal) in another order than the in-memory board at
save, so the text dedupe does not match. Replay to the end of each board session matched the
saved board (fills stripped, `nonfill_diff=0`); schematic replay matched the following save
and the final file (`diff=0`, wires 470 -> 471 -> 472). Video export ran for both.

Test trap: a wrong-base test built from single-byte runs (`"aaa...1"` against `"aaa...0"`)
decodes correctly against either base, because every match lies inside the run. The test needs
a base that shares no content with the real one.


## ffmpeg lookup on macOS (2026-10-31)

An app started from the Dock or Finder gets `PATH=/usr/bin:/bin:/usr/sbin:/sbin`, so Homebrew's
ffmpeg was never found and the replay window wrote PNG frames. `JOURNAL_VIDEO_WRITER::FindFfmpeg`
now resolves the executable itself: the absolute `PATH` entries first (empty and relative entries
are skipped, so ffmpeg is never run from the current folder), then `/opt/homebrew/bin`,
`/usr/local/bin`, `/opt/local/bin`, and starts it with `posix_spawn` instead of `posix_spawnp`.
Checked on Linux with `PATH=/nonexistent` and ffmpeg linked only into `/usr/local/bin`: video
written; without the link: PNG fallback. Not yet run on a Mac.


## IPC API commands (2026-12-16)

Stock 10.0.7 has no journal commands in its IPC API, so an agent could reach the journal only
through kicad-cli or by reading the SQLite file. Added `journal_commands.proto` (six commands,
see `api/README.md`) and `API_HANDLER_JOURNAL` (`common/api/api_handler_journal.cpp`). The
editors' frames are not touched: `PCB_EDIT_JOURNAL::OnBoardLoaded` and
`SCH_EDIT_JOURNAL::OnSchematicLoaded` register the handler, `OnFrameClosed` removes it, and a
binding struct of lambdas gives the handler the document check, journal path, live journal and
applier. The only change to existing journal code is `JOURNAL_REPLAYER::RecordedChanges`
(public access to the stored rows) and `HadReadError`.

Choices:
- Requests carry a `DocumentSpecifier`; the other editor's type returns `AS_UNHANDLED` so the
  server tries the next handler, the same routing the stock handlers use.
- Every read flushes the live journal first (5 s cap), so an edit made just before the request
  is listed.
- `GetJournalState` rebuilds on the UI thread with a fresh replayer and applier (no keyframe
  cache across requests); it never touches the open design.
- Video runs `kicad-cli pcb/sch replay --video` as a child process (`wxExecute` async), not in
  process: rendering takes minutes and the renderer has never been run off the UI thread. The
  job state is shared with the `wxProcess`, so a job survives its handler.

Checked (Docker, Xvfb, `demos/stickhub`, kipy 0.9.3 with protobuf 5.29 and gencode from
protoc 3.21):
- `qa_api` suite `ApiJournal`: 6 cases pass (routing, no journal, flush, paging, changes of an
  undo, state at each event, video request checks).
- pcbnew: a track created and then modified through the stock `CreateItems` / `UpdateItems`
  appeared as commits "Created items via API" and "Modified items via API" with ADD and MODIFY
  changes; the state before the add lacked the track, the state after had it; a schematic
  request got "no handler"; a wrong board name got "not open"; a 640x360 video job succeeded
  (15,659 bytes); `board.save()` added a "Save" snapshot.
- eeschema: info, events and state (root sheet and `.kicad_pro`, 140 `lib_id` as on disk), a
  board request got "no handler", video job succeeded.

Trap: standalone eeschema does not register `API_HANDLER_COMMON`, so `Ping` returns "no handler"
(stock behavior). A readiness probe must use `GetOpenDocuments` instead.

Not done: macOS and Windows runs of the API; the video job's process handling on Windows.

## Port to KiCad 11 (2026-12-16)

Branch `edit-journal-11` starts at tag `11.0.0-rc1` (`119962927d`). All 16 commits from
`10.0.7..edit-journal` were cherry-picked in order. No journal source file needed a compile fix;
the conflicts were all in hook sites and build lists.

Build:

- New packages: `glslang-tools spirv-tools spirv-cross libvulkan-dev libwayland-dev
  wayland-protocols libunwind-dev libjpeg-dev` (the RHI shaders need `glslangValidator`).
  SWIG and wxPython are no longer used; `-DKICAD_SCRIPTING_WXPYTHON` is gone.
- Image `kicad-ej11-build`, build dir `build/docker11`, so both branches can be built side by side.
- `KICAD_IPC_API` no longer exists; the API is always built. The `#ifdef KICAD_IPC_API` guards
  in `pcb_edit_journal.cpp` and `sch_edit_journal.cpp` were removed, and
  `api/api_handler_journal.cpp` joins the always-on API sources in `common/CMakeLists.txt`.
- `zone_filler.cpp` moved into the common sources upstream, so `pcbnew/CMakeLists.txt` only
  gains `pcb_journal_applier.cpp`.

Hook changes:

- `SCH_COMMIT::pushSchEdit` now runs connectivity cleanup (`CleanUpConnections( this, ... )`)
  inside the commit, before the undo entry is saved. The cleanup's wire merges and junction
  removals are therefore part of the commit's own journal event, which is more faithful than
  the separate cleanup event used on 10.0.7. `OnCommitPushed` goes right after
  `SaveCopyInUndoList`; `OnEditFinished` goes before the hierarchy refresh. Undo and redo
  still clean up through a local commit, which is journaled by `OnConnectivityCleanup` as before.
- `SCHEMATIC::CleanUp` now edits the screen itself even without an editor, so the
  `ConnectivityCleanupIsJournaled` test no longer applies the staged changes by hand.
- `ApplyPcbGalLayerOrder` is a free function; the offscreen renderer calls it directly.
- `pcbnew_action_plugins.cpp` (SWIG action plugins) is deleted upstream; our hook there went
  with it. The 11 plugin path goes through the IPC API, whose edits use `BOARD_COMMIT` and are
  journaled.
- The global edit tracks and vias dialog uses `BOARD_COMMIT` in 11, so its
  `OnDesignChanged` hook was dropped.
- `importFile` in `files-io.cpp` now ends with `AcknowledgeTopLevelSheetChange()`; the
  `OnSchematicLoaded` hook follows it.
- **Upstream fix:** `FOOTPRINT`'s copy constructor now keeps the mandatory fields' KIIDs. The
  10.0.7 workaround in the applier still runs and is harmless; the test's precondition that a
  clone gets new field KIIDs was dropped.
- Standalone eeschema now registers `API_HANDLER_COMMON`, so `Ping` works there.
- `SaveDocument` for a schematic goes through `SCH_EDIT_FRAME_CONTEXT::SaveSchematic`
  (`eeschema/api/sch_context.cpp`), which calls `SCH_API_SAVE::SaveSchematic` and never reaches
  `SCH_EDIT_FRAME::SaveProject`. Without a hook there, a save made by an agent left no "Save"
  snapshot. `OnSchematicSaved` is now called there on success. The board path already goes
  through the frame's save and was fine.

Verified on 11: `qa_api` (ApiJournal), `qa_common` (EditJournal*), `qa_pcbnew` and
`qa_eeschema` (*Journal*) report no errors; the pcbnew and eeschema API end-to-end runs under
Xvfb pass (commits from kipy are journaled, state at an event, routing errors, video job, save
snapshot). kicad-python 0.9.3 is still the newest release on PyPI and works for these calls;
11's new commands (schematic editing and others) need bindings generated from `api/proto`.

Agent run on 11 (project manager under Xvfb, both editors open, a plain pynng client with
Python generated from `api/proto`): read 140 symbols; `PlaceSymbolFromLibrary` RobotProtos:RSMALL
as R99; `UpdateItems` value 4k7 and footprint `footprints:R_1005_C`; `CreateItems` a wire and
local label; ERC task (7 violations); `UpdateBoardFromSchematic` (1 new footprint, R99 on the
board); `UpdateItems` to move it; `PlaceFootprintFromLibrary`; DRC task with schematic parity
(4 violations); `GetJournalState` on both documents shows every change; `SaveDocument` on both
adds a "Save" snapshot to each. Journal labels: "Placed symbol via API", "Modified items via
API", "Created items via API", "Update Netlist", "Placed footprint via API".

## Agent API: change feed, undo and redo, schematic wiring (2026-12-17)

Three gaps found when driving 11 with an agent, filled without changing upstream handlers:

- **Change feed.** `EDIT_JOURNAL::SetWrittenListener` is told of every event once the writer
  thread has written it (so the event id is known). `JOURNAL_FEED` (`common/api/journal_feed.cpp`)
  publishes each as a `JournalFeedEvent` on an nng pub0 socket; `GetJournalFeed` returns its url.
  The feed is per editor (`api-feed-<pid>-pcb.sock`, `-sch.sock`) because `common` is linked into
  each kiface; see `docs/debugging/2026-12-17_journal-feed-per-kiface.md`. A `Flush()` returns
  only after the listener has run.
- **Undo and redo.** `GetUndoHistory`, `UndoEdits`, `RedoEdits` in `API_HANDLER_JOURNAL`, bound
  to the frame by `API_JOURNAL_BINDING::BindUndo`: counts and next labels from
  `EDA_BASE_FRAME`, steps through `ACTIONS::undo` / `ACTIONS::redo` (synchronous `RunAction`),
  busy when `CanAcceptApiCommands()` is false. Only the next label is public on the frame, so
  the history reports counts and next labels, not the whole list.
- **Schematic wiring.** `API_HANDLER_SCH_WIRING` (`eeschema/api/api_handler_sch_wiring.cpp`) on
  upstream's `SCH_CONTEXT`, so it works on the GUI frame and on the headless context (tested
  headless). A pin's exit direction is the sign of position minus pin root, which handles
  rotated and mirrored symbols. Junctions come from `SCH_SCREEN::GetNeededJunctions`, which
  needs the wires on the screen, so they are appended for the query and removed before the
  commit stages them. Nets: see `docs/debugging/2026-12-17_wiring-nets-empty-with-engine.md`.
  Registered with the journal handler in the GUI. For `kicad-cli api-server`, see the next
  section.

Verified: `ApiJournal` (feed, undo/redo, busy, unimplemented), `SchApiWiring` (routes, pins,
connect two pins, connect to a named net, errors), and the live agent run: wiring nets, undo
and redo on both editors with positions restored, and the feed delivering exactly the 15
journal events of the run.

Full `qa_api` passes on edit-journal-11, including upstream's API end-to-end tests. A failure of
`ApiE2E/SaveDocumentAsSwitchesProject` was a stale lock file in `qa/data/pcbnew` from an earlier
run, not a code change; see `docs/debugging/2026-12-17_e2e-saveas-stale-lock.md`.

## Wiring commands on the headless API server (2026-12-18)

`kicad-cli api-server` now serves `GetSymbolPins`, `ConnectPins` and `ConnectPinToNet`. The hook
is in `eeschema/eeschema.cpp`: an `API_HANDLER_SCH_WIRING` on the same `HEADLESS_SCH_CONTEXT` as
upstream's `API_HANDLER_SCH`, registered next to it when a schematic is opened or created and
deregistered in `closeSchematic`. The journal and undo commands stay GUI only; headless there is
no journal, and those requests get `AS_UNHANDLED`. `IFACE::HandleApiRequest` (the internal
cross-kiface path) still goes only to `API_HANDLER_SCH`, as before.

Verified: new `qa_api` suite `ApiSchWiringE2E` starts a real `kicad-cli api-server`, opens a copy
of `qa/data/cli/basic_test`, reads J1's pins, labels J1.1 `HEADLESS_NET`, wires J1.1 to J2.1,
checks both pins report the same net, checks an unknown symbol is an error, saves, and checks the
file holds the label (47 assertions). Full `qa_api` and `SchApiWiring` pass.

## Library symbols on sub-sheets, and videos that follow the edits (2026-12-22)

`SCH_IO_KICAD_SEXPR::Format( SCH_SELECTION*, path )` takes library symbols from the screen `path`
ends in. `FormatItem` passed the root sheet's path, so a symbol on a sub-sheet was recorded
without its definition unless the root sheet used the same part. It now passes the path of the
item's own screen, or a scratch sheet with an empty screen when the symbol's own copy is written
(which also stops the definition being written twice). For journals already recorded,
`SCH_JOURNAL_APPLIER::findDefinition` reads it from the next snapshot. See
`docs/debugging/2026-12-22_replay-unknown-symbols-on-sub-sheets.md`.

`sch replay --video --follow` shows the sheet each event changed (`JournalFollowedSheets`): it
switches only when an event leaves the current sheet untouched, each sheet has its own fixed
camera, and each visit lasts at least `minVisit` (1 s). `--overlay` names the sheet.

`--skip-undone` (board and schematic; `JournalShownEvents`) hides, for each undo, everything from
the commit or redo it reverts up to the undo. The state after the undo is the state before that
edit, so the rest stays continuous. An edit that undo does not cover (connection clean-up, a
settings snapshot) made in between is hidden too and appears with the next shown event. A redo is
shown as an edit. The caption keeps the journal's own event numbers, so they jump.
