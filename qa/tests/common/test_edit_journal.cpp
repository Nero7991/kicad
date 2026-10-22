/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <boost/test/unit_test.hpp>

#include <map>

#include <atomic>
#include <chrono>
#include <thread>

#include <sqlite3.h>
#include <wx/ffile.h>
#include <wx/filename.h>

#include <edit_journal.h>
#include <journal_replayer.h>


namespace
{
/// A model of "items" keyed by KIID string, with the state string as the item.
class MAP_APPLIER : public JOURNAL_APPLIER
{
public:
    bool LoadState( const JOURNAL_FILES& aFiles ) override
    {
        m_items.clear();
        ++m_loads;

        for( const auto& [file, content] : aFiles )
            m_items[file] = content;

        return true;
    }

    JOURNAL_FILES SaveState() override { return JOURNAL_FILES( m_items.begin(), m_items.end() ); }

    bool Apply( const std::vector<JOURNAL_ITEM_STATE>& aStates ) override
    {
        for( const JOURNAL_ITEM_STATE& state : aStates )
        {
            if( state.state )
                m_items[state.kiid] = *state.state;
            else
                m_items.erase( state.kiid );
        }

        return true;
    }

    std::map<std::string, std::string> m_items;
    int                                m_loads = 0;
};


EDIT_JOURNAL_CHANGE change( const std::string& aKiid, const std::string& aType, std::optional<std::string> aBefore,
                            std::optional<std::string> aAfter )
{
    return EDIT_JOURNAL_CHANGE{ aKiid, "TEST", aType, "", std::move( aBefore ), std::move( aAfter ) };
}


/// A second connection to the journal, as another program (or KiCad instance) would hold.
struct OTHER_CONNECTION
{
    explicit OTHER_CONNECTION( const wxString& aPath )
    {
        sqlite3_open_v2( aPath.utf8_str(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr );
    }

    ~OTHER_CONNECTION() { sqlite3_close( m_db ); }

    bool Exec( const char* aSql ) { return sqlite3_exec( m_db, aSql, nullptr, nullptr, nullptr ) == SQLITE_OK; }

    int64_t Count( const char* aSql )
    {
        sqlite3_stmt* stmt = nullptr;
        int64_t       value = -1;

        if( sqlite3_prepare_v2( m_db, aSql, -1, &stmt, nullptr ) == SQLITE_OK && sqlite3_step( stmt ) == SQLITE_ROW )
            value = sqlite3_column_int64( stmt, 0 );

        sqlite3_finalize( stmt );
        return value;
    }

    std::string Text( const char* aSql )
    {
        sqlite3_stmt* stmt = nullptr;
        std::string   value;

        if( sqlite3_prepare_v2( m_db, aSql, -1, &stmt, nullptr ) == SQLITE_OK && sqlite3_step( stmt ) == SQLITE_ROW )
        {
            if( const unsigned char* text = sqlite3_column_text( stmt, 0 ) )
                value = (const char*) text;
        }

        sqlite3_finalize( stmt );
        return value;
    }

    sqlite3* m_db = nullptr;
};


std::vector<std::string> kindsOf( const JOURNAL_REPLAYER& aReplayer )
{
    std::vector<std::string> kinds;

    for( const JOURNAL_EVENT& event : aReplayer.GetEvents() )
        kinds.push_back( event.kind );

    return kinds;
}


struct JOURNAL_FIXTURE
{
    JOURNAL_FIXTURE()
    {
        m_path = wxFileName::CreateTempFileName( wxS( "edit_journal" ) );
        wxRemoveFile( m_path );
        m_path += wxS( ".kicad_journal" );
    }

    ~JOURNAL_FIXTURE()
    {
        for( const wxString& suffix : { wxS( "" ), wxS( "-wal" ), wxS( "-shm" ) } )
        {
            if( wxFileExists( m_path + suffix ) )
                wxRemoveFile( m_path + suffix );
        }
    }

