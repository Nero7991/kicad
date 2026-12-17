# Wiring commands reported empty nets in the GUI

## The question

2026-12-17, branch `edit-journal-11`, KiCad project manager under Xvfb. After `ConnectPins`
between R99 pin 2 and R98 pin 2, `GetSymbolPins` reported `net: ""` for every pin, though the
wire was drawn and the headless unit test `SchApiWiring/ConnectTwoPins` passed.

## The answer

KiCad 11 enables a new connectivity engine by default (`ADVANCED_CFG::m_ConnectivityEngine`).
It publishes connectivity in `SCHEMATIC::Connectivity()` and no longer fills the per-item
`SCH_ITEM::Connection()` that the handler read. Fix: read nets with
`SCH_ITEM::GetConnectionName()`, which is engine aware, after `SCHEMATIC::RebuildConnectivity()`,
as upstream's `GetSchematicNetlist` does. The rebuild is skipped while the editor is busy, and
nets are then left empty.

## Procedure

1. The unit test passed because it called `ConnectionGraph()->Recalculate()` itself and read
   `Connection()`, the legacy path, so it never saw the engine's model.
2. Read `API_HANDLER_SCH::handleGetSchematicNetlist`: with the engine it rebuilds and walks
   `Connectivity().GetNetMap()`. Read `SCH_ITEM::GetConnectionName()`: with the engine on the
   main thread it reads `Connectivity().Connection( id, path )`.
3. Changed the handler and the tests: the tests now check the nets the API reports, so they
   cover whichever path is active.

## Evidence (after the fix)

    TO_NET created 2 net /AGENT_NET
    CONNECT created 3 points 4 net Net-(R98-Pad2)
    NETS R99 {'2': 'Net-(R98-Pad2)', '1': '/AGENT_NET'} R98 {'1': 'unconnected-(R98-Pad1)', '2': 'Net-(R98-Pad2)'}
    AFTER_UNDO R98.2 net {'1': 'unconnected-(R98-Pad1)', '2': 'unconnected-(R98-Pad2)'}

## Measured and REJECTED (do not retry)

- Reading `SCH_PIN::Connection( &path )` after the commit: empty with the engine on.

## Measurement traps

- A headless test that rebuilds the legacy graph by hand passes while the GUI fails. Test the
  value the API returns, not an internal structure.

## Open

- Rebuilding connectivity on every wiring call is the cost upstream already pays for netlists;
  not measured on a large schematic.
