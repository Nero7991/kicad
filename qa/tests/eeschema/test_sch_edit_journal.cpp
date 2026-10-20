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

#include <wx/dir.h>
#include <wx/filename.h>

#include <qa_utils/wx_utils/unit_test_utils.h>
#include <journal_replayer.h>
#include <locale_io.h>
#include <sch_edit_journal.h>
#include <sch_journal_applier.h>
#include <sch_line.h>
#include <sch_screen.h>
#include <sch_symbol.h>
#include <schematic.h>
#include <undo_redo_container.h>


namespace
{
struct SCH_JOURNAL_FIXTURE
{
    SCH_JOURNAL_FIXTURE()
    {
        m_path = wxFileName::CreateTempFileName( wxS( "sch_journal" ) );
        wxRemoveFile( m_path );
        m_path += wxS( ".kicad_journal" );
    }

    ~SCH_JOURNAL_FIXTURE()
    {
        for( const wxString& suffix : { wxS( "" ), wxS( "-wal" ), wxS( "-shm" ) } )
        {
            if( wxFileExists( m_path + suffix ) )
                wxRemoveFile( m_path + suffix );
        }
    }

    /// Snapshot a project folder the way SCH_EDIT_JOURNAL::SnapshotFiles keys it.
    JOURNAL_FILES snapshotDir( const wxString& aDir, const wxString& aProjectName )
    {
        JOURNAL_FILES files;
        wxArrayString paths;

        wxDir::GetAllFiles( aDir, &paths, wxS( "*.kicad_sch" ) );

        for( const wxString& path : paths )
        {
            wxFileName fn( path );
            fn.MakeRelativeTo( aDir );
            files.emplace_back( fn.GetFullPath( wxPATH_UNIX ).ToStdString(), EDIT_JOURNAL::ReadFileContent( path ) );
        }

        wxFileName pro( aDir, aProjectName, wxS( "kicad_pro" ) );
        files.emplace_back( pro.GetFullName().ToStdString(), EDIT_JOURNAL::ReadFileContent( pro.GetFullPath() ) );
        return files;
    }

    /// Formatted state of every journaled item, keyed by screen and KIID.
    std::map<std::pair<std::string, std::string>, std::string> itemStates( SCHEMATIC& aSchematic )
    {
        std::map<std::pair<std::string, std::string>, std::string> states;
        SCH_SCREENS                                                screens( aSchematic.Root() );

        for( SCH_SCREEN* screen = screens.GetFirst(); screen; screen = screens.GetNext() )
        {
            std::string key = SCH_EDIT_JOURNAL::ScreenKey( screen, aSchematic );

            for( SCH_ITEM* item : screen->Items() )
            {
                std::string state = SCH_EDIT_JOURNAL::FormatItem( item, screen, aSchematic );

                if( !state.empty() )
                    states[{ key, item->m_Uuid.AsStdString() }] = state;
            }
        }

        return states;
    }

    void checkSame( SCHEMATIC& aExpected, SCHEMATIC& aActual )
    {
        auto expected = itemStates( aExpected );
        auto actual = itemStates( aActual );

        BOOST_CHECK_EQUAL( expected.size(), actual.size() );

        for( const auto& [key, state] : actual )
        {
            BOOST_CHECK_MESSAGE( expected.count( key ),
                                 "unexpected " << key.first << " " << key.second << " " << state.substr( 0, 120 ) );
        }

        for( const auto& [key, state] : expected )
        {
            auto it = actual.find( key );
            BOOST_REQUIRE_MESSAGE( it != actual.end(), "missing " << key.first << " " << key.second );
            BOOST_CHECK_EQUAL( it->second, state );
        }
    }

    wxString m_path;
};


const wxString PROJECT_DIR = wxS( "netlists/complex_hierarchy_shared" );
const wxString PROJECT_NAME = wxS( "complex_hierarchy" );
} // namespace


BOOST_FIXTURE_TEST_SUITE( SchEditJournal, SCH_JOURNAL_FIXTURE )


