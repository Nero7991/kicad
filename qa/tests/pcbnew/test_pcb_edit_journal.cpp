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

#include <wx/filename.h>

#include <pcbnew_utils/board_file_utils.h>
#include <pcbnew_utils/board_test_utils.h>
#include <settings/settings_manager.h>

#include <algorithm>
#include <core/profile.h>

#include <board.h>
#include <footprint.h>
#include <journal_replayer.h>
#include <pcb_edit_journal.h>
#include <pcb_journal_applier.h>
#include <pcb_group.h>
#include <pcb_track.h>
#include <undo_redo_container.h>
#include <zone.h>


namespace
{
/**
 * A loaded footprint's embedded files are consolidated into the board, while a footprint parsed
 * on its own keeps the data-less file references.  That metadata does not affect replay.
 */
std::string withoutEmbeddedFiles( std::string aText )
{
    const std::string tag = "(embedded_files";
    size_t            pos;

    while( ( pos = aText.find( tag ) ) != std::string::npos )
    {
        int    depth = 0;
        size_t end = pos;

        for( ; end < aText.size(); ++end )
        {
            if( aText[end] == '(' )
                depth++;
            else if( aText[end] == ')' && --depth == 0 )
                break;
        }

        aText.erase( pos, end - pos + 1 );
    }

    return aText;
}


struct PCB_JOURNAL_FIXTURE
{
    PCB_JOURNAL_FIXTURE()
    {
        m_path = wxFileName::CreateTempFileName( wxS( "pcb_journal" ) );
        wxRemoveFile( m_path );
        m_path += wxS( ".kicad_journal" );
    }

    ~PCB_JOURNAL_FIXTURE()
    {
        for( const wxString& suffix : { wxS( "" ), wxS( "-wal" ), wxS( "-shm" ) } )
        {
            if( wxFileExists( m_path + suffix ) )
                wxRemoveFile( m_path + suffix );
        }
    }

    std::vector<BOARD_ITEM*> journaledItems( BOARD* aBoard )
    {
        std::vector<BOARD_ITEM*> items;

        for( BOARD_ITEM* item : aBoard->GetItemSet() )
        {
            if( !PCB_EDIT_JOURNAL::FormatItem( item ).empty() )
                items.push_back( item );
        }

        return items;
    }

    /// Every journaled item of aExpected must exist in aActual with identical formatting.
    void checkSameItems( BOARD* aExpected, BOARD* aActual )
    {
        std::vector<BOARD_ITEM*> expected = journaledItems( aExpected );
        std::vector<BOARD_ITEM*> actual = journaledItems( aActual );

        BOOST_CHECK_EQUAL( expected.size(), actual.size() );

        for( BOARD_ITEM* item : expected )
        {
            BOARD_ITEM* other = aActual->ResolveItem( item->m_Uuid, true );

            BOOST_REQUIRE_MESSAGE( other, "missing " << item->GetClass() << " " << item->m_Uuid.AsStdString() );
            BOOST_CHECK_EQUAL( withoutEmbeddedFiles( PCB_EDIT_JOURNAL::FormatItem( other ) ),
                               withoutEmbeddedFiles( PCB_EDIT_JOURNAL::FormatItem( item ) ) );
        }
    }

    SETTINGS_MANAGER       m_settingsManager;
    std::unique_ptr<BOARD> m_board;
    wxString               m_path;
};
} // namespace


BOOST_FIXTURE_TEST_SUITE( PcbEditJournal, PCB_JOURNAL_FIXTURE )


// Every after-state the journal writes must parse back to the same item.
BOOST_AUTO_TEST_CASE( FormattedItemsParseBack )
{
    KI_TEST::LoadBoard( m_settingsManager, "api_kitchen_sink", m_board );

    std::vector<BOARD_ITEM*> items = journaledItems( m_board.get() );
    BOOST_REQUIRE( !items.empty() );

    std::set<KICAD_T> types;

    for( BOARD_ITEM* item : items )
    {
        std::string state = PCB_EDIT_JOURNAL::FormatItem( item );

        std::unique_ptr<BOARD> scratch = PCB_JOURNAL_APPLIER::ParseItems( { &state } );
        BOOST_REQUIRE_MESSAGE( scratch, "parse failed for " << item->GetClass() );

        BOARD_ITEM* parsed = scratch->ResolveItem( item->m_Uuid, true );
        BOOST_REQUIRE_MESSAGE( parsed, "KIID not kept for " << item->GetClass() );
        BOOST_CHECK_EQUAL( parsed->Type(), item->Type() );
        BOOST_CHECK_EQUAL( withoutEmbeddedFiles( PCB_EDIT_JOURNAL::FormatItem( parsed ) ),
                           withoutEmbeddedFiles( state ) );

        types.insert( item->Type() );
    }

    BOOST_TEST_MESSAGE( "round-tripped " << items.size() << " items of " << types.size() << " types" );
}