    wxString m_path;
};
} // namespace


BOOST_FIXTURE_TEST_SUITE( EditJournal, JOURNAL_FIXTURE )


BOOST_AUTO_TEST_CASE( PathForProject )
{
    wxFileName fn( EDIT_JOURNAL::JournalPathForProject( wxS( "/a/b/demo.kicad_pro" ) ) );
    BOOST_CHECK_EQUAL( fn.GetFullName().ToStdString(), "demo.kicad_journal" );
}


BOOST_AUTO_TEST_CASE( CoalesceMergesSameItem )
{
    std::vector<EDIT_JOURNAL_CHANGE> in = {
        change( "a", "add", std::nullopt, std::string( "a1" ) ),
        change( "b", "modify", std::string( "b0" ), std::string( "b1" ) ),
        change( "a", "modify", std::string( "a1" ), std::string( "a2" ) ),
        change( "b", "modify", std::string( "b1" ), std::string( "b2" ) ),
        change( "c", "add", std::nullopt, std::string( "c1" ) ),
        change( "c", "delete", std::string( "c1" ), std::nullopt ),
        change( "d", "modify", std::string( "d0" ), std::string( "d1" ) ),
        change( "d", "delete", std::string( "d1" ), std::nullopt ),
    };

    std::vector<EDIT_JOURNAL_CHANGE> out = EDIT_JOURNAL::Coalesce( in );

    BOOST_REQUIRE_EQUAL( out.size(), 3 );

    BOOST_CHECK_EQUAL( out[0].kiid, "a" );
    BOOST_CHECK_EQUAL( out[0].change, "add" );
    BOOST_CHECK_EQUAL( *out[0].after, "a2" );

    BOOST_CHECK_EQUAL( out[1].kiid, "b" );
    BOOST_CHECK_EQUAL( *out[1].before, "b0" );
    BOOST_CHECK_EQUAL( *out[1].after, "b2" );

    BOOST_CHECK_EQUAL( out[2].kiid, "d" );
    BOOST_CHECK_EQUAL( out[2].change, "delete" );
    BOOST_CHECK_EQUAL( *out[2].before, "d0" );
    BOOST_CHECK( !out[2].after );
}


BOOST_AUTO_TEST_CASE( WritesEventsInOrder )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );

        journal.LogSnapshot( wxS( "Open" ), { { "x", "x0" } } );
        EDIT_JOURNAL::SEQ c1 = journal.LogCommit(
                wxS( "Move" ), { change( "x", "modify", std::string( "x0" ), std::string( "x1" ) ) } );
        journal.LogUndo( wxS( "Move" ), c1 );
        journal.LogRedo( wxS( "Move" ), c1 );
        journal.Flush();

        BOOST_CHECK_EQUAL( journal.PendingCount(), 0 );
        BOOST_CHECK( journal.EventIdForSeq( c1 ) > 0 );
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( replayer.Open( m_path ) );

    const std::vector<JOURNAL_EVENT>& events = replayer.GetEvents();
    BOOST_REQUIRE_EQUAL( events.size(), 4 );
    BOOST_CHECK_EQUAL( events[0].kind, "snapshot" );
    BOOST_CHECK_EQUAL( events[1].kind, "commit" );
    BOOST_CHECK_EQUAL( events[1].label, "Move" );
    BOOST_CHECK_EQUAL( events[2].kind, "undo" );
    BOOST_CHECK_EQUAL( events[2].ref, events[1].id );
    BOOST_CHECK_EQUAL( events[3].kind, "redo" );
    BOOST_CHECK_EQUAL( events[3].ref, events[1].id );

    // The schematic editor sees none of the board events.
    JOURNAL_REPLAYER schReplayer( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( schReplayer.Open( m_path ) );
    BOOST_CHECK( schReplayer.GetEvents().empty() );
}


BOOST_AUTO_TEST_CASE( ReplayResolvesUndoRedo )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
        BOOST_REQUIRE( journal.Open( m_path ) );

        journal.LogSnapshot( wxS( "Open" ), { { "a", "a0" } } );
        EDIT_JOURNAL::SEQ add =
                journal.LogCommit( wxS( "Add" ), { change( "b", "add", std::nullopt, std::string( "b0" ) ) } );
        EDIT_JOURNAL::SEQ mod =
                journal.LogCommit( wxS( "Edit" ), { change( "a", "modify", std::string( "a0" ), std::string( "a1" ) ),
                                                    change( "b", "delete", std::string( "b0" ), std::nullopt ) } );
        journal.LogUndo( wxS( "Edit" ), mod );
        journal.LogUndo( wxS( "Add" ), add );
        journal.LogRedo( wxS( "Add" ), add );
        journal.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::SCH );
    MAP_APPLIER      applier;

    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );

    using ITEMS = std::map<std::string, std::string>;

    std::vector<ITEMS> expected = {
        { { "a", "a0" } },                // snapshot
        { { "a", "a0" }, { "b", "b0" } }, // add b
        { { "a", "a1" } },                // edit a, delete b
        { { "a", "a0" }, { "b", "b0" } }, // undo edit
        { { "a", "a0" } },                // undo add
        { { "a", "a0" }, { "b", "b0" } }, // redo add
    };

    BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), expected.size() );

    for( int ii = 0; ii < (int) expected.size(); ++ii )
    {
        BOOST_REQUIRE( replayer.SeekTo( ii ) );
        BOOST_CHECK_MESSAGE( applier.m_items == expected[ii], "forward to event " << ii );
    }

    for( int ii = (int) expected.size() - 1; ii >= 0; --ii )
    {
        BOOST_REQUIRE( replayer.SeekTo( ii ) );
        BOOST_CHECK_MESSAGE( applier.m_items == expected[ii], "backward to event " << ii );
    }
}


