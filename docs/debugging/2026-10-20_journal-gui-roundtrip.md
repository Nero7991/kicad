# Journal replay vs. the real editor: delete-all + undo did not reproduce the saved board

## The question (2026-10-20)

Build: branch `edit-journal` off tag 10.0.7, Docker Ubuntu 24.04 (`build/docker`).
Session: pcbnew under Xvfb driven by xdotool (`gui_pcb.sh`, kept in the session scratchpad),
`KICAD_EDIT_JOURNAL=1`, board `demos/stickhub/StickHub.kicad_pcb`: open, Ctrl+A, Delete, Ctrl+Z,
Ctrl+Y, Ctrl+Z, Ctrl+S. Journal: 6 events (snapshot, commit "Delete" with 1524 changes, undo,
redo, undo, snapshot).

Check: `kicad-cli pcb replay J --to-event 5 -o r5.kicad_pcb`, then normalize both files with
`kicad-cli pcb upgrade --force` and diff against the saved board.

Symptoms, in the order they appeared:
1. 3264 diff lines, all `(uuid ...)` of footprint properties.
2. After fixing 1: `kicad-cli` SIGSEGV in `PCB_IO_KICAD_SEXPR::format( FOOTPRINT* )` reading
   `COMPONENT_CLASS::GetName()`.
3. After fixing 2: the only non-fill difference was one missing `(group "" ...)`.

## The answers

1. The delete before-state was formatted from the picker link, a `Clone()`. Cloning a
   `FOOTPRINT` gives its default fields new KIIDs. KiCad's undo of a delete re-inserts the
   **removed item itself**, so the journal must format the item, not the link.
2. A parsed footprint's static component class points into the **scratch board's**
   `COMPONENT_CLASS_MANAGER`. Moving the footprint to the replay board and destroying the scratch
   board left it dangling. The applier now carries the class names over and calls
   `ResolveComponentClassNames()` against the target board.
3. `BOARD_COMMIT::Push` removes each deleted item from its parent group **before** the journal
   hook runs, so the removed `PCB_GROUP` itself is empty. Only the link (pre-edit image) still
   lists the members. Groups are the exception to answer 1: they use the link. The schematic side
   has the same exception for `SCH_GROUP`.

## Procedure

1. GUI session to produce a real journal (the only path that exercises the commit hooks with a
   frame; QA tests run `BOARD_COMMIT` with `frame == nullptr`, which skips undo and the hook).
2. `--list` to confirm event kinds and refs. This isolates capture from replay.
3. Replay to the last non-snapshot event, normalize both files with `kicad-cli pcb upgrade`
   (removes formatting differences), then diff.
4. For UUID-only diffs, `grep` each side's UUID in the open snapshot and in the commit's
   `before` column. This tells whether the id changed at capture or at replay.
5. For crashes, `gdb -batch -ex run -ex bt` inside the container.
6. For the group, a unit test that mimics Push (link = pre-edit clone, members removed from the
   live group before `BuildChanges`). It failed before the fix and passes after.
7. Diff with `(filled_polygon ...)` blocks stripped (`strip_fills.py`) to separate fill
   differences from content differences.

## Evidence

```
in open snapshot: False True        (replayed UUID 51179b77..., saved UUID 94516a28...)
in delete before: True False        -> the before-state came from a different object
#0 PCB_IO_KICAD_SEXPR::format (aFootprint=...) at component_class.h:63
#3 PCB_EDIT_JOURNAL::FormatBoard(BOARD*) at pcb_edit_journal.cpp:275
> 	(group ""
> 		(uuid "8236847d-635e-4c8f-8ed1-d5e1567796f9")
> 		(members "4d2a02e1-..." "74e8e0e1-..." "79ca7105-..." "80d7d511-...")
non-fill diff lines: 0              (after all three fixes)
```

## Measured and REJECTED (do not retry)

- "Format the link for deletes because it is the pre-edit state": wrong for footprints
  (new field KIIDs, symptom 1). Right only for groups.
- "Zone fills differ, so replay drifted": the saved file keeps the fills computed when the demo
  was authored. A fresh refill of identical outlines gives different polygons. After stripping
  fills the diff is 0, so this is not drift.

## Measurement traps

- `grep -c '(segment'` on a replayed board reported 1 or 0: `FormatBoard` writes without
  Prettify, so the whole board is a handful of lines. Count with `grep -o ... | wc -l`.
- The Xvfb session has no window manager. Keyboard Escape does not reach the first-run
  "KiCad Setup" dialog, and its position varies between runs. Click Cancel at an offset from
  `xdotool getwindowgeometry`, then Yes in "Confirmation".
- Comparing against the last event of a journal is vacuous if that event is a save snapshot
  (the replayer just loads it). Compare at the event before.

## Open, not yet answered

- ~~Only the board editor was driven through the GUI so far.~~ Answered below.

## CORRECTION / ADDENDUM (2026-10-20, later): schematic editor session

The same session in eeschema (`gui_sch.sh`, same key sequence on `StickHub.kicad_sch`) replayed
to event 5 and diffed against the saved schematic: 4344 diff lines, **all** inside
`(lib_symbols ...)`. The replayed file had an empty `(lib_symbols)`. With that block stripped,
the diff was 0 lines.

Cause: `SCH_SCREEN::Remove( item, aUpdateLibSymbol = true )` prunes a library symbol that no
remaining symbol uses. The journal hook runs after Push, so formatting a deleted symbol with
`SCH_IO_KICAD_SEXPR::Format( SCH_SELECTION* )` found no library entry on the screen and wrote
none. Undo replay then re-added symbols without a library definition.

Fix: `SCH_EDIT_JOURNAL::FormatItem` writes the `(lib_symbols ...)` block from the symbol's own
`GetLibSymbolRef()` when the screen no longer has it. The unit test now removes the symbol
before `BuildChanges` (as Push does) and checks that undo restores the library symbol.

After the fix: `diff lines: 0` for the full normalized schematic.