BOOST_AUTO_TEST_CASE( ZoneFillsAreStripped )
{
    KI_TEST::LoadBoard( m_settingsManager, "api_kitchen_sink", m_board );

    bool sawFilled = false;

    for( ZONE* zone : m_board->Zones() )
    {
        if( zone->IsFilled() )
            sawFilled = true;

        BOOST_CHECK( PCB_EDIT_JOURNAL::FormatItem( zone ).find( "filled_polygon" ) == std::string::npos );
    }

    BOOST_CHECK( sawFilled );
}


// Edits recorded through undo pickers replay onto the opening snapshot to the edited board.
BOOST_AUTO_TEST_CASE( ReplayReproducesEdits )
{
    KI_TEST::LoadBoard( m_settingsManager, "api_kitchen_sink", m_board );
    BOARD* board = m_board.get();

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( journal.Open( m_path ) );

    journal.LogSnapshot( wxS( "Open" ), { { "board.kicad_pcb", PCB_EDIT_JOURNAL::FormatBoard( board ) } } );

    // Commit 1: move every track by 1 mm.
    PICKED_ITEMS_LIST                      moved;
    std::vector<std::unique_ptr<EDA_ITEM>> images;

    for( PCB_TRACK* track : board->Tracks() )
    {
        images.emplace_back( track->Clone() );
        ITEM_PICKER picker( nullptr, track, UNDO_REDO::CHANGED );
        picker.SetLink( images.back().get() );
        moved.PushItem( picker );
        track->Move( VECTOR2I( pcbIUScale.mmToIU( 1 ), 0 ) );
    }

    BOOST_REQUIRE( moved.GetCount() > 0 );
    EDIT_JOURNAL::SEQ moveSeq = journal.LogCommit( wxS( "Move" ), PCB_EDIT_JOURNAL::BuildChanges( moved ) );

    // Commit 2: delete the first footprint, add a new track.
    FOOTPRINT*                 victim = board->Footprints().front();
    std::unique_ptr<FOOTPRINT> deleted( victim );
    board->Remove( victim );

    PCB_TRACK* added = new PCB_TRACK( board );
    added->SetStart( VECTOR2I( 0, 0 ) );
    added->SetEnd( VECTOR2I( pcbIUScale.mmToIU( 5 ), 0 ) );
    added->SetLayer( F_Cu );
    board->Add( added );

    PICKED_ITEMS_LIST edited;
    edited.PushItem( ITEM_PICKER( nullptr, victim, UNDO_REDO::DELETED ) );
    edited.PushItem( ITEM_PICKER( nullptr, added, UNDO_REDO::NEWITEM ) );
    journal.LogCommit( wxS( "Edit" ), PCB_EDIT_JOURNAL::BuildChanges( edited ) );

    journal.LogUndo( wxS( "Move" ), moveSeq );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::PCB );
    PCB_JOURNAL_APPLIER applier;

    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );
    BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), 4 );

    // State after commit 2 is the live board.
    BOOST_REQUIRE( replayer.SeekTo( 2 ) );
    checkSameItems( board, applier.GetBoard() );
    BOOST_CHECK( !applier.GetBoard()->ResolveItem( victim->m_Uuid, true ) );

    // Undoing the move puts the tracks back where the images say.
    for( unsigned ii = 0; ii < moved.GetCount(); ++ii )
    {
        BOARD_ITEM* live = static_cast<BOARD_ITEM*>( moved.GetPickedItem( ii ) );
        live->SwapItemData( static_cast<BOARD_ITEM*>( moved.GetPickedItemLink( ii ) ) );
    }

    BOOST_REQUIRE( replayer.SeekTo( 3 ) );
    checkSameItems( board, applier.GetBoard() );

    // Re-adding the footprint by undo, then formatting the whole board, must not touch the
    // scratch board it was parsed on (component classes used to dangle).
    BOOST_CHECK( !PCB_EDIT_JOURNAL::FormatBoard( applier.GetBoard() ).empty() );

    // Seeking back to the snapshot restores the deleted footprint.
    BOOST_REQUIRE( replayer.SeekTo( 0 ) );
    BOOST_CHECK( applier.GetBoard()->ResolveItem( victim->m_Uuid, true ) );
    BOOST_CHECK( !applier.GetBoard()->ResolveItem( added->m_Uuid, true ) );
}


