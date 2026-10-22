#
# This program source code file is part of KiCad, a free EDA CAD application.
#
# Copyright The KiCad Developers, see AUTHORS.txt for contributors.
#
#  This program is free software; you can redistribute it and/or modify
#  it under the terms of the GNU General Public License as published by
#  the Free Software Foundation; either version 2 of the License, or
#  (at your option) any later version.
#
#  This program is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#  GNU General Public License for more details.
#
#  You should have received a copy of the GNU General Public License
#  along with this program; if not, write to the Free Software
#  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
#  MA 02110-1301, USA.
#

"""Adversarial tests for `kicad-cli pcb replay` and `kicad-cli sch replay`.

Journals are written directly with sqlite3 in the edit journal's schema, so no editor is
needed.  The cases cover what must never happen: a file name reaching a shell, a crash when
ffmpeg dies, out-of-range arguments, and replay output landing outside the output folder or
on top of the project's own files.
"""

import hashlib
import re
import shutil
import signal
import sqlite3
import time
from pathlib import Path

import pytest

import utils


SCHEMA = """
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT);
INSERT INTO meta VALUES ('schema_version', '1');
CREATE TABLE events (id INTEGER PRIMARY KEY, ts REAL NOT NULL, editor TEXT NOT NULL,
                     kind TEXT NOT NULL, label TEXT, ref_event INTEGER);
CREATE TABLE changes (event_id INTEGER NOT NULL, kiid TEXT NOT NULL, item_type TEXT NOT NULL,
                      change TEXT NOT NULL, sheet TEXT, before TEXT, after TEXT);
CREATE TABLE snapshots (event_id INTEGER NOT NULL, file TEXT NOT NULL, content BLOB NOT NULL);
"""

DATA = Path( __file__ ).resolve().parents[2] / "data"


def write_journal( path: Path, editor: str, snapshot: dict, deletes: list = () ) -> None:
    """A journal with one snapshot and one delete commit per (kiid, before-state) pair."""
    db = sqlite3.connect( str( path ) )
    db.executescript( SCHEMA )
    t = time.time()

    cur = db.execute( "INSERT INTO events(ts, editor, kind, label) VALUES(?,?,?,?)",
                      ( t, editor, "snapshot", "Open" ) )

    for name, content in snapshot.items():
        db.execute( "INSERT INTO snapshots VALUES(?,?,?)", ( cur.lastrowid, name, content.encode() ) )

    for ii, ( kiid, before ) in enumerate( deletes ):
        cur = db.execute( "INSERT INTO events(ts, editor, kind, label) VALUES(?,?,?,?)",
                          ( t + ii + 1, editor, "commit", "Delete" ) )
        db.execute( "INSERT INTO changes VALUES(?,?,?,?,?,?,?)",
                    ( cur.lastrowid, kiid, "PCB_TRACK", "delete", None, before, None ) )

    db.commit()
    db.close()


def top_level_blocks( text: str, head: str ) -> list:
    """Top-level (head ...) blocks of a board file."""
    blocks, depth, start, i = [], 0, None, 0

    while i < len( text ):
        c = text[i]

        if c == '"':
            j = i + 1
            while text[j] != '"':
                j += 2 if text[j] == '\\' else 1
            i = j + 1
            continue

        if c == '(':
            depth += 1
            if depth == 2:
                start = i
        elif c == ')':
            if depth == 2 and text[start + 1:].startswith( head ):
                blocks.append( text[start:i + 1] )
            depth -= 1

        i += 1

    return blocks


@pytest.fixture
def pcb_project( tmp_path ) -> Path:
    """tmp/proj.kicad_pcb with a journal: snapshot, then two track deletes."""
    board = ( DATA / "pcbnew" / "api_kitchen_sink.kicad_pcb" ).read_text( encoding="utf-8" )
    ( tmp_path / "proj.kicad_pcb" ).write_text( board, encoding="utf-8" )

    deletes = []

    for block in top_level_blocks( board, "segment" )[:2]:
        kiid = re.search( r'\(uuid "([^"]+)"\)', block ).group( 1 )
        deletes.append( ( kiid, block ) )

    write_journal( tmp_path / "proj.kicad_journal", "pcb", { "proj.kicad_pcb": board }, deletes )
    return tmp_path


@pytest.fixture
def sch_project( tmp_path ) -> Path:
    """A schematic journal whose sub-sheets live outside the project: ../shared/..."""
    src = DATA / "eeschema" / "netlists" / "complex_hierarchy_shared"
    proj = tmp_path / "proj"
    proj.mkdir()

    root = ( src / "complex_hierarchy.kicad_sch" ).read_text( encoding="utf-8" )
    root = root.replace( '"ampli_ht/ampli_ht.kicad_sch"', '"../shared/ampli_ht/ampli_ht.kicad_sch"' )

    snapshot = {
        "complex_hierarchy.kicad_sch": root,
        "complex_hierarchy.kicad_pro": ( src / "complex_hierarchy.kicad_pro" ).read_text( encoding="utf-8" ),
        "../shared/ampli_ht/ampli_ht.kicad_sch":
                ( src / "ampli_ht" / "ampli_ht.kicad_sch" ).read_text( encoding="utf-8" ),
        "../shared/ampli_ht/filter.kicad_sch":
                ( src / "ampli_ht" / "filter.kicad_sch" ).read_text( encoding="utf-8" ),
    }

    # The project's real files, which replay must never touch.
    for name in ( "complex_hierarchy.kicad_sch", "complex_hierarchy.kicad_pro" ):
        ( proj / name ).write_text( snapshot[name], encoding="utf-8" )

    write_journal( proj / "complex_hierarchy.kicad_journal", "sch", snapshot )
    return proj


