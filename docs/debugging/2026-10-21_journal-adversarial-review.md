# Edit journal: adversarial review before real use

## The question (2026-10-21)

"Do a final review of this code and adversarial test coverage check since I'll be designing
using this."

Build: branch `edit-journal` (7 commits on tag 10.0.7, HEAD `0eca58de9d`), Docker Ubuntu 24.04,
`build/docker` (RelWithDebInfo) and `build/asan` (Debug, `KICAD_SANITIZE_ADDRESS=ON`).
Starting state: 15 unit tests, all passing; none ran a commit through a real editor frame, none
covered the CLI, video export, paths, error handling or memory safety.

## The answer

Recording never changed the user's design, but the replay and export tools could crash KiCad
or overwrite files, and the journal silently missed or misrecorded several common edits
(Update PCB from Schematic, schematic wire cleanup, footprint child deletes, undo after Save
As). All of the issues below are fixed, each with a regression test: 23 + 14 + 11 unit tests
and 17 CLI tests, all passing in RelWithDebInfo and under ASan (no sanitizer reports), plus
real pcbnew and eeschema sessions under Xvfb whose replay matches the saved files exactly.

## Procedure

1. Four parallel read-only reviews, one per area (core journal and replayer; board hooks and
   applier; schematic hooks and applier; replay window, video and CLI). Each finding had to cite
   the code path and a concrete failure scenario; the UI reviewer probed the built `kicad-cli`.
