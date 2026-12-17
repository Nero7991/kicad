"""Edit journal, undo/redo, change feed and schematic wiring commands of the KiCad IPC API, for
use with kicad-python (kipy).

These commands exist only in the edit-journal fork of KiCad.  See README.md in this folder.

    from kipy import KiCad
    from kicad_journal import Journal, Wiring

    kicad = KiCad(timeout_ms=60000)
    journal = Journal.for_board(kicad)
    for event in journal.events():
        print(event.id, event.label)

    for event in journal.follow():          # blocks; yields each new edit as it happens
        print(event.event.label, len(event.changes))
"""

from __future__ import annotations

import time
from typing import Iterator

import pynng
from kipy import KiCad
from kipy.proto.common.types import base_types_pb2

import journal_commands_pb2 as jc
import schematic_wiring_commands_pb2 as sw

__all__ = ["Journal", "JournalError", "Wiring", "jc", "sw"]


class JournalError(RuntimeError):
    pass


class Journal:
    """The edit journal of one open document (a board or a schematic)."""

    def __init__(self, kicad: KiCad, document: base_types_pb2.DocumentSpecifier):
        self._kicad = kicad
        self._doc = document

    @classmethod
    def for_board(cls, kicad: KiCad | None = None) -> Journal:
        kicad = kicad or KiCad()
        docs = kicad.get_open_documents(base_types_pb2.DocumentType.DOCTYPE_PCB)
        if not docs:
            raise JournalError("no board is open")
        return cls(kicad, docs[0])

    @classmethod
    def for_schematic(cls, kicad: KiCad | None = None) -> Journal:
        kicad = kicad or KiCad()
        docs = kicad.get_open_documents(base_types_pb2.DocumentType.DOCTYPE_SCHEMATIC)
        if not docs:
            raise JournalError("no schematic is open")
        return cls(kicad, docs[0])

    def _send(self, command, response_type):
        command.document.CopyFrom(self._doc)
        return self._kicad._client.send(command, response_type)

    def info(self) -> jc.JournalInfoResponse:
        return self._send(jc.GetJournalInfo(), jc.JournalInfoResponse)

    def events(self, after: int = 0, limit: int = 0) -> list[jc.JournalEvent]:
        """Events oldest first.  With limit, call again with after=<last id> for the next page."""
        reply = self._send(jc.GetJournalEvents(after_event_id=after, limit=limit), jc.JournalEventsResponse)
        return list(reply.events)

    def changes(self, event_id: int) -> jc.JournalEventChangesResponse:
        """The item changes of a commit, or of the commit an undo/redo refers to."""
        return self._send(jc.GetJournalEventChanges(event_id=event_id), jc.JournalEventChangesResponse)

    def state(self, event_id: int = 0, refill_zones: bool = False) -> dict[str, str]:
        """The design files as they were right after event_id (0: the newest event)."""
        reply = self._send(jc.GetJournalState(event_id=event_id, refill_zones=refill_zones),
                           jc.JournalStateResponse)
        if not reply.clean:
            print(f"warning: some events up to {reply.event_id} did not apply cleanly")
        return {f.name: f.content for f in reply.files}

    def start_video(self, path: str, **options) -> int:
        """Start rendering an .mp4; options are the fields of StartJournalVideo.  Returns a job id."""
        reply = self._send(jc.StartJournalVideo(path=path, **options), jc.JournalVideoJobResponse)
        return reply.job_id

    def video_status(self, job_id: int) -> jc.JournalVideoStatusResponse:
        return self._send(jc.GetJournalVideoStatus(job_id=job_id), jc.JournalVideoStatusResponse)

    def wait_video(self, job_id: int, timeout_s: float = 600.0, poll_s: float = 1.0):
        deadline = time.monotonic() + timeout_s
        while True:
            status = self.video_status(job_id)
            if status.state != jc.JJS_RUNNING:
                if status.state != jc.JJS_SUCCEEDED:
                    raise JournalError(f"video failed ({status.exit_code}): {status.output}")
                return status
            if time.monotonic() > deadline:
                raise JournalError(f"video job {job_id} still running after {timeout_s} s")
            time.sleep(poll_s)

    # Undo and redo

    def undo_history(self) -> jc.UndoHistoryResponse:
        return self._send(jc.GetUndoHistory(), jc.UndoHistoryResponse)

    def undo(self, count: int = 1) -> jc.UndoRedoResponse:
        """Undo up to count steps, as the editor's Undo command.  Refused while the editor is busy."""
        return self._send(jc.UndoEdits(count=count), jc.UndoRedoResponse)

    def redo(self, count: int = 1) -> jc.UndoRedoResponse:
        return self._send(jc.RedoEdits(count=count), jc.UndoRedoResponse)

    # Change feed

    def feed_url(self) -> str:
        return self._send(jc.GetJournalFeed(), jc.JournalFeedResponse).url

    def follow(self, timeout_s: float | None = None, catch_up_after: int | None = None
               ) -> Iterator[jc.JournalFeedEvent]:
        """Yield each journal event of this document's editor as it is written.

        With catch_up_after, events after that id that were written before the subscription took
        effect are yielded first (as JournalFeedEvent without item lists).  With timeout_s, stop
        after that long without an event.
        """
        recv_ms = int(timeout_s * 1000) if timeout_s else -1
        with pynng.Sub0(dial=self.feed_url(), recv_timeout=recv_ms) as sub:
            sub.subscribe(b"")
            seen = 0
            if catch_up_after is not None:
                time.sleep(0.2)  # let the subscription reach KiCad
                for event in self.events(after=catch_up_after):
                    yield jc.JournalFeedEvent(document_type=self._doc.type, event=event)
                    seen = event.id
            while True:
                try:
                    message = jc.JournalFeedEvent.FromString(sub.recv())
                except pynng.exceptions.Timeout:
                    return
                if message.event.id > seen:
                    yield message


