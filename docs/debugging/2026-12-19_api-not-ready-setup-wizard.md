# API answers AS_NOT_READY from the desktop install (2026-12-19)

## The question

Reported by the openwatch-hardware session, 2026-12-19 ~21:30 UTC. Build: edit-journal-11 at
`e29326f9ef` (11.0.0-rc1-21), installed in `~/.local/opt/kicad-ej11`, run with
`tools/edit_journal/desktop/kicad-ej11` in the `kicad-ej11-build` image on the workstation's xrdp
display `:10.0`. They started `eeschema openwatch.kicad_sch`; both `/tmp/kicad/api.sock` and
`/tmp/kicad/api-7.sock` answered `GetOpenDocuments` with `AS_NOT_READY` ("KiCad is not ready to
reply") for 60+ s. `xwd -root` returned an all-white image.

## The answer

Every launch stopped in KiCad 11's first-run "KiCad Setup" wizard, because
`~/.config/kicad/11.0` had no global library tables. The wizard runs before the file is opened
and before `SetReadyToReply()`, so the API answers `AS_NOT_READY` until someone finishes it. The
launcher now writes the three global tables itself, as the wizard's default choice would.
Separately, every container ran KiCad as pid 7, so socket names that include the pid would
collide; the launcher now uses `--pid host`.

## Procedure

1. Window list on the display, not a root screenshot: `DISPLAY=:10.0 xwininfo -root -tree`.
   It showed `"KiCad Setup"` (680x465) as a child of the eeschema leader, alongside
   `"untitled [Unsaved] — Schematic Editor"`. Two `"KiCad Setup"` windows existed: the
   `kicad-ej11-app` started 2026-12-18 had sat on the same wizard since then.
2. Window screenshot by id, from inside the image (host has no ImageMagick):
   `import -window 0x4c00130`. It showed "Welcome to KiCad 11.0 ... starting for the first
   time, or some of its configuration files are missing".
3. Source for "not ready": `KICAD_API_SERVER::onApiRequest` replies `AS_NOT_READY` while
   `m_readyToReply` is false. It is set in `single_top.cpp` (`SetReadyToReply()`), after
   `STARTWIZARD::CheckAndRun( frame )`, then `OpenProjectFiles`, and in `kicad/kicad.cpp` for
   the project manager. So a modal wizard blocks both the file and the API.
4. Why the wizard shows: `STARTWIZARD::CheckAndRun` runs if any provider `NeedsUserInput()`.
   - Settings: `SettingsDirectoryValid()`. This passed, since the directory existed.
   - Privacy: both `do_not_show_again` prompts were already true, seeded by the launcher.
   - Libraries: `!LIBRARY_MANAGER::GlobalTablesValid()`. `sym-lib-table`, `fp-lib-table` and
     `design-block-lib-table` were missing from `~/.config/kicad/11.0`.
5. Socket names: `api.sock` belonged to the first instance. The second instance found it in use
   and named its own `api-%lu.sock` after `wxGetProcessId()`, which is 7 inside the container.
   `JOURNAL_FEED` names feeds `api-feed-%lu-<sch|pcb>.sock` the same way, so two editors in two
   containers would both try `api-feed-7-sch.sock`.
6. Fix check: stopped `kicad-ej11-app` (idle on the wizard, nothing open) and relaunched with
   the new launcher. It went straight to the "KiCad 11.0" project manager. `GetVersion` on
   `/tmp/kicad/api.sock` returned status 1 (`AS_OK`) and `11.0.0-rc1-21-ge29326f9ef`.
   `docker run --pid host` printed host pid 108734 for `$$`.

## Evidence

```
0x4600003 "kicad": ("kicad" "KiCad")  200x200+0+0
0x4c00130 "KiCad Setup": ("eeschema" "eeschema")  680x465+5+29  +1171+631
0x4c0011f "untitled [Unsaved] — Schematic Editor": ("org.kicad.eeschema" ...)  3012x1592+0+24
```

```
/tmp/kicad: api-7.sock (2026-12-19 14:30), api.sock (2026-12-18 06:42), api.lock
~/.config/kicad/11.0: 3d 3d_viewer.json colors cvpcb.json eeschema.json fpedit.json
  kicad_common.json kicad.json pcbnew.json symbol_editor.json toolbars   (no *-lib-table)
```

After the fix:

```
0x460001b "KiCad 11.0": ("org.kicad.kicad" "org.kicad.kicad")  1250x612
GetVersion on api.sock -> status 1, 11.0.0-rc1-21-ge29326f9ef
```

## Measured and REJECTED (do not retry)

- Root-window screenshots on xorgxrdp (`xwd -root`, `import -window root`): white or black
  every time, even with windows mapped. They show nothing about dialogs. Use `xwininfo -root
  -tree` and `import -window <id>`.
- Importing the KiCad 10 tables instead of writing defaults: `~/.config/kicad/10.0` has no
  library tables at all, so there was nothing to import.

## Measurement traps

- `AS_NOT_READY` looks like a slow start, and waiting longer does not help. A modal dialog that
  nobody answers keeps it there forever.
- The window title `untitled [Unsaved]` made it look as if the file argument was ignored. The
  file is opened only after the wizard closes.
- `api-7.sock` looks like a host pid, but it is the pid inside the container.
- gdb cannot attach inside the container (no ptrace capability), so backtraces are not an
  option there; read the window tree instead.

## Corrections

None.

## Open

- The instance openwatch-hardware started before the fix still shows the wizard. That session
  was asked to restart it.
- Clicking through the wizard was not tested, so its exact output is unknown. The seeded tables
  follow `LIBRARY_MANAGER::CreateGlobalTable` (one `Table` row named `KiCad`, pointing at
  `StockTablePath`), with the path resolved as for a standard install.