BOOST_AUTO_TEST_CASE( KeyframesBoundBackwardSeeks )
{
    const int commits = 3 * JOURNAL_REPLAYER::KEYFRAME_INTERVAL;

    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );

        journal.LogSnapshot( wxS( "Open" ), { { "n", "0" } } );

        for( int ii = 1; ii <= commits; ++ii )
        {
            journal.LogCommit( wxS( "Step" ),
                               { change( "n", "modify", std::to_string( ii - 1 ), std::to_string( ii ) ) } );
        }

        journal.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    MAP_APPLIER      applier;

    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );

    BOOST_REQUIRE( replayer.SeekTo( commits ) );
    BOOST_CHECK_EQUAL( applier.m_items["n"], std::to_string( commits ) );

    // Going back restores the nearest keyframe instead of the opening snapshot.
    int loadsBefore = applier.m_loads;
    BOOST_REQUIRE( replayer.SeekTo( commits - 10 ) );
    BOOST_CHECK_EQUAL( applier.m_items["n"], std::to_string( commits - 10 ) );
    BOOST_CHECK_EQUAL( applier.m_loads, loadsBefore + 1 );

    BOOST_REQUIRE( replayer.SeekTo( 5 ) );
    BOOST_CHECK_EQUAL( applier.m_items["n"], "5" );
}


// Reopening an unchanged design does not store another copy; a changed one does.
BOOST_AUTO_TEST_CASE( IdenticalSnapshotsAreSkipped )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "b", "v1" } } );
        journal.LogSnapshot( wxS( "Open" ), { { "b", "v1" } } );
        journal.LogSnapshot( wxS( "Save" ), { { "b", "v2" } } );
        journal.LogCommit( wxS( "Edit" ), { change( "x", "add", std::nullopt, std::string( "x" ) ) } );
        journal.LogSnapshot( wxS( "Save" ), { { "b", "v2" } } );
        journal.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( replayer.Open( m_path ) );

    std::vector<std::string> kinds;

    for( const JOURNAL_EVENT& event : replayer.GetEvents() )
        kinds.push_back( event.kind );

    std::vector<std::string> expected = { "snapshot", "snapshot", "commit", "snapshot" };
    BOOST_CHECK_EQUAL_COLLECTIONS( kinds.begin(), kinds.end(), expected.begin(), expected.end() );
}


BOOST_AUTO_TEST_CASE( ClosedJournalIgnoresWrites )
{
    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );

    BOOST_CHECK_EQUAL( journal.LogCommit( wxS( "x" ), {} ), 0 );
    journal.Flush();
    BOOST_CHECK_EQUAL( journal.PendingCount(), 0 );
}


// ---------------------------------------------------------------------------------------------
// Adversarial cases
// ---------------------------------------------------------------------------------------------