class Wiring:
    """Pin listing and wiring commands for the open schematic."""

    def __init__(self, kicad: KiCad, document: base_types_pb2.DocumentSpecifier):
        self._kicad = kicad
        self._doc = document

    @classmethod
    def for_schematic(cls, kicad: KiCad | None = None) -> Wiring:
        kicad = kicad or KiCad()
        docs = kicad.get_open_documents(base_types_pb2.DocumentType.DOCTYPE_SCHEMATIC)
        if not docs:
            raise JournalError("no schematic is open")
        return cls(kicad, docs[0])

    def _send(self, command, response_type):
        command.header.document.CopyFrom(self._doc)
        return self._kicad._client.send(command, response_type)

    @staticmethod
    def _pin(symbol_id: str, pin: str) -> sw.PinReference:
        return sw.PinReference(symbol=base_types_pb2.KIID(value=symbol_id), pin=str(pin))

    @staticmethod
    def _stub(stub_mm: float | None) -> base_types_pb2.Distance:
        return base_types_pb2.Distance(value_nm=int(round(stub_mm * 1e6)) if stub_mm else 0)

    def pins(self, symbol_id: str) -> sw.SymbolPinsResponse:
        """Pins of a symbol with connection points, exit directions and nets."""
        request = sw.GetSymbolPins(symbol=base_types_pb2.KIID(value=symbol_id))
        return self._send(request, sw.SymbolPinsResponse)

    def connect_pins(self, from_symbol: str, from_pin: str, to_symbol: str, to_pin: str,
                     stub_mm: float | None = None) -> sw.WiringResponse:
        request = sw.ConnectPins(to=self._pin(to_symbol, to_pin), stub_length=self._stub(stub_mm))
        getattr(request, "from").CopyFrom(self._pin(from_symbol, from_pin))
        return self._send(request, sw.WiringResponse)

    def connect_to_net(self, symbol_id: str, pin: str, net: str, global_label: bool = False,
                       stub_mm: float | None = None) -> sw.WiringResponse:
        request = sw.ConnectPinToNet(pin=self._pin(symbol_id, pin), net=net,
                                     kind=sw.NLK_GLOBAL if global_label else sw.NLK_LOCAL,
                                     stub_length=self._stub(stub_mm))
        return self._send(request, sw.WiringResponse)
