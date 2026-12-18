# Edit journal over the IPC API

The edit-journal fork adds commands to the KiCad IPC API so a script or an agent can read the
edit history of the open board or schematic, render it, follow edits live, undo and redo, and
wire schematic pins. The journal, feed and undo commands are in
`api/proto/common/commands/journal_commands.proto`; the wiring commands are in
`api/proto/schematic/schematic_wiring_commands.proto`.

## History

| Command | Returns |
|---|---|
| `GetJournalInfo` | Whether recording is on, the journal file, event count, newest event id, write failures |
| `GetJournalEvents` | Events oldest first: id, time, kind (commit, undo, redo, snapshot), label, referenced commit. Paged with `after_event_id` and `limit` |
| `GetJournalEventChanges` | The items a commit changed, with before and after S-expressions. For an undo or redo, the changes of the commit it refers to |
| `GetJournalState` | The design files as they were right after an event, rebuilt from the journal. The open design is not touched |
| `StartJournalVideo` | Starts `kicad-cli pcb/sch replay --video` in the background and returns a job id |
| `GetJournalVideoStatus` | Running, succeeded or failed, with the kicad-cli output |

Every request names a document. A board (`DOCTYPE_PCB` with `board_filename`) is answered by the
board editor, a schematic (`DOCTYPE_SCHEMATIC`) by the schematic editor; each sees only its own
events. Queued journal writes are flushed before every read, so an edit made a moment earlier,
by a person or through the API, is already listed.

Edits made through the stock API commands (`CreateItems`, `UpdateItems`, `DeleteItems`,
commits) are journaled like edits made by hand.

## Change feed, undo and redo

| Command | Returns |
|---|---|
| `GetJournalFeed` | The url of an nng pub0 socket. Subscribe (sub0, empty topic) and each journal event arrives as a `JournalFeedEvent` once written: editor, journal file, the event, and for a commit the ids, types and change kinds of the items it changed |
| `GetUndoHistory` | Undo and redo counts and the labels of the next undo and redo |
| `UndoEdits`, `RedoEdits` | Run the editor's own Undo or Redo up to `count` times. Return the steps done, the new history, and the journal events written |

The board and schematic editors each have their own feed; ask each document for its url.
Messages published before the subscription takes effect are lost, so after subscribing, read
`GetJournalEvents` from the last id you know (`Journal.follow(catch_up_after=...)` does this).
The feed and the reported events need recording on; undo and redo work either way. Undo and
redo are refused with `AS_BUSY` while an interactive tool or dialog is active.

## Schematic wiring

| Command | Returns |
|---|---|
| `GetSymbolPins` | A symbol's pins on its sheet: number, name, connection point, the direction the pin leaves the symbol, electrical type, net |
| `ConnectPins` | Draws a wire between two pins on the same sheet: a stub out of each pin, joined by at most two segments, or one straight wire when the pins face each other. Adds junctions where the wire lands on another wire |
| `ConnectPinToNet` | Draws a short wire out of a pin and puts a local or global label with the net name at its end |

Symbols are named by KIID and pins by number. Each command is one undoable edit and is
journaled. Routes are orthogonal but do not avoid other items, so run ERC afterwards. The
reply's `net` is the net the pin ended up on. With KiCad 11's connectivity engine, reading a
net rebuilds connectivity first, as `GetSchematicNetlist` does; while the editor is busy,
nets are left empty. These commands are served by the schematic editor in the GUI and by
`kicad-cli api-server` for a schematic opened with `OpenDocument` or created with
`CreateDocument`. The journal commands are GUI only, since the headless server keeps no journal.

## Setup

1. In KiCad, turn on Preferences > Plugins > Enable KiCad API, and edit journal recording
   (`"edit_journal": { "enabled": true }` in `kicad_common.json`).
2. Open the board or schematic. The journal commands become available once a design is open.
3. `pip install kicad-python` (0.9.x), then put this folder on `sys.path`.
   `journal_commands_pb2.py` and `schematic_wiring_commands_pb2.py` are generated; run
   `gen_python.sh` after changing the .proto files.

## Python

```python
from kipy import KiCad
from kicad_journal import Journal

journal = Journal.for_board(KiCad(timeout_ms=60000))

for event in journal.events():
    print(event.id, event.label)

changes = journal.changes(event.id)       # before/after of each item
files = journal.state(event_id=1234)      # {"board.kicad_pcb": "..."}

job = journal.start_video("replay.mp4", width=1280, height=720, overlay=True)
status = journal.wait_video(job)
```

`Journal.for_schematic()` does the same for the schematic editor; `state()` then returns every
sheet file of the project and the `.kicad_pro` file.

```python
from kicad_journal import Journal, Wiring

kicad = KiCad(timeout_ms=60000)
sch = Journal.for_schematic(kicad)
wiring = Wiring.for_schematic(kicad)

pins = wiring.pins(symbol_id)                          # positions, directions, nets
wiring.connect_pins(r1_id, "2", r2_id, "1")
wiring.connect_to_net(u1_id, "7", "SDA", global_label=True)

sch.undo()                                             # the last edit, as Ctrl+Z
for event in sch.follow(catch_up_after=last_id):       # every edit, by anyone, as it happens
    print(event.event.label, [c.id.value for c in event.changes])
```

## Notes

- `GetJournalState` runs on the editor's UI thread and replays from the nearest snapshot, so a
  long history on a large board can take seconds. Use a client timeout well above kipy's 2 s
  default.
- Videos are rendered by a separate kicad-cli process, so the editor stays responsive. The path
  must end in `.mp4` and is taken relative to the project folder. Without ffmpeg, kicad-cli
  writes PNG frames and says where in the job output.
- KiCad 11 has a much larger API of its own, including schematic editing; these journal
  commands are an addition to it and are not upstream. On the 10.0.7 branch, standalone
  eeschema does not answer `Ping` (stock behavior); in 11 it does.
