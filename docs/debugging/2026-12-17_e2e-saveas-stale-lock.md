# ApiE2E/SaveDocumentAsSwitchesProject failed on edit-journal-11 only

## The question

2026-12-17, `build/docker11` (edit-journal-11 at ed3a0cb06f), `qa_api` full run:
`ApiE2E/SaveDocumentAsSwitchesProject` failed at test_api_e2e.cpp:973,
`moved.kicad_pro` not written after `SaveDocumentAs`. Reproducible in isolation.

## The answer

Not a code problem. `qa/data/pcbnew/~api_kitchen_sink.kicad_pro.lck` (ignored by git) was left
by an earlier test run on 2026-10-21 in a container that did not exit cleanly
(`{"hostname":"fdd82d9b5253","username":"ubuntu"}`). KiCad saw the project as locked and opened
it read-only, and `SETTINGS_MANAGER::SaveProjectAs` skips writing a read-only project file.
Removing the lock file makes the test and the whole `qa_api` suite pass.

## Procedure

1. Ran the test alone twice with a fresh `HOME`: failed both times (not flaky).
2. Read the path: `HEADLESS_PCB_CONTEXT::SaveBoardAs` -> `SaveProjectAs`, which copies the
   project's read-only flag and then `SaveToFile`, a no-op when read-only. None of our changes
   touch this path.
3. Built stock 11.0.0-rc1 in a fresh worktree (`build/stock-rc1-src`) and ran the same test:
   passed. So the difference was in our tree, but not necessarily our code.
4. Listed ignored files in `qa/data`: found the stale lock. The fresh worktree had none.
5. Moved the lock aside: the test and full `qa_api` pass.

## Measured and REJECTED (do not retry)

- "Upstream rc1 bug": withdrawn; stock rc1 passes in a clean checkout.
- "Our code (journal hooks, settings, kicad-cli replay) breaks save-as": stock code path is
  untouched and the test passes on our build once the lock is gone.

## Measurement traps

- I first reported this as most likely an upstream failure, before the stock build finished.
  That was wrong. Compare against a clean checkout before attributing a failure upstream.
- A git worktree does not carry ignored files, so it hides state left in the source tree.

## Open

- The lock came from a test run killed before cleanup. `git clean -nX qa/data` lists such
  leftovers before a test run.
