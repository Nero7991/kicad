# Replay video of a sub-sheet fails (2026-12-21)

## The question

Reported by the openwatch-hardware session, 2026-12-21: "`kicad-cli sch replay --video` fails for a
sub-sheet ... stops at 'Rendering 40%' with 'Video export failed', exit code 0, and leaves a
262-byte mp4." Build: edit-journal-11 desktop install (`e29326f9ef`), journal of 1008 events,
`--sheet mcu.kicad_sch`, a sheet created partway through. `--sheet /` worked.

## The answer

At events where the sheet does not exist, `SCH_REPLAY_RENDERER::Render` returned an empty image and
`ExportJournalVideo` treats that as a failure. It now draws an empty sheet at those events.

## Procedure

1. Ran the reported command on a copy of the journal. Same failure in 0.7 s, which rules out
   anything that depends on their session or on load.
2. Read the progress arithmetic. Pass 1 (camera extents) covers 0 to 49%, pass 2 (rendering) the
   rest. Stopping after "40%" therefore means the first rendered frame failed.
3. Read the first-frame path: `screen()` finds no screen for the key, `Render` returns
   `wxImage()`, `!frame.IsOk()` aborts. Pass 1 skips the same events because their extents are empty.
4. Regression test `SchEditJournal/VideoOfSheetMissingAtSomeEvents` (sheet deleted, then undone).
   It failed at `missing.IsOk()` before the fix and passes after.
5. Reran the reported command with the new build and looked at an early and a late frame.

## Evidence

```
before: Rendering 40% / Video export failed: Writing ../x.mp4      rc=2, 262 bytes
after:  Rendering 90% / Writing ../x.mp4 (2016 frames)             rc=0, 1197091 bytes
ffprobe: 1920x1080, 67.2 s, 2016 frames; frame at 2 s blank, last frame the full MCU sheet
--sheet nosuch.kicad_sch: "Nothing to draw in the selected range."
```

## Measured and REJECTED (do not retry)

- ffmpeg failing or closing the pipe: the export aborts before any frame is written. The 262-byte
  mp4 is what ffmpeg writes for an empty input.

## Measurement traps

- "Video export failed: Writing x.mp4" reads like an output problem. The message now names the
  event that could not be drawn.
- The reported exit code 0 was not reproduced; the CLI returned 2. A shell pipeline such as
  `| tail` reports the last command's status, which is the probable reason (not confirmed).
- In qa_eeschema, `SCH_PAINTER` crashes unless `Kiface().InitSettings()` was called first.

## Corrections

- WITHDRAWN: the first reading, after reproducing, was that ffmpeg had stopped accepting frames.
  It was a guess from the message and wrong; see REJECTED.

## Open

- A failed export still leaves the truncated mp4 behind.
- One video covering all sheets is requested, not implemented.
