# Edit journal over the IPC API

The edit-journal fork adds six commands to the KiCad IPC API, so a script or an agent can read
the edit history of the open board or schematic and render it, without the replay window.
They are defined in `api/proto/common/commands/journal_commands.proto`.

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

## Setup

1. In KiCad, turn on Preferences > Plugins > Enable KiCad API, and edit journal recording
   (`"edit_journal": { "enabled": true }` in `kicad_common.json`).
2. Open the board or schematic. The journal commands become available once a design is open.
3. `pip install kicad-python` (0.9.x, the KiCad 10 client), then put this folder on `sys.path`.
   `journal_commands_pb2.py` is generated; run `gen_python.sh` after changing the .proto.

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

## Notes

- `GetJournalState` runs on the editor's UI thread and replays from the nearest snapshot, so a
  long history on a large board can take seconds. Use a client timeout well above kipy's 2 s
  default.
- Videos are rendered by a separate kicad-cli process, so the editor stays responsive. The path
  must end in `.mp4` and is taken relative to the project folder. Without ffmpeg, kicad-cli
  writes PNG frames and says where in the job output.
- Standalone eeschema in 10.0.x does not answer `Ping` or other common commands (stock
  behavior); the journal commands work. Under the KiCad project manager both work.
- Upstream KiCad 11 has a much larger API, including schematic editing; these journal commands
  are not part of it.
