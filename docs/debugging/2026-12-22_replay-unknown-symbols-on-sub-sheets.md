# Symbols on a sub-sheet replay as "??" (2026-12-22)

## The question

Reported by the openwatch-hardware session, 2026-12-21: "in `kicad-cli sch replay --video`, a
symbol whose lib_id is new to the sheet is drawn as a '??' box from the event that places it until
the next `snapshot` (Save) event, then it appears correctly." Build: edit-journal-11 at
`209436627d`. Journal: `openwatch.kicad_journal`, 1759 events; U4 on `mcu.kicad_sch` was "??" from
about event 615 to the Save near 996.

## The answer

The journal recorded symbols on sub-sheets without their library definition, because
`SCH_EDIT_JOURNAL::FormatItem` gave KiCad's formatter the root sheet's path and the formatter
takes definitions from the screen that path ends in. Recording is fixed, and replay of existing
journals takes the missing definition from the next snapshot.

## Procedure

1. Read the stored rows, not the code: for each symbol change, does `after` contain
   `(symbol "<lib_id>"`? This separates a recording fault from a replay fault. 118 of 664 rows had
   none, U4's add (event 612) among them.
2. Compared what those rows had in common: all on sub-sheets, with a part the root does not use.
3. Read `Format( SCH_SELECTION* )`: `screen = aSelectionPath->LastScreen()`, and `FormatItem`
   passed `Hierarchy().front()`.
4. Tests, both failing before the fix: `SubSheetSymbolCarriesDefinition` (recording) and
   `MissingDefinitionComesFromLaterSnapshot` (existing journals).
5. Replayed the whole reported journal (`--follow`, 320x180, 1000 events/s: seconds, not a minute)
   with a temporary `fprintf( stderr )` where a symbol is applied, counting definitions recovered
   and still missing. Control: the same journal with its snapshots after event 611 removed.

## Evidence

```
symbol rows:  add with definition 193, without 58; modify with 353, without 60
event 612     mcu.kicad_sch add openwatch:ESP32-S31NRV16, no definition
after the fix, full journal:      0 missing, 202 recovered
control, later snapshots removed: 202 missing (42 distinct symbols), 0 recovered
(both passes of the export, and undo/redo, are counted)
```

## Measured and REJECTED (do not retry)

- "The change records hold the instance but never its definition" (the reporter's guess, marked
  unchecked): 546 of 664 rows do hold it. It depends on the root sheet, not on whether the part
  is new to the sheet.

## Measurement traps

- `WXTRACE=KICAD_EDIT_JOURNAL` prints nothing from `kicad-cli`. A first count of 0 missing symbols
  taken that way was meaningless; the control also gave 0, which exposed it.
- `qa_api` and `qa_pcbnew` both open `api_kitchen_sink` in `qa/data/pcbnew`. Run at the same time,
  KiCad's project lock makes `ApiE2E/SaveDocumentAsSwitchesProject` fail. It passes when qa_api
  runs alone. This is the same mechanism as `2026-12-17_e2e-saveas-stale-lock.md`.

## Corrections

None.

## Open

- A part placed on a sub-sheet and removed before any snapshot has no definition anywhere in an
  old journal, and still shows as "??".