// States written by older or hand-made tooling use file formatting (tabs, newlines).
BOOST_AUTO_TEST_CASE( ApplyFileFormattedTrack )
{
    std::string state = "(segment\n\t\t(start 143.69 85.34)\n\t\t(end 143.81 85.22)\n"
                        "\t\t(width 0.15)\n\t\t(layer \"F.Cu\")\n\t\t(net \"GND\")\n"
                        "\t\t(uuid \"00a04fe8-6f8f-4077-864c-7740ef9cf243\")\n\t)";

    std::unique_ptr<BOARD> scratch = PCB_JOURNAL_APPLIER::ParseItems( { &state } );
    BOOST_REQUIRE( scratch );
    BOOST_CHECK_EQUAL( scratch->Tracks().size(), 1 );

    PCB_JOURNAL_APPLIER applier;
    BOOST_CHECK( applier.Apply( { { "", "00a04fe8-6f8f-4077-864c-7740ef9cf243", state } } ) );
    BOOST_CHECK_EQUAL( applier.GetBoard()->Tracks().size(), 1 );
    BOOST_CHECK( applier.GetBoard()->FindNet( wxS( "GND" ) ) );

    // Same onto a board loaded from a snapshot.
    KI_TEST::LoadBoard( m_settingsManager, "api_kitchen_sink", m_board );
    PCB_JOURNAL_APPLIER loaded;
    BOOST_REQUIRE( loaded.LoadState( { { "b.kicad_pcb", PCB_EDIT_JOURNAL::FormatBoard( m_board.get() ) } } ) );
    size_t before = loaded.GetBoard()->Tracks().size();
    BOOST_CHECK( loaded.Apply( { { "", "00a04fe8-6f8f-4077-864c-7740ef9cf243", state } } ) );
    BOOST_CHECK_EQUAL( loaded.GetBoard()->Tracks().size(), before + 1 );
    std::string out = PCB_EDIT_JOURNAL::FormatBoard( loaded.GetBoard() );
    BOOST_CHECK( out.find( "00a04fe8-6f8f-4077-864c-7740ef9cf243" ) != std::string::npos );
}


// Undoing a delete of everything re-parses footprints and groups onto the replay board.
BOOST_AUTO_TEST_CASE( ReplayRestoresDeletedItems )
{
    KI_TEST::LoadBoard( m_settingsManager, "api_kitchen_sink", m_board );
    BOARD* board = m_board.get();

    PCB_GROUP* group = new PCB_GROUP( board );
    board->Add( group );

    for( int ii = 0; ii < 2; ++ii )
        group->AddItem( board->Tracks()[ii] );

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), { { "b.kicad_pcb", PCB_EDIT_JOURNAL::FormatBoard( board ) } } );

    // Delete everything, groups included, like "select all, delete" in the editor.
    // Like BOARD_COMMIT::Push: each picker links a pre-edit image, and removed items leave
    // their group before the journal sees the command.
    PICKED_ITEMS_LIST                      deleted;
    std::vector<std::unique_ptr<EDA_ITEM>> images;

    for( BOARD_ITEM* item : journaledItems( board ) )
    {
        images.emplace_back( item->Clone() );
        ITEM_PICKER picker( nullptr, item, UNDO_REDO::DELETED );
        picker.SetLink( images.back().get() );
        deleted.PushItem( picker );
    }

    std::vector<EDA_ITEM*> members( group->GetItems().begin(), group->GetItems().end() );

    for( EDA_ITEM* member : members )
        group->RemoveItem( member );

    EDIT_JOURNAL::SEQ del = journal.LogCommit( wxS( "Delete" ), PCB_EDIT_JOURNAL::BuildChanges( deleted ) );
    journal.LogUndo( wxS( "Delete" ), del );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::PCB );
    PCB_JOURNAL_APPLIER applier;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );

    BOOST_REQUIRE( replayer.SeekTo( 1 ) );
    BOOST_CHECK( applier.GetBoard()->Footprints().empty() );
    BOOST_CHECK( applier.GetBoard()->Groups().empty() );

    BOOST_REQUIRE( replayer.SeekTo( 2 ) );
    BOOST_CHECK_EQUAL( applier.GetBoard()->Footprints().size(), board->Footprints().size() );
    BOOST_CHECK( !PCB_EDIT_JOURNAL::FormatBoard( applier.GetBoard() ).empty() );
    for( EDA_ITEM* member : members )
        group->AddItem( member );

    checkSameItems( board, applier.GetBoard() );

    BOOST_REQUIRE_EQUAL( applier.GetBoard()->Groups().size(), 1 );
    BOOST_CHECK_EQUAL( applier.GetBoard()->Groups().front()->GetItems().size(), 2 );
}