// A tag left on an undo command by an earlier journal instance (recording switched off and on,
// a failed open) must never name an event of a later instance.
BOOST_AUTO_TEST_CASE( TagsFromAnEarlierJournalDoNotResolve )
{
    EDIT_JOURNAL::SEQ oldTag = 0;

    {
        EDIT_JOURNAL first( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( first.Open( m_path ) );
        first.LogSnapshot( wxS( "Open" ), { { "x", "x0" } } );
        first.LogCommit( wxS( "A" ), { change( "x", "modify", std::string( "x0" ), std::string( "x1" ) ) } );
        oldTag = first.LogCommit( wxS( "B" ), { change( "x", "modify", std::string( "x1" ), std::string( "x2" ) ) } );
        first.Flush();
    }

    EDIT_JOURNAL second( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( second.Open( m_path ) );

    EDIT_JOURNAL::SEQ newTag = 0;

    for( int ii = 0; ii < 3; ++ii )
    {
        newTag = second.LogCommit( wxS( "C" ),
                                   { change( "y", "modify", std::to_string( ii ), std::to_string( ii + 1 ) ) } );
    }

    BOOST_CHECK( newTag != oldTag );

    // The old tag is reported as unresolvable and logs nothing.
    BOOST_CHECK( !second.LogUndoRedo( wxS( "B" ), { oldTag }, false ) );
    BOOST_CHECK( second.LogUndoRedo( wxS( "C" ), { newTag }, false ) );
    second.Flush();

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( replayer.Open( m_path ) );

    const std::vector<JOURNAL_EVENT>& events = replayer.GetEvents();
    BOOST_REQUIRE_EQUAL( events.size(), 7 );
    BOOST_CHECK_EQUAL( events.back().kind, "undo" );
    BOOST_CHECK_EQUAL( events.back().ref, events[5].id ); // the last "C"
}


BOOST_AUTO_TEST_CASE( UndoOfUntrackedCommands )
{
    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );

    // No tags: made before the journal opened, or outside the commit system.
    BOOST_CHECK( !journal.LogUndoRedo( wxS( "x" ), {}, false ) );

    // A commit with nothing to journal (e.g. a zone refill) is tracked, and logs nothing.
    BOOST_CHECK( journal.LogUndoRedo( wxS( "Fill" ), { EDIT_JOURNAL::NOTHING_JOURNALED }, false ) );

    // Tags of a journal open on another file (before Save As) are not resolvable.
    EDIT_JOURNAL::SEQ before =
            journal.LogCommit( wxS( "A" ), { change( "a", "add", std::nullopt, std::string( "a" ) ) } );
    wxString other = m_path + wxS( ".other.kicad_journal" );
    BOOST_REQUIRE( journal.Open( other ) );
    BOOST_CHECK( !journal.LogUndoRedo( wxS( "A" ), { before }, false ) );
    journal.Close();

    for( const wxString& suffix : { wxS( "" ), wxS( "-wal" ), wxS( "-shm" ) } )
    {
        if( wxFileExists( other + suffix ) )
            wxRemoveFile( other + suffix );
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( replayer.Open( m_path ) );
    std::vector<std::string> expected = { "commit" };
    std::vector<std::string> kinds = kindsOf( replayer );
    BOOST_CHECK_EQUAL_COLLECTIONS( kinds.begin(), kinds.end(), expected.begin(), expected.end() );
}


// An undo command holding several appended commits is undone newest first and redone oldest
// first.
BOOST_AUTO_TEST_CASE( MultiCommitCommandOrder )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "x", "0" } } );
        EDIT_JOURNAL::SEQ a =
                journal.LogCommit( wxS( "A" ), { change( "x", "modify", std::string( "0" ), std::string( "1" ) ) } );
        EDIT_JOURNAL::SEQ b =
                journal.LogCommit( wxS( "B" ), { change( "x", "modify", std::string( "1" ), std::string( "2" ) ) } );
        BOOST_CHECK( journal.LogUndoRedo( wxS( "AB" ), { a, b }, false ) );
        BOOST_CHECK( journal.LogUndoRedo( wxS( "AB" ), { a, b }, true ) );
        journal.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    MAP_APPLIER      applier;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );

    const std::vector<JOURNAL_EVENT>& events = replayer.GetEvents();
    BOOST_REQUIRE_EQUAL( events.size(), 7 );
    BOOST_CHECK_EQUAL( events[3].ref, events[2].id ); // undo B first
    BOOST_CHECK_EQUAL( events[4].ref, events[1].id );
    BOOST_CHECK_EQUAL( events[5].ref, events[1].id ); // redo A first
    BOOST_CHECK_EQUAL( events[6].ref, events[2].id );

    std::vector<std::string> expected = { "0", "1", "2", "1", "0", "1", "2" };

    for( int ii = 0; ii < (int) expected.size(); ++ii )
    {
        BOOST_REQUIRE( replayer.SeekTo( ii ) );
        BOOST_CHECK_EQUAL( applier.m_items["x"], expected[ii] );
    }
}


// A lock held by another program makes writes fail.  The failure must be visible, recording
// must continue once the lock is released, and closing must not wait on every queued record.
BOOST_AUTO_TEST_CASE( LockedJournalFailsVisibly )
{
    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
    journal.SetBusyTimeout( 50 );
    BOOST_REQUIRE( journal.Open( m_path ) );

    OTHER_CONNECTION other( m_path );
    BOOST_REQUIRE( other.Exec( "BEGIN EXCLUSIVE" ) );

    journal.LogCommit( wxS( "Lost" ), { change( "a", "add", std::nullopt, std::string( "a" ) ) } );
    BOOST_CHECK( journal.Flush( 5000 ) );
    BOOST_CHECK_EQUAL( journal.FailureCount(), 1 );
    BOOST_CHECK( !journal.LastError().IsEmpty() );

    BOOST_REQUIRE( other.Exec( "COMMIT" ) );

    journal.LogCommit( wxS( "Kept" ), { change( "b", "add", std::nullopt, std::string( "b" ) ) } );
    BOOST_CHECK( journal.Flush( 5000 ) );
    BOOST_CHECK_EQUAL( journal.FailureCount(), 1 );

    // Lock again and queue many records: Close() gives up after the first failure.
    BOOST_REQUIRE( other.Exec( "BEGIN EXCLUSIVE" ) );

    for( int ii = 0; ii < 50; ++ii )
        journal.LogCommit( wxS( "Queued" ), { change( "c", "add", std::nullopt, std::string( "c" ) ) } );

    auto start = std::chrono::steady_clock::now();
    journal.Close();
    double seconds = std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count();

    BOOST_CHECK_MESSAGE( seconds < 2.0, "Close() took " << seconds << " s" );
    BOOST_CHECK_EQUAL( journal.FailureCount(), 51 );

    BOOST_REQUIRE( other.Exec( "COMMIT" ) );
    BOOST_CHECK_EQUAL( other.Count( "SELECT count(*) FROM events" ), 1 );
    BOOST_CHECK_EQUAL( other.Text( "PRAGMA integrity_check" ), "ok" );
}


