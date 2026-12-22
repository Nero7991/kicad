# KiCad Edit Journal

This fork of KiCad 11.0.0-rc1 records every edit made in the board and schematic editors to a
per-project SQLite journal, and can replay that journal step by step, export a design at any
past event, or render the editing history to a video.

Branch: `edit-journal-11` (based on tag `11.0.0-rc1`). The original port on KiCad 10.0.7 is
branch `edit-journal`. Implementation notes and corrections to the design doc are in
[NOTES.md](NOTES.md).

## Building

The build runs inside an Ubuntu 24.04 container, so the host only needs Docker.

    docker build -t kicad-ej11-build -f tools/edit_journal/build.Dockerfile tools/edit_journal
    mkdir -p build/docker11
    docker run --rm -u $(id -u):$(id -g) -v $PWD:$PWD -w $PWD/build/docker11 kicad-ej11-build \
        cmake -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DKICAD_BUILD_QA_TESTS=ON \
              -DKICAD_USE_EGL=OFF -DKICAD_SIGNAL_INTEGRITY=OFF ../..
    docker run --rm -u $(id -u):$(id -g) -v $PWD:$PWD -w $PWD kicad-ej11-build \
        ninja -C build/docker11 kicad kicad-cli pcbnew eeschema resources/images.tar.gz

The only new dependency is SQLite 3 (`libsqlite3-dev`). Video export needs `ffmpeg` on the
PATH at run time; without it a PNG sequence is written instead.

To run from the build directory, set `KICAD_RUN_FROM_BUILD_DIR=1`.

### Installing on a desktop

On a Linux desktop whose own libraries are too old for the build (for example Ubuntu 22.04),
install it to a prefix and run it in the build image with the host's display:

    mkdir -p ~/.local/opt/kicad-ej11
    docker run --rm -u $(id -u):$(id -g) -v $PWD:$PWD -v ~/.local/opt/kicad-ej11:$HOME/.local/opt/kicad-ej11 \
        -w $PWD/build/docker11 -e DESTDIR=$HOME/.local/opt/kicad-ej11 kicad-ej11-build ninja install/strip
    tools/edit_journal/desktop/install.sh

This adds a `kicad-ej11` command, menu entries and a desktop icon. `kicad-ej11 pcbnew file`
starts one editor; `kicad-ej11 kicad-cli ...` runs the CLI. The container sees `$HOME`, `/tmp`
and the current directory at their own paths, so host API clients reach `/tmp/kicad` and
scripts can use temporary directories. It uses the host's KiCad libraries from
`/usr/share/kicad`. Settings are kept in `~/.config/kicad/11.0`, apart from any installed KiCad.

`install.sh --default` makes this build the user's default KiCad: `kicad`, `eeschema`, `pcbnew`,
`gerbview`, `pl_editor`, `pcb_calculator` and `kicad-cli` in `~/.local/bin` link to the launcher,
the `org.kicad.*` menu entries and file associations open it, and a packaged KiCad stays
available as `kicad10`, `kicad10-cli` and a "KiCad 10" menu entry. `install.sh --remove-default`
undoes it. Files saved by KiCad 11 cannot be opened by KiCad 10.
Create `~/.local/opt/kicad-ej11` before the first `docker run`, or Docker creates it as root.

## Recording

Recording is off by default. Turn it on in either of these ways:

- set `"edit_journal": { "enabled": true }` in `kicad_common.json`, or
- start KiCad with `KICAD_EDIT_JOURNAL=1` in the environment.

While enabled, the board and schematic editors write `<project>.kicad_journal` next to the
`.kicad_pro`. Each journal holds:

- one event per commit, with the before and after state of every changed item,
- undo and redo events that point to the commit they reverse or reapply,
- a snapshot of the design when it is opened and each time it is saved. The first one is a
  compressed full copy; later ones are stored as compressed differences from the previous
  snapshot, so a save costs about the size of what changed since the last one. Every 51st
  snapshot of a file is a full copy again, which keeps rebuilding any version fast. Reopening an
  unchanged design stores nothing.

On a 1 MB board, the first snapshot takes about 190 KB and each later save a few hundred bytes
plus the edits themselves, so recording can stay on. Journals written before this change (schema
1, uncompressed snapshots) are read as they are and upgraded in place the next time an editor
opens them; an upgraded journal cannot be read by the earlier build.

Writes happen on a background thread, one transaction per event, so the editor is not slowed
down and a crash loses at most the event being written. If the journal cannot be written (disk
full, file locked by another program), the editor shows a warning on its info bar; your design
is never affected. The journal is not copied into the project's local history (`.history`).

While an editor has the journal open, SQLite keeps recent events in `<project>.kicad_journal-wal`
next to it; copy both files if you copy the journal then. Saving and closing the editor fold the
log back into the `.kicad_journal` file.

## Replaying in the editor

In the board or schematic editor, choose **File > Replay Edit History...**. The item is
enabled once the project has a journal.