// Re-applying every item's own state leaves the schematic unchanged, so states parse back.
BOOST_AUTO_TEST_CASE( FormattedItemsParseBack )
{
    LOCALE_IO dummy;

    wxString      dir = wxString( KI_TEST::GetEeschemaTestDataDir() ) + PROJECT_DIR;
    JOURNAL_FILES files = snapshotDir( dir, PROJECT_NAME );

    SCH_JOURNAL_APPLIER reference;
    SCH_JOURNAL_APPLIER applier;

    // Like the editor, snapshot the loaded schematic: this legacy file has no junction KIIDs,
    // so every load from disk invents new ones.
    BOOST_REQUIRE( reference.LoadState( files ) );
    BOOST_REQUIRE( applier.LoadState( reference.SaveState() ) );

    auto states = itemStates( *reference.GetSchematic() );
    BOOST_REQUIRE( !states.empty() );

    std::vector<JOURNAL_ITEM_STATE> replace;

    for( const auto& [key, state] : states )
        replace.push_back( { key.first, key.second, state } );

    BOOST_CHECK( applier.Apply( replace ) );
    checkSame( *reference.GetSchematic(), *applier.GetSchematic() );

    BOOST_TEST_MESSAGE( "round-tripped " << states.size() << " schematic items" );
}


BOOST_AUTO_TEST_CASE( ReplayReproducesEdits )
{
    LOCALE_IO dummy;

    wxString      dir = wxString( KI_TEST::GetEeschemaTestDataDir() ) + PROJECT_DIR;
    JOURNAL_FILES files = snapshotDir( dir, PROJECT_NAME );

    // "live" stands in for the editor's schematic.
    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( files ) );
    SCHEMATIC& sch = *live.GetSchematic();

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );

    // Commit 1: move every wire on the root screen.
    SCH_SCREEN*                            root = sch.RootScreen();
    PICKED_ITEMS_LIST                      moved;
    std::vector<std::unique_ptr<EDA_ITEM>> images;

    for( SCH_ITEM* item : root->Items().OfType( SCH_LINE_T ) )
    {
        images.emplace_back( item->Clone() );
        ITEM_PICKER picker( root, item, UNDO_REDO::CHANGED );
        picker.SetLink( images.back().get() );
        moved.PushItem( picker );
    }

    for( unsigned ii = 0; ii < moved.GetCount(); ++ii )
        static_cast<SCH_ITEM*>( moved.GetPickedItem( ii ) )->Move( VECTOR2I( 0, schIUScale.mmToIU( 2.54 ) ) );

    BOOST_REQUIRE( moved.GetCount() > 0 );
    EDIT_JOURNAL::SEQ moveSeq = journal.LogCommit( wxS( "Move" ), SCH_EDIT_JOURNAL::BuildChanges( moved, sch ) );

    // Commit 2: delete one symbol from the root screen.
    SCH_ITEM* victim = *root->Items().OfType( SCH_SYMBOL_T ).begin();
    KIID      victimId = victim->m_Uuid;

    wxString victimLib = static_cast<SCH_SYMBOL*>( victim )->GetSchSymbolLibraryName();

    // As in SCH_COMMIT::Push: the item (and its now unused library symbol) leave the screen
    // before the journal formats the command.
    PICKED_ITEMS_LIST deleted;
    deleted.PushItem( ITEM_PICKER( root, victim, UNDO_REDO::DELETED ) );
    root->Remove( victim );
    std::unique_ptr<SCH_ITEM> victimOwner( victim );
    EDIT_JOURNAL::SEQ deleteSeq = journal.LogCommit( wxS( "Delete" ), SCH_EDIT_JOURNAL::BuildChanges( deleted, sch ) );

    journal.LogUndo( wxS( "Move" ), moveSeq );
    journal.LogUndo( wxS( "Delete" ), deleteSeq );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;

    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &replay );
    BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), 5 );

    BOOST_REQUIRE( replayer.SeekTo( 2 ) );
    checkSame( sch, *replay.GetSchematic() );

    // Undo the move in the live copy, then compare with the replayed undo.
    for( unsigned ii = 0; ii < moved.GetCount(); ++ii )
        static_cast<SCH_ITEM*>( moved.GetPickedItem( ii ) )->Move( VECTOR2I( 0, -schIUScale.mmToIU( 2.54 ) ) );

    BOOST_REQUIRE( replayer.SeekTo( 3 ) );
    checkSame( sch, *replay.GetSchematic() );

    // Undoing the delete brings the symbol back with its library symbol.
    BOOST_REQUIRE( replayer.SeekTo( 4 ) );
    BOOST_CHECK( replay.GetSchematic()->RootScreen()->GetLibSymbols().count( victimLib ) );

    // Back to the snapshot: the deleted symbol is there again.
    BOOST_REQUIRE( replayer.SeekTo( 0 ) );

    bool found = false;

    for( SCH_ITEM* item : replay.GetSchematic()->RootScreen()->Items() )
        found |= item->m_Uuid == victimId;

    BOOST_CHECK( found );
}


BOOST_AUTO_TEST_SUITE_END()