def digest( folder: Path ) -> dict:
    return { p.relative_to( folder ): hashlib.sha1( p.read_bytes() ).hexdigest()
             for p in folder.rglob( "*" ) if p.is_file() }


def died_from_signal( code: int ) -> bool:
    # subprocess reports a signal as a negative code; a shell or PID 1 as 128 + signal.
    return code < 0 or code == 128 + signal.SIGPIPE or code == 128 + signal.SIGSEGV


needs_ffmpeg = pytest.mark.skipif( shutil.which( "ffmpeg" ) is None, reason="ffmpeg not on the PATH" )


@needs_ffmpeg
def test_video_name_is_not_shell_parsed( pcb_project: Path ):
    name = 'v"$(touch PWNED)`touch TICK` a b.mp4'
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "pcb", "replay", "--video", name,
                                              "--size", "320x240", "--no-refill",
                                              pcb_project / "proj.kicad_journal" ], cwd=pcb_project )

    assert code == 0, err
    assert ( pcb_project / name ).is_file()
    assert not ( pcb_project / "PWNED" ).exists()
    assert not ( pcb_project / "TICK" ).exists()


@needs_ffmpeg
@pytest.mark.parametrize( "video", [ "missing_folder/out.mp4", "proto:colon.mp4" ] )
def test_ffmpeg_failure_is_an_error_not_a_crash( pcb_project: Path, video: str ):
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "pcb", "replay", "--video", video,
                                              "--size", "320x240", "--no-refill",
                                              pcb_project / "proj.kicad_journal" ], cwd=pcb_project )

    assert not died_from_signal( code ), f"kicad-cli died with {code}"

    if ":" in video:
        # "proto:" must name a file, not an ffmpeg protocol.
        assert code == 0, err
        assert ( pcb_project / video ).is_file()
    else:
        assert code != 0


@pytest.mark.parametrize( "args", [
    [ "--fps", "0" ],
    [ "--fps", "-3" ],
    [ "--fps", "100000" ],
    [ "--size", "40000x16" ],
    [ "--size", "99999999999x16" ],
    [ "--size", "0x0" ],
    [ "--size", "abc" ],
    [ "--events-per-second", "0" ],
    [ "--events-per-second", "-1" ],
    [ "--events-per-second", "nan" ],
] )
def test_bad_numbers_are_rejected( pcb_project: Path, args: list ):
    video = pcb_project / "never.mp4"
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "pcb", "replay", "--video", video ] + args +
                                            [ pcb_project / "proj.kicad_journal" ] )

    assert not died_from_signal( code ), f"kicad-cli died with {code}"
    assert code != 0
    assert not video.exists()


def test_pcb_output_never_replaces_project_board( pcb_project: Path ):
    before = digest( pcb_project )
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "pcb", "replay", "--no-refill",
                                              "-o", pcb_project / "proj.kicad_pcb",
                                              pcb_project / "proj.kicad_journal" ] )

    assert code != 0
    assert digest( pcb_project ) == before

    # Another name in the same folder is fine.
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "pcb", "replay", "--no-refill",
                                              "-o", pcb_project / "at_end.kicad_pcb",
                                              pcb_project / "proj.kicad_journal" ] )
    assert code == 0, err
    assert ( pcb_project / "at_end.kicad_pcb" ).stat().st_size > 0


def test_sch_output_stays_in_output_folder( sch_project: Path, tmp_path: Path ):
    out_dir = tmp_path / "replayed" / "here"
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "sch", "replay", "-o", out_dir,
                                              sch_project / "complex_hierarchy.kicad_journal" ] )

    assert not died_from_signal( code ), f"kicad-cli died with {code}"
    assert ( out_dir / "complex_hierarchy.kicad_sch" ).is_file()

    # The ../shared sheets are skipped with a warning, never written beside the output.
    assert not ( tmp_path / "replayed" / "shared" ).exists()
    assert not ( tmp_path / "shared" ).exists()

    for path in tmp_path.rglob( "*" ):
        if path.is_file() and path.suffix == ".kicad_sch":
            assert out_dir in path.parents or sch_project in path.parents, f"written outside: {path}"


def test_sch_output_never_replaces_project_folder( sch_project: Path ):
    before = digest( sch_project )
    out, err, code = utils.run_and_capture( [ utils.kicad_cli(), "sch", "replay", "-o", sch_project,
                                              sch_project / "complex_hierarchy.kicad_journal" ] )

    assert not died_from_signal( code ), f"kicad-cli died with {code}"
    assert code != 0
    assert digest( sch_project ) == before


def test_not_a_journal_is_rejected( tmp_path: Path ):
    junk = tmp_path / "junk.kicad_journal"
    junk.write_bytes( b"definitely not sqlite" * 100 )

    for face in ( "pcb", "sch" ):
        out, err, code = utils.run_and_capture( [ utils.kicad_cli(), face, "replay", "--list", junk ] )
        assert not died_from_signal( code ), f"kicad-cli died with {code}"
        assert code != 0