BOOST_AUTO_TEST_CASE( ForeignAndNewerFilesAreRefused )
{
    // Not a database at all.
    {
        wxFFile junk( m_path, wxS( "wb" ) );
        junk.Write( wxS( "this is not a journal, just some bytes that look nothing like SQLite" ) );
    }

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_CHECK( !journal.Open( m_path ) );
    BOOST_CHECK( !journal.IsOpen() );
    BOOST_CHECK_EQUAL( journal.LogCommit( wxS( "x" ), {} ), 0 );

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    wxString         error;
    BOOST_CHECK( !replayer.Open( m_path, &error ) );
    BOOST_CHECK( !error.IsEmpty() );

    wxRemoveFile( m_path );

    // A journal written by a newer schema is never appended to.
    {
        EDIT_JOURNAL current( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( current.Open( m_path ) );
    }

    {
        OTHER_CONNECTION other( m_path );
        BOOST_REQUIRE( other.Exec( "UPDATE meta SET value = '999' WHERE key = 'schema_version'" ) );
    }

    BOOST_CHECK( !journal.Open( m_path ) );

    // A database with an unrelated layout.
    wxRemoveFile( m_path );

    {
        OTHER_CONNECTION other( m_path );
        BOOST_REQUIRE( other.Exec( "CREATE TABLE events(id INTEGER PRIMARY KEY, what TEXT)" ) );
    }

    BOOST_CHECK( !journal.Open( m_path ) );
    BOOST_CHECK( !replayer.Open( m_path, &error ) );
}


// A snapshot with no files is not an anchor: seeking must start from the real one before it.
BOOST_AUTO_TEST_CASE( EmptySnapshotIsNotAnAnchor )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "a", "a0" } } );
        journal.LogCommit( wxS( "C1" ), { change( "b", "add", std::nullopt, std::string( "b1" ) ) } );
        journal.LogSnapshot( wxS( "Empty" ), {} );
        journal.LogCommit( wxS( "C3" ), { change( "c", "add", std::nullopt, std::string( "c3" ) ) } );
        journal.Flush();
    }

    using ITEMS = std::map<std::string, std::string>;
    ITEMS expected = { { "a", "a0" }, { "b", "b1" }, { "c", "c3" } };

    // Cold start straight to the end.
    {
        JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
        MAP_APPLIER      applier;
        BOOST_REQUIRE( replayer.Open( m_path ) );
        replayer.SetApplier( &applier );
        BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), 4 );
        BOOST_CHECK( replayer.SeekTo( 3 ) );
        BOOST_CHECK( applier.m_items == expected );

        // Backward past the empty snapshot and forward again.
        BOOST_CHECK( replayer.SeekTo( 1 ) );
        BOOST_CHECK( replayer.SeekTo( 3 ) );
        BOOST_CHECK( applier.m_items == expected );
    }
}


// Snapshots that replace the whole state between commits; every index, both directions, and
// jumps across anchors must agree.
BOOST_AUTO_TEST_CASE( InterleavedSnapshotsSeekConsistently )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "n", "0" } } );
        journal.LogCommit( wxS( "1" ), { change( "n", "modify", std::string( "0" ), std::string( "1" ) ) } );
        journal.LogCommit( wxS( "2" ), { change( "n", "modify", std::string( "1" ), std::string( "2" ) ) } );
        journal.LogSnapshot( wxS( "Resync" ), { { "n", "10" }, { "m", "x" } } );
        journal.LogCommit( wxS( "4" ), { change( "m", "delete", std::string( "x" ), std::nullopt ) } );
        journal.LogUndo( wxS( "?" ), 0 ); // names no commit: must be harmless
        journal.Flush();
    }

    using ITEMS = std::map<std::string, std::string>;
    std::vector<ITEMS> expected = {
        { { "n", "0" } },  { { "n", "1" } },  { { "n", "2" } }, { { "n", "10" }, { "m", "x" } },
        { { "n", "10" } }, { { "n", "10" } },
    };

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::SCH );
    MAP_APPLIER      applier;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );
    BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), expected.size() );

    std::vector<int> order = { 5, 1, 4, 0, 3, 2, 5, 0, 5, 2, 1, 3 };

    for( int target : order )
    {
        replayer.SeekTo( target );
        BOOST_CHECK_MESSAGE( applier.m_items == expected[target], "jump to " << target );
    }
}


