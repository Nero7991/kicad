# Journal replay: items "appear twice" after replaying onto a snapshot

## The question (2026-10-19)

Build: branch `edit-journal` off tag 10.0.7, Docker Ubuntu 24.04 build (`build/docker`).
Test: `qa_eeschema --run_test=SchEditJournal/FormattedItemsParseBack` on
`qa/data/eeschema/netlists/complex_hierarchy_shared`.

Symptom: after re-applying every item's own formatted state, the replayed schematic had
**256** journaled items where the reference had **236**. A first version of the test crashed with
SIGSEGV in `SCH_SHEET::GetName` from `SCHEMATIC::RefreshHierarchy` (separate cause, below).

## The answer

Files written before KIIDs existed for an item type (here: junctions with no `(uuid ...)`) get a
**fresh random KIID on every load**. Two loads of the same file therefore disagree on those
items' KIIDs, so a snapshot read from disk cannot be matched against KIIDs that commits
reference from the editor's in-memory design. Snapshots must be the **formatted in-memory
design** (`FormatBoardToFormatter`, `FormatSchematicToFormatter`), not the file on disk.

## Procedure

1. Printed every key present in the replayed schematic but not the reference
   (`checkSame` "unexpected" messages). All 20 extras were `(junction ...)` items; 8 + 8 + 4
   across the three screens, equal to the total junction count.
2. Counted junctions and successful `FormatItem` calls per screen on the reference
   (isolates "junctions not formatted" from "junctions differ"): all 20 formatted.
3. Printed the KIIDs formatted in the reference: they differ from the "unexpected" KIIDs, so
   the replayed copy holds the same junctions under different ids.
4. `grep` of the unexpected KIIDs in the test data: no hits. The file has
   `(junction (at 81.28 63.5) (diameter 1.016) (color 0 0 0 0))` with no uuid, confirming the
   ids are generated at load.

## Evidence

```
unexpected complex_hierarchy.kicad_sch 0967eb9f-... (junction (at 81.28 63.5) ...)
DBG complex_hierarchy.kicad_sch junctions 8 formatted 8
DBG2 complex_hierarchy.kicad_sch 7efc383b-... len 104
$ grep -n "81.28 63.5" complex_hierarchy.kicad_sch
517:  (junction (at 81.28 63.5) (diameter 1.016) (color 0 0 0 0))
```

After switching both editors' snapshots to in-memory formatting and loading the test's replay
copy from `reference.SaveState()`: 236 items round-trip, all journal tests pass.

## Separate cause: the SIGSEGV

`SCHEMATIC::Root()` is a virtual root whose screen holds the top-level `SCH_SHEET` objects.
They are also referenced from `SCHEMATIC::m_topLevelSheets`. Replacing one through the
applier deleted it, and `RefreshHierarchy` then dereferenced the dangling pointer. The journal
now skips the virtual root screen entirely (`SCH_EDIT_JOURNAL::FormatItem` and
`BuildChanges`).

## Measured and REJECTED (do not retry)

- "Formatting drops junctions": rejected by step 2 (20 of 20 formatted).
- "The parser creates extra junctions": rejected by step 3; the extras are the original
  junctions under load-time ids, not new geometry.

## Measurement traps

- Two independent loads of a legacy file look identical in a text diff of positions but not
  in KIIDs. Any test that loads the "same" project twice and compares by KIID is invalid for
  pre-UUID files; build the second copy from the first copy's formatted state.

## Open, not yet answered

- The PCB side has the same exposure for any board item type whose file form lacks a uuid;
  the fix (in-memory snapshot) covers it, but no legacy-board test exists yet.
