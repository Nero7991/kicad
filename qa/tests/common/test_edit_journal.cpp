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


BOOST_AUTO_TEST_SUITE_END()