// Design target: journaling adds under 5 ms (median) to a commit on a ~300 part board.  Only the
// UI-thread part is timed: formatting the changed items and queueing them.
BOOST_AUTO_TEST_CASE( CommitOverheadBenchmark )
{
    std::string            path = KI_TEST::GetPcbnewTestDataDir() + "../../../demos/video/video.kicad_pcb";
    std::unique_ptr<BOARD> board = KI_TEST::ReadBoardFromFileOrStream( path );
    BOOST_REQUIRE( board );

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::PCB );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), { { "video.kicad_pcb", PCB_EDIT_JOURNAL::FormatBoard( board.get() ) } } );

    auto timeCommit = [&]( const std::vector<BOARD_ITEM*>& aItems )
    {
        PICKED_ITEMS_LIST                      list;
        std::vector<std::unique_ptr<EDA_ITEM>> images;

        for( BOARD_ITEM* item : aItems )
        {
            images.emplace_back( item->Clone() );
            ITEM_PICKER picker( nullptr, item, UNDO_REDO::CHANGED );
            picker.SetLink( images.back().get() );
            list.PushItem( picker );
            item->Move( VECTOR2I( pcbIUScale.mmToIU( 0.1 ), 0 ) );
        }

        PROF_TIMER timer;
        journal.LogCommit( wxS( "Move" ), PCB_EDIT_JOURNAL::BuildChanges( list ) );
        return timer.msecs();
    };

    std::vector<double> single;

    // Six passes over every footprint: over a thousand single-footprint commits.
    for( int pass = 0; pass < 6; ++pass )
    {
        for( FOOTPRINT* fp : board->Footprints() )
            single.push_back( timeCommit( { fp } ) );
    }

    std::sort( single.begin(), single.end() );

    std::vector<BOARD_ITEM*> tracks( board->Tracks().begin(), board->Tracks().begin() + 10 );
    double                   tenTracks = timeCommit( tracks );

    std::vector<BOARD_ITEM*> all( board->Footprints().begin(), board->Footprints().end() );
    double                   allFootprints = timeCommit( all );

    PROF_TIMER drain;
    journal.Flush();

    BOOST_TEST_MESSAGE( wxString::Format( "%zu single-footprint commits: median %.3f ms, "
                                          "max %.3f ms; 10 tracks %.3f ms; all footprints %.1f ms; "
                                          "writer drained in %.1f ms",
                                          single.size(), single[single.size() / 2], single.back(), tenTracks,
                                          allFootprints, drain.msecs() ) );

    BOOST_CHECK_LT( single[single.size() / 2], 5.0 );

    // Design target: seeking backward 1000 events takes under 1 s.
    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::PCB );
    PCB_JOURNAL_APPLIER applier;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &applier );

    int last = (int) replayer.GetEvents().size() - 1;

    PROF_TIMER forward;
    BOOST_REQUIRE( replayer.SeekTo( last ) );
    double forwardMs = forward.msecs();

    PROF_TIMER backward;
    BOOST_REQUIRE( replayer.SeekTo( last - 1000 ) );
    double backwardMs = backward.msecs();

    BOOST_TEST_MESSAGE( wxString::Format( "%d events: first seek to the end %.0f ms, back 1000 "
                                          "events %.0f ms",
                                          last + 1, forwardMs, backwardMs ) );

    BOOST_CHECK_LT( backwardMs, 1000.0 );
}


BOOST_AUTO_TEST_SUITE_END()