BOOST_AUTO_TEST_CASE( SeekBounds )
{
    JOURNAL_REPLAYER empty( EDIT_JOURNAL::EDITOR::PCB );
    MAP_APPLIER      applier;

    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
    }

    BOOST_REQUIRE( empty.Open( m_path ) );
    empty.SetApplier( &applier );
    BOOST_CHECK( !empty.SeekTo( 0 ) );
    BOOST_CHECK( empty.StatesForEvent( 0 ).empty() );
    BOOST_CHECK( empty.SnapshotFiles( 0 ).empty() );

    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "n", "0" } } );
        journal.LogCommit( wxS( "1" ), { change( "n", "modify", std::string( "0" ), std::string( "1" ) ) } );
        journal.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );

    BOOST_CHECK( replayer.SeekTo( 1000 ) );
    BOOST_CHECK_EQUAL( replayer.GetPosition(), 1 );
    BOOST_CHECK_EQUAL( applier.m_items["n"], "1" );

    BOOST_CHECK( replayer.SeekTo( -5 ) );
    BOOST_CHECK_EQUAL( replayer.GetPosition(), 0 );
    BOOST_CHECK_EQUAL( applier.m_items["n"], "0" );

    BOOST_CHECK( replayer.StatesForEvent( -1 ).empty() );
    BOOST_CHECK( replayer.StatesForEvent( 99 ).empty() );
    BOOST_CHECK( replayer.SnapshotFiles( -1 ).empty() );
}


BOOST_AUTO_TEST_CASE( CoalesceEdgeSequences )
{
    using CHANGES = std::vector<EDIT_JOURNAL_CHANGE>;

    // Removed and re-added in one commit: a modify from the first state to the last.
    CHANGES out = EDIT_JOURNAL::Coalesce( { change( "a", "delete", std::string( "a0" ), std::nullopt ),
                                            change( "a", "add", std::nullopt, std::string( "a1" ) ) } );
    BOOST_REQUIRE_EQUAL( out.size(), 1 );
    BOOST_CHECK_EQUAL( out[0].change, "modify" );
    BOOST_CHECK_EQUAL( *out[0].before, "a0" );
    BOOST_CHECK_EQUAL( *out[0].after, "a1" );

    out = EDIT_JOURNAL::Coalesce( { change( "a", "modify", std::string( "a0" ), std::string( "a1" ) ),
                                    change( "a", "delete", std::string( "a1" ), std::nullopt ),
                                    change( "a", "add", std::nullopt, std::string( "a2" ) ) } );
    BOOST_REQUIRE_EQUAL( out.size(), 1 );
    BOOST_CHECK_EQUAL( out[0].change, "modify" );
    BOOST_CHECK_EQUAL( *out[0].before, "a0" );
    BOOST_CHECK_EQUAL( *out[0].after, "a2" );

    out = EDIT_JOURNAL::Coalesce( { change( "a", "add", std::nullopt, std::string( "a1" ) ),
                                    change( "a", "delete", std::string( "a1" ), std::nullopt ),
                                    change( "a", "add", std::nullopt, std::string( "a2" ) ) } );
    BOOST_REQUIRE_EQUAL( out.size(), 1 );
    BOOST_CHECK_EQUAL( out[0].change, "add" );
    BOOST_CHECK( !out[0].before );
    BOOST_CHECK_EQUAL( *out[0].after, "a2" );

    // Same KIID on different sheets are different items.
    EDIT_JOURNAL_CHANGE onA = change( "s", "modify", std::string( "0" ), std::string( "1" ) );
    EDIT_JOURNAL_CHANGE onB = onA;
    onA.sheet = "a.kicad_sch";
    onB.sheet = "b.kicad_sch";
    BOOST_CHECK_EQUAL( EDIT_JOURNAL::Coalesce( { onA, onB } ).size(), 2 );
}