The replay window works on a private copy of the design; the open document is never changed.

- The step buttons, the slider and the event list move through the history. The items that
  changed in the current event are briefly highlighted.
- Play replays at the selected speed (1 to 30 events per second) or at the recorded pace, with
  idle gaps capped at 2 seconds.
- **Export Video** writes an MP4 of the whole history or up to the current event. Choose
  **Canvas** to record what the window shows (zoom, the editor's layer visibility and colors) or
  **Offscreen** for a fixed full-design view rendered at the requested size.
- The window is independent of the editor: editing continues while it is open, and it closes
  when the editor closes or opens another project.

## Command line

    kicad-cli pcb replay --list project.kicad_journal
    kicad-cli pcb replay --to-event 120 -o board_at_120.kicad_pcb project.kicad_journal
    kicad-cli pcb replay --video history.mp4 --size 1920x1080 --events-per-second 10 \
        --overlay project.kicad_journal

    kicad-cli sch replay --list project.kicad_journal
    kicad-cli sch replay --to-event 40 -o schematic_at_40/ project.kicad_journal
    kicad-cli sch replay --video sheet.mp4 --sheet power.kicad_sch project.kicad_journal
    kicad-cli sch replay --video all.mp4 --follow --overlay project.kicad_journal

| Option | Meaning |
|---|---|
| `--list` | Print the events (id, time, kind, label) and exit |
| `--to-event ID` | Stop at this event id; default is the last event |
| `-o PATH` | Write the design at that event (a board file, or a directory of sheet files) |
| `--video PATH` | Write a video of the replay |
| `--fps N` | Video frame rate, default 30 |
| `--size WxH` | Video size, default 1920x1080 (rounded to even numbers) |
| `--events-per-second N` | Playback speed, default 10 |
| `--real-time` | Use the recorded timing instead, idle gaps capped at 2 s |
| `--overlay` | Draw the event label, time, sheet (schematic) and counter on each frame |
| `--skip-undone` | Video only: leave out edits that were later undone, their undo, and anything between |
| `--no-refill` | Board only: skip zone refill (faster) |
| `--sheet FILE` | Schematic only: sheet file to render, `/` for the root sheet |
| `--follow` | Schematic only: show the sheet each event changed, at least 1 s per visit; not with `--sheet` |

Replay output never replaces the project's own files: `pcb replay -o` refuses the project's
board and `sch replay -o` refuses the project folder. Sheets stored outside the project folder
are skipped with a warning rather than written outside the output folder.

## IPC API

With the KiCad API turned on (Preferences > Plugins), scripts and agents can list events, read
the item changes of each commit, rebuild the design at any event and start a video, through six
journal commands. See [api/README.md](api/README.md) for the commands and a Python helper for
kicad-python.

## Limitations

- Edits made outside the normal commit system (Board Setup, Edit Track & Via Properties, net
  renames, action plugins, sheet relinking, page and schematic setup) are captured as full
  snapshots when they happen. Settings stored only in the project file are captured when that
  file is written to disk.
- The replay window never shows the ratsnest.
- Zones are refilled during replay. The refilled polygons can differ slightly from fills
  stored in an older file even when the outlines are identical.
- Schematic videos show one sheet at a time. `--follow` switches to the sheet being edited; the
  export dialog in the replay window has no such option yet for its offscreen renderer.
- Journals recorded before 2026-12-22 lack the library symbol of parts placed on a sub-sheet.
  Replay takes it from the next snapshot that has it; a part that was removed before any
  snapshot can still show as "??".
- Canvas capture requires the OpenGL canvas.

## Tests

    docker run --rm -u $(id -u):$(id -g) -v $PWD:$PWD -w $PWD -e KICAD_RUN_FROM_BUILD_DIR=1 \
        kicad-ej11-build bash -c "ninja -C build/docker11 qa_common qa_pcbnew qa_eeschema && \
        build/docker11/qa/tests/common/qa_common --run_test='EditJournal*' && \
        build/docker11/qa/tests/pcbnew/qa_pcbnew --run_test='PcbEditJournal*' && \
        build/docker11/qa/tests/eeschema/qa_eeschema --run_test='SchEditJournal*'"

The command-line cases (hostile file names, ffmpeg failures, argument bounds, output
containment) are in `qa/tests/cli/test_replay.py`:

    docker run --rm --init -v $PWD:$PWD -w $PWD/qa/tests/cli -e KICAD_RUN_FROM_BUILD_DIR=1 \
        -e KICAD_CLI=$PWD/build/docker11/kicad/kicad-cli kicad-ej11-build \
        python3 -m pytest -q -p no:cacheprovider test_replay.py

For memory errors, configure a second tree with `-DCMAKE_BUILD_TYPE=Debug
-DKICAD_SANITIZE_ADDRESS=ON` and run the same unit tests with
`ASAN_OPTIONS=detect_leaks=0`.