2. Every finding was checked against the source before fixing (e.g. `board_netlist_updater.cpp`
   pushes with `ZONE_FILL_OP`; `SCHEMATIC::CleanUp` stages on the commit passed in, after
   `SaveCopyInUndoList`; `SCH_VIEW::DisplaySheet` calls the frame's `ResetTools`).
3. Fix, then a test that reproduces the scenario through the same code path (pickers built the
   way `BOARD_COMMIT::Push` / `SCH_COMMIT::Push` build them, real QA boards and schematics).
4. Full `qa_common`, `qa_pcbnew`, `qa_eeschema` runs (not only the journal suites), because the
   schematic commit path changed (cleanup now runs on a local commit).
5. ASan tree: the three journal suites with `ASAN_OPTIONS=detect_leaks=0`. This is the control
   for the use-after-free findings, which code reading alone cannot confirm.
6. Real editor sessions under Xvfb driven by xdotool: pcbnew (delete all, undo, redo, undo,
   refill zones, undo the refill, save, open the replay window, quit with it open) and
   eeschema (draw two touching collinear wires, undo, redo, save, open the replay window, quit).
   Each journal was replayed with `kicad-cli` to the last event before the save snapshot and
   diffed against the saved file after `kicad-cli ... upgrade --force` on both.

## Evidence

Shell injection and SIGPIPE, from the UI reviewer's probe of the pre-fix CLI:

```
--video "$R/a\$(touch $R/PWNED_dollar).mp4"   -> PWNED_dollar created
backtick in the name                          -> PWNED_tick created
name with one "                               -> sh: Syntax error: Unterminated quoted string, exit 141
--fps 0 / --fps -3 / missing output folder    -> exit 141 (SIGPIPE)
```

`sch replay --output` writing outside the output folder (pre-fix, reviewer's probe):

```
victim/power.kicad_sch sha1 b3acb2c6... -> 12c669f4..., rewritten as (version 20260306)
```

The new path-containment test failed on its first run, finding a bug in the first fix:

```
test_edit_journal.cpp(901): error: in "EditJournal/OutputPathsStayInside": accepted ..
test_edit_journal.cpp(901): error: in "EditJournal/OutputPathsStayInside": accepted sub/../..
test_edit_journal.cpp(908): error: ... JournalSamePath( dir + L"/sub/..", dir ) has failed
```

`wxFileName::Normalize( wxPATH_NORM_DOTS )` treats a trailing `..` as a file name and keeps it.
Keys are now resolved component by component.

ASan (Debug), after all fixes:

```
== common/qa_common    rc=0  AddressSanitizer reports: 0   *** No errors detected
== pcbnew/qa_pcbnew    rc=201 AddressSanitizer reports: 0  (only failure: benchmark timing,
   "backwardMs < 1000.0 has failed [4669.47 >= 1000]"; limits now apply to optimized builds)
== eeschema/qa_eeschema rc=0 AddressSanitizer reports: 0   *** No errors detected
```

Full suites, RelWithDebInfo, after all fixes: `qa_eeschema`, `qa_pcbnew`, `qa_common`: rc=0,
"No errors detected".

Real pcbnew session, journal after the fixes (zone refill and its undo add nothing):

```
     1  snapshot  Open
     2  commit    Delete
     3  undo      Delete  (of 2)
     4  redo      Delete  (of 2)
     5  undo      Delete  (of 2)
     6  snapshot  Save
replay --to-event 5 vs saved board, fills stripped: nonfill_diff=0
```

Real eeschema session:

```
     1  snapshot  Open
     2  commit    Draw Wires
     3  commit    Draw Wires
     4  undo      Draw Wires  (of 3)
     5  redo      Draw Wires  (of 3)
     6  snapshot  Save
replay --to-event 5 vs saved schematic (both upgraded, same folder layout): diff_lines=0
wires (grep -o): original 470, after event 3: 471, after event 4: 471
```

Journal left open on quit (before the `doCloseWindow` hook):

```
StickHub.kicad_journal        4096
StickHub.kicad_journal-shm   32768
StickHub.kicad_journal-wal 2842832     <- pcbnew exit=0, but Close() never ran
```

After: `StickHub.kicad_journal 2723840`, no `-wal`, no `-shm`.

Schematic replay window zoom (diagnostic print, before the fix):

```
DBGFIT box 109282 102597 3944314 2706353 scale 62.3443 ... client 881 720 zoom 2.06174e+06
```

`VIEW::SetViewport` sized the view from the GAL's screen size, which the schematic canvas had
not updated yet; the window showed a few pins at maximum zoom. Fit is now computed from the
canvas client size, like `COMMON_TOOLS::doZoomFit`.

## Measured and REJECTED (do not retry)

- "Connectivity cleanup appends its pickers to the top undo command, so journaling the top
  command covers it" (original NOTES hook note 2). Wrong: `aLastChangeList` is read-only;
  cleanup stages on the commit after its undo entry was stored and `clear()` drops it.
- "Skip `ZONE_FILL_OP` commits, fills are derived data." Also skips Update PCB from Schematic
  with new footprints. Drop identical before/after instead.
- "Format the picker link for a modified footprint." Mandatory field KIIDs are regenerated by
  the copy constructor (`*existingField = *field` does not copy `m_Uuid`).
- "`SETTINGS_MANAGER::LoadProject` returning false means the project did not load." It returns
  false for minimal project files (`{}`) and loads them anyway; check `GetProject()`.
- "Hide the ratsnest with `BOARD::SetElementVisibility`." Does nothing on a board without a
  project; set the view layer directly.
- "Close the journal in the editor's destructor." KiCad can exit before the frame is destroyed;
  close it in `doCloseWindow`.
- "Rename a generator to test replay of a modified generator." KiCad's own loader never restores
  a generator's `(name ...)`; use a property that round-trips (locked).
- "Pass `--video -file.mp4` to test ffmpeg option injection." The CLI parser rejects values
  starting with '-', and the GUI picker returns absolute paths; test a `proto:` name instead.

## Measurement traps hit

- Under plain `docker run` the CLI is PID 1, which ignores SIGPIPE, so the SIGPIPE crash does not
  show. Use `docker run --init` (the CLI tests do).
- `SCH_SCREEN::Items().OfType( T ).empty()` reads a per-type count that does not match iteration
  after removals; count by iterating.
- `SCHEMATIC::CleanUp` without a schematic holder (QA) only stages changes; it does not edit the
  screen. Apply the staged changes in the test, as the editor would.
- `grep -c '(wire'` on a replay output counts lines, not wires: replay output is not
  prettified. Use `grep -o ... | wc -l`.
- Comparing a replayed schematic against a saved copy in a folder without the `.kicad_pro`
  gives hundreds of `(project "" ...)` differences after `sch upgrade`; copy the project file
  into both folders.
- The first GUI run drew wires off-canvas: the editor window is 1280x720 under Xvfb, not the
  1600x1000 screen. Take coordinates from a screenshot.
- `wxLogTrace` output never appears in the GUI runs here; a temporary `fprintf( stderr, ... )`
  was used for the zoom diagnosis and removed.

## Corrections

None yet.

## Open, not yet answered

- The new tests were not run against the pre-review code to show each one fails there; several
  use APIs added by the fixes. The scenarios follow the reviewers' traced paths, and two fixes
  were themselves corrected by the new tests (path normalization, `LoadProject`).
- The post-push cleanup path was exercised by the unit test, not by a GUI session: the wire
  tool merges collinear wires inside its own commit, so the session produced no separate
  cleanup event. A GUI case that triggers cleanup after Push (e.g. dragging a symbol so wires
  overlap) is not covered.
- Settings stored only in the project file (net classes in Board Setup) reach a snapshot only
  when that file is written to disk.
- Windows and macOS were not built or run; the ffmpeg launch has a separate Windows branch
  (`_popen` with a refused-character list) that is untested.