// The board and schematic editors write the same journal from their own connections and
// threads.  Nothing may be lost and every undo must name its own editor's commit.
BOOST_AUTO_TEST_CASE( TwoEditorsShareOneFile )
{
    const int perEditor = 150;

    EDIT_JOURNAL pcb( EDIT_JOURNAL::EDITOR::PCB );
    EDIT_JOURNAL sch( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( pcb.Open( m_path ) );
    BOOST_REQUIRE( sch.Open( m_path ) );

    auto drive = [&]( EDIT_JOURNAL& aJournal, const char* aKey )
    {
        for( int ii = 0; ii < perEditor; ++ii )
        {
            EDIT_JOURNAL::SEQ seq = aJournal.LogCommit(
                    wxS( "Edit" ), { change( aKey, "modify", std::to_string( ii ), std::to_string( ii + 1 ) ) } );

            if( ii % 3 == 0 )
            {
                aJournal.LogUndoRedo( wxS( "Edit" ), { seq }, false );
                aJournal.LogUndoRedo( wxS( "Edit" ), { seq }, true );
            }
        }
    };

    std::thread a( drive, std::ref( pcb ), "p" );
    std::thread b( drive, std::ref( sch ), "s" );
    a.join();
    b.join();

    BOOST_CHECK( pcb.Flush( 30000 ) );
    BOOST_CHECK( sch.Flush( 30000 ) );
    BOOST_CHECK_EQUAL( pcb.FailureCount(), 0 );
    BOOST_CHECK_EQUAL( sch.FailureCount(), 0 );
    pcb.Close();
    sch.Close();

    OTHER_CONNECTION check( m_path );
    BOOST_CHECK_EQUAL( check.Text( "PRAGMA integrity_check" ), "ok" );

    for( EDIT_JOURNAL::EDITOR editor : { EDIT_JOURNAL::EDITOR::PCB, EDIT_JOURNAL::EDITOR::SCH } )
    {
        JOURNAL_REPLAYER replayer( editor );
        BOOST_REQUIRE( replayer.Open( m_path ) );

        const std::vector<JOURNAL_EVENT>& events = replayer.GetEvents();
        BOOST_CHECK_EQUAL( events.size(), perEditor + 2 * ( ( perEditor + 2 ) / 3 ) );

        for( const JOURNAL_EVENT& event : events )
        {
            if( event.kind == "undo" || event.kind == "redo" )
            {
                int index = replayer.IndexOfEventId( event.ref );
                BOOST_REQUIRE( index >= 0 );
                BOOST_CHECK_EQUAL( events[index].kind, "commit" );
            }
        }
    }
}


// Opening the journal for replay while the editor keeps writing to it.
BOOST_AUTO_TEST_CASE( ReaderDuringWrites )
{
    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), { { "n", "0" } } );
    journal.Flush();

    std::atomic<bool> done{ false };
    std::thread       writer(
            [&]()
            {
                for( int ii = 0; ii < 300; ++ii )
                {
                    journal.LogCommit( wxS( "Step" ),
                                             { change( "n", "modify", std::to_string( ii ), std::to_string( ii + 1 ) ) } );
                }

                done = true;
            } );

    size_t last = 0;
    int    opens = 0;

    while( !done || opens < 5 )
    {
        JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
        wxString         error;
        BOOST_REQUIRE_MESSAGE( replayer.Open( m_path, &error ), error.ToStdString() );
        BOOST_CHECK_GE( replayer.GetEvents().size(), last );
        last = replayer.GetEvents().size();
        ++opens;
    }

    writer.join();
    journal.Flush();

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    MAP_APPLIER      applier;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );
    BOOST_CHECK( replayer.SeekTo( 300 ) );
    BOOST_CHECK_EQUAL( applier.m_items["n"], "300" );
}


// Keyframes hold full design copies; their total size must stay under the budget while seeks
// stay correct.
BOOST_AUTO_TEST_CASE( KeyframeMemoryIsBounded )
{
    const int   commits = 10 * JOURNAL_REPLAYER::KEYFRAME_INTERVAL;
    std::string padding( 4000, 'x' );

    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "n", "0" }, { "pad", padding } } );

        for( int ii = 1; ii <= commits; ++ii )
        {
            journal.LogCommit( wxS( "Step" ),
                               { change( "n", "modify", std::to_string( ii - 1 ), std::to_string( ii ) ) } );
        }

        journal.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    MAP_APPLIER      applier;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );
    replayer.SetKeyframeBudget( 3 * ( padding.size() + 64 ) );

    BOOST_REQUIRE( replayer.SeekTo( commits ) );
    BOOST_CHECK_LE( replayer.KeyframeCount(), 3 );

    for( int target : { commits - 1, 7, commits / 2, 3 * JOURNAL_REPLAYER::KEYFRAME_INTERVAL + 1, commits } )
    {
        BOOST_REQUIRE( replayer.SeekTo( target ) );
        BOOST_CHECK_EQUAL( applier.m_items["n"], std::to_string( target ) );
        BOOST_CHECK_LE( replayer.KeyframeCount(), 3 );
    }
}


