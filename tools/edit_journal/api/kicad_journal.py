"""Edit journal commands of the KiCad IPC API, for use with kicad-python (kipy).

These commands exist only in the edit-journal fork of KiCad 10.  See README.md in this folder.

    from kipy import KiCad
    from kicad_journal import Journal

    journal = Journal.for_board(KiCad(timeout_ms=60000))
    for event in journal.events():
        print(event.id, event.label)
"""

from __future__ import annotations

import time

from kipy import KiCad
from kipy.proto.common.types import base_types_pb2

import journal_commands_pb2 as jc

__all__ = ["Journal", "JournalError", "jc"]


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
