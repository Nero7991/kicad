# Journal change feed: second editor could not start its feed

## The question

2026-12-17, branch `edit-journal-11` (KiCad 11.0.0-rc1 plus the edit journal), Docker image
`kicad-ej11-build`, KiCad project manager under Xvfb with the schematic and board editors open.
`GetJournalFeed` for the schematic returned `ipc:///tmp/kicad/api-feed-<pid>.sock`; the same call
for the board returned `AS_INTERNAL_ERROR: the journal feed could not be started`. The unit test
`ApiJournal/ChangeFeed` passed.

## The answer

`JOURNAL_FEED` kept its state in file statics in `common`, which is a static library linked into
each editor kiface (`_eeschema.kiface`, `_pcbnew.kiface`). Each kiface therefore had its own feed,
and both tried to listen on the same socket name (same pid). The second `nng_listen` failed with
address in use. Fix: name the socket after the editor (`api-feed-<pid>-sch.sock`,
`api-feed-<pid>-pcb.sock`); each editor serves its own feed.

## Procedure

1. Ran the agent scenario (`agent11.py`): it asked the schematic first, then the board. The
   schematic call succeeded, the board call failed. That ordering pointed at a second start,
   not at nng or the socket folder.
2. Earlier failure in the unit test (same symptom, different cause): `/tmp/kicad` did not exist
   because no API server had run. Fixed by creating the folder in `Acquire`. Ruled out for the
   GUI, where the API server had already created it.
3. Checked how `common` is linked: `add_library( common STATIC ... )`, linked into each kiface.
   File statics in `common` are per kiface, not per process.

## Evidence

    FEED ipc:///tmp/kicad/api-feed-1827-sch.sock ipc:///tmp/kicad/api-feed-1827-pcb.sock

after the fix; the feed delivered 15 of 15 journal events across both editors.

## Measured and REJECTED (do not retry)

- A single process-wide feed shared by both editors: not possible with state in `common`
  without moving it into a shared library (kicommon), which would be a larger change to KiCad's
  build than this fork allows.

## Measurement traps

- `WXTRACE=KICAD_EDIT_JOURNAL` printed nothing in the GUI log, so the `nng_strerror` message was
  never seen; the cause was found from the call order and the link layout.
- The same applies to `EDIT_JOURNAL::SetWrittenListener`: each kiface has its own listener, set
  by its own journal handler. That is correct here, but anything else stored in `common` statics
  is per editor too.

## Open

- None for the feed. Clients subscribe to both urls when they want both editors.