// Snapshot dedupe compares with the last event of the same editor only.
BOOST_AUTO_TEST_CASE( SnapshotDedupeIsPerEditor )
{
    {
        EDIT_JOURNAL pcb( EDIT_JOURNAL::EDITOR::PCB );
        EDIT_JOURNAL sch( EDIT_JOURNAL::EDITOR::SCH );
        BOOST_REQUIRE( pcb.Open( m_path ) );
        BOOST_REQUIRE( sch.Open( m_path ) );

        pcb.LogSnapshot( wxS( "Open" ), { { "b", "v1" } } );
        pcb.Flush();
        sch.LogCommit( wxS( "Wire" ), { change( "w", "add", std::nullopt, std::string( "w" ) ) } );
        sch.Flush();
        pcb.LogSnapshot( wxS( "Save" ), { { "b", "v1" } } ); // skipped
        pcb.LogCommit( wxS( "Move" ), { change( "f", "modify", std::string( "0" ), std::string( "1" ) ) } );
        pcb.LogSnapshot( wxS( "Save" ), { { "b", "v1" } } ); // kept: a commit came between
        pcb.Flush();
    }

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( replayer.Open( m_path ) );
    std::vector<std::string> expected = { "snapshot", "commit", "snapshot" };
    std::vector<std::string> kinds = kindsOf( replayer );
    BOOST_CHECK_EQUAL_COLLECTIONS( kinds.begin(), kinds.end(), expected.begin(), expected.end() );
}


BOOST_AUTO_TEST_CASE( OutputPathsStayInside )
{
    wxString dir = wxFileName::GetTempDir() + wxFileName::GetPathSeparator() + wxS( "replay_out" );
    wxString path;

    BOOST_CHECK( JournalOutputPath( dir, "top.kicad_sch", &path ) );
    BOOST_CHECK( path.StartsWith( dir ) );
    BOOST_CHECK( JournalOutputPath( dir, "sub/a.kicad_sch", &path ) );

    for( const char* key : { "../shared/psu.kicad_sch", "sub/../../x.kicad_sch", "/etc/passwd",
                             "C:/Windows/x.kicad_sch", "", "..", "sub/../.." } )
    {
        BOOST_CHECK_MESSAGE( !JournalOutputPath( dir, key, &path ), "accepted " << key );
    }

    // A sibling folder sharing the prefix is not inside.
    BOOST_CHECK( !JournalOutputPath( dir, "../replay_out2/x.kicad_sch", &path ) );

    BOOST_CHECK( JournalSamePath( dir, dir + wxFileName::GetPathSeparator() ) );
    BOOST_CHECK( JournalSamePath( dir + wxS( "/sub/.." ), dir ) );
    BOOST_CHECK( !JournalSamePath( dir, dir + wxS( "2" ) ) );
}


BOOST_AUTO_TEST_CASE( AtomicWriteKeepsOldFileOnFailure )
{
    wxString target = m_path + wxS( ".kicad_pcb" );

    BOOST_REQUIRE( JournalWriteFile( target, "first" ) );
    BOOST_REQUIRE( JournalWriteFile( target, "second" ) );

    wxFFile  file( target, wxS( "rb" ) );
    wxString content;
    file.ReadAll( &content );
    file.Close();
    BOOST_CHECK_EQUAL( content.ToStdString(), "second" );

    // Writing into a folder that does not exist fails and leaves nothing behind.
    wxString missing = m_path + wxS( "_missing" ) + wxFileName::GetPathSeparator() + wxS( "x.kicad_pcb" );
    BOOST_CHECK( !JournalWriteFile( missing, "x" ) );
    BOOST_CHECK( !wxFileExists( missing ) );

    wxRemoveFile( target );
}


// Closing checkpoints the write-ahead log into the journal file, so the .kicad_journal file
// alone holds everything once the editor has closed it.
BOOST_AUTO_TEST_CASE( CloseLeavesSelfContainedFile )
{
    {
        EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( journal.Open( m_path ) );
        journal.LogSnapshot( wxS( "Open" ), { { "b", std::string( 100000, 'b' ) } } );

        for( int ii = 0; ii < 50; ++ii )
            journal.LogCommit( wxS( "Edit" ),
                               { change( "x", "modify", std::to_string( ii ), std::to_string( ii + 1 ) ) } );

        // A replay window reading the journal while it is open.
        JOURNAL_REPLAYER reader( EDIT_JOURNAL::EDITOR::PCB );
        journal.Flush();
        BOOST_REQUIRE( reader.Open( m_path ) );
        reader.Close();
    }

    wxString wal = m_path + wxS( "-wal" );
    BOOST_CHECK( !wxFileExists( wal ) || wxFileName::GetSize( wal ) == 0 );

    // Copy only the main file elsewhere: every event is there.
    wxString copy = m_path + wxS( ".copy.kicad_journal" );
    BOOST_REQUIRE( wxCopyFile( m_path, copy ) );

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( replayer.Open( copy ) );
    BOOST_CHECK_EQUAL( replayer.GetEvents().size(), 51 );
    replayer.Close();

    for( const wxString& suffix : { wxS( "" ), wxS( "-wal" ), wxS( "-shm" ) } )
    {
        if( wxFileExists( copy + suffix ) )
            wxRemoveFile( copy + suffix );
    }
}


BOOST_AUTO_TEST_SUITE_END()
