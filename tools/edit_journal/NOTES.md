# Edit journal: Phase 0 notes

Base: tag `10.0.7` (`69cafb907e`), branch `edit-journal`. Corrections to the design doc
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
