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
#include <eeschema_settings.h>
#include <journal_replayer.h>
#include <kiface_base.h>
#include <lib_symbol.h>
#include <locale_io.h>
#include <pgm_base.h>
#include <project.h>
#include <sch_commit.h>
#include <sch_group.h>
#include <sch_sheet.h>
#include <settings/settings_manager.h>
#include <tool/tool_manager.h>
#include <wx/dir.h>
#include <sys/stat.h>
#include <sch_edit_journal.h>
#include <sch_journal_applier.h>
#include <sch_replay_renderer.h>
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


// ---------------------------------------------------------------------------------------------
// Adversarial cases
// ---------------------------------------------------------------------------------------------

namespace
{
JOURNAL_FILES projectFiles()
{
    SCH_JOURNAL_FIXTURE fixture;
    return fixture.snapshotDir( wxString( KI_TEST::GetEeschemaTestDataDir() ) + PROJECT_DIR, PROJECT_NAME );
}


std::vector<std::string> wireStates( SCHEMATIC& aSchematic, SCH_SCREEN* aScreen )
{
    std::vector<std::string> states;

    for( SCH_ITEM* item : aScreen->Items().OfType( SCH_LINE_T ) )
        states.push_back( SCH_EDIT_JOURNAL::FormatItem( item, aScreen, aSchematic ) );

    std::sort( states.begin(), states.end() );
    return states;
}


/// Every file below aDir, relative to it.
std::set<wxString> filesBelow( const wxString& aDir )
{
    wxArrayString      paths;
    std::set<wxString> rel;
    wxDir::GetAllFiles( aDir, &paths );

    for( const wxString& path : paths )
    {
        wxFileName fn( path );
        fn.MakeRelativeTo( aDir );
        rel.insert( fn.GetFullPath( wxPATH_UNIX ) );
    }

    return rel;
}
} // namespace


// Wire merging and junction cleanup changes must reach the journal, so replay ends with the same
// wires as the editor.  In KiCad 11 SCH_COMMIT runs the cleanup inside the commit, so these
// changes are part of the commit's own event; undo and redo still journal them separately.
BOOST_AUTO_TEST_CASE( ConnectivityCleanupIsJournaled )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&  sch = *live.GetSchematic();
    SCH_SCREEN* root = sch.RootScreen();

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );

    // Two collinear, touching wires far from everything else.
    VECTOR2I  origin( schIUScale.mmToIU( 500 ), schIUScale.mmToIU( 500 ) );
    SCH_LINE* a = new SCH_LINE( origin, LAYER_WIRE );
    a->SetEndPoint( origin + VECTOR2I( schIUScale.mmToIU( 10 ), 0 ) );
    SCH_LINE* b = new SCH_LINE( origin + VECTOR2I( schIUScale.mmToIU( 10 ), 0 ), LAYER_WIRE );
    b->SetEndPoint( origin + VECTOR2I( schIUScale.mmToIU( 20 ), 0 ) );
    root->Append( a );
    root->Append( b );

    PICKED_ITEMS_LIST added;
    added.PushItem( ITEM_PICKER( root, a, UNDO_REDO::NEWITEM ) );
    added.PushItem( ITEM_PICKER( root, b, UNDO_REDO::NEWITEM ) );
    journal.LogCommit( wxS( "Draw Wires" ), SCH_EDIT_JOURNAL::BuildChanges( added, sch ) );

    TOOL_MANAGER mgr;
    SCH_COMMIT   cleanup( &mgr );
    sch.CleanUp( &cleanup, root );

    // CleanUp applies its changes to the screen and stages them in the commit.  The commit is
    // never pushed here, so the removed items are freed by the test.
    PICKED_ITEMS_LIST pickers;
    cleanup.GetJournalPickers( pickers );

    std::vector<std::unique_ptr<SCH_ITEM>> removed;
    int                                    adds = 0;
    int                                    deletes = 0;

    for( unsigned ii = 0; ii < pickers.GetCount(); ++ii )
    {
        SCH_ITEM* item = static_cast<SCH_ITEM*>( pickers.GetPickedItem( ii ) );

        if( pickers.GetPickedItemStatus( ii ) == UNDO_REDO::NEWITEM )
        {
            BOOST_CHECK( root->CheckIfOnDrawList( item ) );
            ++adds;
        }
        else if( pickers.GetPickedItemStatus( ii ) == UNDO_REDO::DELETED )
        {
            BOOST_CHECK( !root->CheckIfOnDrawList( item ) );
            removed.emplace_back( item );
            ++deletes;
        }
    }

    BOOST_REQUIRE_EQUAL( adds, 1 );    // the merged wire
    BOOST_REQUIRE_EQUAL( deletes, 2 ); // the two drawn

    std::vector<EDIT_JOURNAL_CHANGE> changes = SCH_EDIT_JOURNAL::BuildChanges( pickers, sch );
    pickers.ClearItemsList();
    BOOST_REQUIRE( !changes.empty() ); // the merged wire may reuse a drawn wire's KIID
    journal.LogCommit( wxS( "Clean Up Connections" ), std::move( changes ) );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &replay );
    BOOST_REQUIRE( replayer.SeekTo( 2 ) );

    std::vector<std::string> expected = wireStates( sch, root );
    std::vector<std::string> actual = wireStates( *replay.GetSchematic(), replay.GetSchematic()->RootScreen() );
    BOOST_CHECK_EQUAL( expected.size(), actual.size() );
    BOOST_CHECK( expected == actual );
}


// Grouped items replaced by replay must leave their group, and a deleted group must release its
// members, before anything is freed.  Undoing the delete restores the group with its members.
BOOST_AUTO_TEST_CASE( GroupsSurviveReplay )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&  sch = *live.GetSchematic();
    SCH_SCREEN* root = sch.RootScreen();

    std::vector<SCH_ITEM*> wires;

    for( SCH_ITEM* item : root->Items().OfType( SCH_LINE_T ) )
    {
        if( wires.size() < 2 )
            wires.push_back( item );
    }

    BOOST_REQUIRE_EQUAL( wires.size(), 2 );

    SCH_GROUP* group = new SCH_GROUP();
    group->SetParent( &sch );
    group->AddItem( wires[0] );
    group->AddItem( wires[1] );
    root->Append( group );

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );

    // Move a member.
    std::unique_ptr<EDA_ITEM> image( wires[0]->Clone() );
    wires[0]->Move( VECTOR2I( 0, schIUScale.mmToIU( 2.54 ) ) );
    PICKED_ITEMS_LIST moved;
    ITEM_PICKER       picker( root, wires[0], UNDO_REDO::CHANGED );
    picker.SetLink( image.get() );
    moved.PushItem( picker );
    journal.LogCommit( wxS( "Move" ), SCH_EDIT_JOURNAL::BuildChanges( moved, sch ) );

    // Delete the group (members stay); Push empties it first.
    std::unique_ptr<EDA_ITEM> groupImage( group->Clone() );
    group->RemoveAll();
    PICKED_ITEMS_LIST deleted;
    ITEM_PICKER       delPicker( root, group, UNDO_REDO::DELETED );
    delPicker.SetLink( groupImage.get() );
    deleted.PushItem( delPicker );
    EDIT_JOURNAL::SEQ del = journal.LogCommit( wxS( "Delete Group" ), SCH_EDIT_JOURNAL::BuildChanges( deleted, sch ) );
    journal.LogUndo( wxS( "Delete Group" ), del );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &replay );

    auto replayedGroup = [&]() -> SCH_GROUP*
    {
        for( SCH_ITEM* item : replay.GetSchematic()->RootScreen()->Items() )
        {
            if( item->m_Uuid == group->m_Uuid )
                return dynamic_cast<SCH_GROUP*>( item );
        }

        return nullptr;
    };

    // The snapshot loads the group with its members.
    BOOST_REQUIRE( replayer.SeekTo( 0 ) );
    BOOST_REQUIRE( replayedGroup() );
    BOOST_CHECK_EQUAL( replayedGroup()->GetItems().size(), 2 );

    // The moved member was replaced and stays in the group.
    BOOST_REQUIRE( replayer.SeekTo( 1 ) );
    BOOST_REQUIRE( replayedGroup() );
    BOOST_CHECK_EQUAL( replayedGroup()->GetItems().size(), 2 );

    // Saving walks group members: a freed member would be read here (ASan).
    BOOST_CHECK( !replay.SaveState().empty() );

    BOOST_REQUIRE( replayer.SeekTo( 2 ) );
    BOOST_CHECK( !replayedGroup() );

    for( SCH_ITEM* item : replay.GetSchematic()->RootScreen()->Items() )
        BOOST_CHECK( item->GetParentGroup() == nullptr || item->GetParentGroup()->AsEdaItem() != nullptr );

    BOOST_CHECK( !replay.SaveState().empty() );

    BOOST_REQUIRE( replayer.SeekTo( 3 ) );
    BOOST_REQUIRE( replayedGroup() );
    BOOST_CHECK_EQUAL( replayedGroup()->GetItems().size(), 2 );
    BOOST_CHECK( !replay.SaveState().empty() );
}


// Deleting every sheet that uses a sub-sheet file, then undoing it, must bring back the
// sheet's contents, not an empty sheet.
BOOST_AUTO_TEST_CASE( SheetDeleteUndoRestoresContent )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&  sch = *live.GetSchematic();
    SCH_SCREEN* root = sch.RootScreen();

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );

    auto expected = itemStates( sch );

    PICKED_ITEMS_LIST deleted;

    for( SCH_ITEM* item : root->Items().OfType( SCH_SHEET_T ) )
        deleted.PushItem( ITEM_PICKER( root, item, UNDO_REDO::DELETED ) );

    BOOST_REQUIRE_EQUAL( deleted.GetCount(), 2 );
    EDIT_JOURNAL::SEQ del = journal.LogCommit( wxS( "Delete Sheets" ), SCH_EDIT_JOURNAL::BuildChanges( deleted, sch ) );
    journal.LogUndo( wxS( "Delete Sheets" ), del );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &replay );

    BOOST_REQUIRE( replayer.SeekTo( 1 ) );

    // Iterate: the R-tree's per-type count is not a reliable emptiness test.
    int sheets = 0;

    for( SCH_ITEM* item : replay.GetSchematic()->RootScreen()->Items().OfType( SCH_SHEET_T ) )
    {
        (void) item;
        ++sheets;
    }

    BOOST_CHECK_EQUAL( sheets, 0 );

    BOOST_REQUIRE( replayer.SeekTo( 2 ) );
    auto actual = itemStates( *replay.GetSchematic() );
    BOOST_CHECK_EQUAL( expected.size(), actual.size() );
    BOOST_CHECK( expected == actual );
}


// A video of one sub-sheet must survive events at which that sheet does not exist: it shows an
// empty sheet there instead of failing.
BOOST_AUTO_TEST_CASE( VideoOfSheetMissingAtSomeEvents )
{
    LOCALE_IO dummy;

    // The painter reads the editor settings through the kiface.
    struct SETTINGS_GUARD
    {
        APP_SETTINGS_BASE* previous = Kiface().KifaceSettings();
        SETTINGS_GUARD() { Kiface().InitSettings( GetAppSettings<EESCHEMA_SETTINGS>( "eeschema" ) ); }
        ~SETTINGS_GUARD() { Kiface().InitSettings( previous ); }
    } settingsGuard;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&  sch = *live.GetSchematic();
    SCH_SCREEN* root = sch.RootScreen();

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );

    PICKED_ITEMS_LIST deleted;
    std::string       key;

    for( SCH_ITEM* item : root->Items().OfType( SCH_SHEET_T ) )
    {
        key = SCH_EDIT_JOURNAL::ScreenKey( static_cast<SCH_SHEET*>( item )->GetScreen(), sch );
        deleted.PushItem( ITEM_PICKER( root, item, UNDO_REDO::DELETED ) );
    }

    BOOST_REQUIRE( !key.empty() );
    EDIT_JOURNAL::SEQ del = journal.LogCommit( wxS( "Delete Sheets" ), SCH_EDIT_JOURNAL::BuildChanges( deleted, sch ) );
    journal.LogUndo( wxS( "Delete Sheets" ), del );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &replay );

    SCH_REPLAY_RENDERER renderer( replay, key, 320, 240 );

    BOOST_REQUIRE( replayer.SeekTo( 0 ) );
    BOX2I framing = renderer.Extents();
    BOOST_REQUIRE_GT( framing.GetWidth(), 0 );

    auto uniform = []( const wxImage& aImage )
    {
        const unsigned char* data = aImage.GetData();
        size_t               bytes = (size_t) aImage.GetWidth() * aImage.GetHeight() * 3;

        for( size_t ii = 3; ii < bytes; ++ii )
        {
            if( data[ii] != data[ii - 3] )
                return false;
        }

        return true;
    };

    BOOST_CHECK( !uniform( renderer.Render( framing, {} ) ) );

    BOOST_REQUIRE( replayer.SeekTo( 1 ) );
    wxImage missing = renderer.Render( framing, {} );
    BOOST_REQUIRE( missing.IsOk() );
    BOOST_CHECK_EQUAL( missing.GetWidth(), 320 );
    BOOST_CHECK_EQUAL( missing.GetHeight(), 240 );
    BOOST_CHECK( uniform( missing ) );

    // Whole export over the same events (a PNG sequence when there is no ffmpeg).
    wxString              dir = m_path + wxS( "_video" );
    JOURNAL_VIDEO_OPTIONS options;
    wxString              message;

    BOOST_REQUIRE( wxFileName::Mkdir( dir ) );
    options.path = dir + wxS( "/sheet.mp4" );
    options.width = 320;
    options.height = 240;

    BOOST_CHECK_MESSAGE( ExportJournalVideo( replayer, renderer, options, nullptr, &message ), message );
    wxFileName::Rmdir( dir, wxPATH_RMDIR_RECURSIVE );
}


// A sheet added inside a sub-sheet names its file relative to that sub-sheet's folder.
BOOST_AUTO_TEST_CASE( NestedSheetFileResolvesFromParent )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC& sch = *live.GetSchematic();

    SCH_SCREEN* ampli = live.FindScreen( "ampli_ht/ampli_ht.kicad_sch" );
    BOOST_REQUIRE( ampli );

    SCH_SHEET* existing = nullptr;

    for( SCH_ITEM* item : ampli->Items().OfType( SCH_SHEET_T ) )
        existing = static_cast<SCH_SHEET*>( item );

    BOOST_REQUIRE_MESSAGE( existing, "ampli_ht has no sub-sheet" );

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );

    // A second instance of the same sub-sheet file, added in a commit.
    std::unique_ptr<SCH_SHEET> copy( static_cast<SCH_SHEET*>( existing->Duplicate( false ) ) );
    copy->Move( VECTOR2I( schIUScale.mmToIU( 100 ), 0 ) );

    PICKED_ITEMS_LIST added;
    added.PushItem( ITEM_PICKER( ampli, copy.get(), UNDO_REDO::NEWITEM ) );
    journal.LogCommit( wxS( "Add Sheet" ), SCH_EDIT_JOURNAL::BuildChanges( added, sch ) );
    journal.Flush();

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    replayer.SetApplier( &replay );
    BOOST_REQUIRE( replayer.SeekTo( 1 ) );

    SCH_SCREEN* rAmpli = replay.FindScreen( "ampli_ht/ampli_ht.kicad_sch" );
    BOOST_REQUIRE( rAmpli );

    SCH_SHEET* rExisting = nullptr;
    SCH_SHEET* rCopy = nullptr;

    for( SCH_ITEM* item : rAmpli->Items().OfType( SCH_SHEET_T ) )
    {
        if( item->m_Uuid == existing->m_Uuid )
            rExisting = static_cast<SCH_SHEET*>( item );
        else if( item->m_Uuid == copy->m_Uuid )
            rCopy = static_cast<SCH_SHEET*>( item );
    }

    BOOST_REQUIRE( rExisting && rCopy );
    BOOST_CHECK( rCopy->GetScreen() == rExisting->GetScreen() );
    BOOST_CHECK( !rCopy->GetScreen()->Items().empty() );
}


// Sheets outside the project folder ("../shared/x.kicad_sch") replay inside the private work
// folder; absolute ones are never written anywhere.
BOOST_AUTO_TEST_CASE( OutsideSheetsStayInWorkDir )
{
    LOCALE_IO dummy;

    JOURNAL_FILES files;
    wxString      marker =
            wxFileName::GetTempDir() + wxS( "/journal_must_not_exist_" ) + KIID().AsString() + wxS( ".kicad_sch" );

    SCH_JOURNAL_APPLIER source;
    BOOST_REQUIRE( source.LoadState( projectFiles() ) );

    for( auto [key, content] : source.SaveState() )
    {
        if( key.rfind( "ampli_ht/", 0 ) == 0 )
            key = "../shared/" + key;

        for( const char* field : { "\"Sheetfile\" \"ampli_ht/", "\"Sheet file\" \"ampli_ht/" } )
        {
            std::string from = field;
            std::string to = from.substr( 0, from.size() - 9 ) + "../shared/ampli_ht/";
            size_t      pos;

            while( ( pos = content.find( from ) ) != std::string::npos )
                content.replace( pos, from.size(), to );
        }

        files.emplace_back( key, content );
    }

    files.emplace_back( marker.ToStdString(), "(kicad_sch)" );

    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replay.LoadState( files ) );
    BOOST_CHECK( !wxFileExists( marker ) );

    SCH_SCREEN* shared = replay.FindScreen( "../shared/ampli_ht/ampli_ht.kicad_sch" );
    BOOST_REQUIRE( shared );
    BOOST_CHECK( !shared->Items().empty() );

    // Everything written lies inside the work folder.
    for( const wxString& file : filesBelow( replay.GetWorkDir() ) )
        BOOST_CHECK_MESSAGE( !file.StartsWith( wxS( ".." ) ), "outside: " << file.ToStdString() );
}


// A state that cannot be loaded leaves the current replay intact.
BOOST_AUTO_TEST_CASE( FailedLoadKeepsState )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replay.LoadState( projectFiles() ) );
    SCHEMATIC* before = replay.GetSchematic();
    auto       states = itemStates( *before );

    BOOST_CHECK( !replay.LoadState( { { "broken.kicad_sch", "(kicad_sch (this is (not valid" } } ) );
    BOOST_CHECK( !replay.LoadState( {} ) );

    BOOST_REQUIRE( replay.GetSchematic() == before );
    BOOST_CHECK( itemStates( *replay.GetSchematic() ) == states );
    BOOST_CHECK( !replay.SaveState().empty() );

    // The replay never runs on the user's (active) project.
    BOOST_CHECK( &before->Project() != &Pgm().GetSettingsManager().Prj() );
}


// Project settings (text variables, net classes) follow each snapshot.
BOOST_AUTO_TEST_CASE( ProjectSettingsAreReloaded )
{
    LOCALE_IO dummy;

    JOURNAL_FILES files = projectFiles();

    auto withVar = [&]( const std::string& aValue )
    {
        JOURNAL_FILES out;

        for( const auto& [key, content] : files )
        {
            if( key == PROJECT_NAME.ToStdString() + ".kicad_pro" )
                out.emplace_back( key, "{ \"text_variables\": { \"JOURNAL_VAR\": \"" + aValue + "\" } }\n" );
            else
                out.emplace_back( key, content );
        }

        return out;
    };

    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replay.LoadState( withVar( "first" ) ) );
    BOOST_CHECK( replay.GetSchematic()->Project().GetTextVars()[wxS( "JOURNAL_VAR" )] == wxS( "first" ) );

    BOOST_REQUIRE( replay.LoadState( withVar( "second" ) ) );
    BOOST_CHECK( replay.GetSchematic()->Project().GetTextVars()[wxS( "JOURNAL_VAR" )] == wxS( "second" ) );
}


BOOST_AUTO_TEST_CASE( WorkDirsArePrivateAndRemoved )
{
    wxString first;
    wxString second;

    {
        SCH_JOURNAL_APPLIER a;
        SCH_JOURNAL_APPLIER b;
        first = a.GetWorkDir();
        second = b.GetWorkDir();

        BOOST_REQUIRE( !first.IsEmpty() );
        BOOST_CHECK( first != second );
        BOOST_CHECK( wxDirExists( first ) );

#ifndef _WIN32
        struct stat info;
        BOOST_REQUIRE_EQUAL( stat( first.fn_str(), &info ), 0 );
        BOOST_CHECK_EQUAL( info.st_mode & 0777, 0700 );
#endif

        BOOST_REQUIRE( a.LoadState( projectFiles() ) );
    }

    BOOST_CHECK( !wxDirExists( first ) );
    BOOST_CHECK( !wxDirExists( second ) );
}


// The before-state of a changed symbol carries its own library definition, so undo of
// "Update Symbols from Library" restores the old graphics.
BOOST_AUTO_TEST_CASE( ChangedSymbolKeepsOldLibrarySymbol )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&  sch = *live.GetSchematic();
    SCH_SCREEN* root = sch.RootScreen();

    SCH_SYMBOL*                 symbol = static_cast<SCH_SYMBOL*>( *root->Items().OfType( SCH_SYMBOL_T ).begin() );
    std::unique_ptr<SCH_SYMBOL> image( static_cast<SCH_SYMBOL*>( symbol->Clone() ) );
    BOOST_REQUIRE( image->GetLibSymbolRef() );
    image->GetLibSymbolRef()->SetKeyWords( wxS( "journal_old_definition" ) );

    PICKED_ITEMS_LIST changed;
    ITEM_PICKER       picker( root, symbol, UNDO_REDO::CHANGED );
    picker.SetLink( image.get() );
    changed.PushItem( picker );

    symbol->Move( VECTOR2I( schIUScale.mmToIU( 2.54 ), 0 ) );

    std::vector<EDIT_JOURNAL_CHANGE> changes = SCH_EDIT_JOURNAL::BuildChanges( changed, sch );
    BOOST_REQUIRE_EQUAL( changes.size(), 1 );
    BOOST_REQUIRE( changes[0].before && changes[0].after );
    BOOST_CHECK( changes[0].before->find( "journal_old_definition" ) != std::string::npos );
    BOOST_CHECK( changes[0].after->find( "journal_old_definition" ) == std::string::npos );
}


namespace
{
/// A sub-sheet screen and a symbol on it whose definition the root sheet does not have.
struct SUB_SHEET_SYMBOL
{
    explicit SUB_SHEET_SYMBOL( SCHEMATIC& aSchematic )
    {
        SCH_SCREEN* root = aSchematic.RootScreen();
        SCH_SCREENS screens( aSchematic.Root() );

        for( SCH_SCREEN* candidate = screens.GetFirst(); candidate && !symbol; candidate = screens.GetNext() )
        {
            if( candidate == root || candidate == aSchematic.Root().GetScreen() )
                continue;

            for( SCH_ITEM* item : candidate->Items().OfType( SCH_SYMBOL_T ) )
            {
                SCH_SYMBOL* sym = static_cast<SCH_SYMBOL*>( item );

                if( sym->GetLibSymbolRef() && !root->GetLibSymbols().count( sym->GetSchSymbolLibraryName() ) )
                {
                    screen = candidate;
                    symbol = sym;
                    break;
                }
            }
        }
    }

    SCH_SCREEN* screen = nullptr;
    SCH_SYMBOL* symbol = nullptr;
};


SCH_SYMBOL* findSymbol( SCHEMATIC& aSchematic, const KIID& aId )
{
    SCH_SCREENS screens( aSchematic.Root() );

    for( SCH_SCREEN* screen = screens.GetFirst(); screen; screen = screens.GetNext() )
    {
        for( SCH_ITEM* item : screen->Items().OfType( SCH_SYMBOL_T ) )
        {
            if( item->m_Uuid == aId )
                return static_cast<SCH_SYMBOL*>( item );
        }
    }

    return nullptr;
}
} // namespace


// A symbol on a sub-sheet is recorded with its library definition, once, also when the root
// sheet does not use that part.
BOOST_AUTO_TEST_CASE( SubSheetSymbolCarriesDefinition )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&       sch = *live.GetSchematic();
    SUB_SHEET_SYMBOL sub( sch );
    BOOST_REQUIRE( sub.symbol );

    std::string definition = "(symbol \"" + sub.symbol->GetSchSymbolLibraryName().ToStdString() + "\"";

    for( bool own : { false, true } )
    {
        std::string state = SCH_EDIT_JOURNAL::FormatItem( sub.symbol, sub.screen, sch, own );
        size_t      first = state.find( definition );

        BOOST_CHECK_MESSAGE( first != std::string::npos, "no definition, own = " << own );
        BOOST_CHECK( first == std::string::npos || state.find( definition, first + 1 ) == std::string::npos );
    }
}


// Journals written before that was fixed lack the definition; replay takes it from a later
// snapshot.
BOOST_AUTO_TEST_CASE( MissingDefinitionComesFromLaterSnapshot )
{
    LOCALE_IO dummy;

    SCH_JOURNAL_APPLIER live;
    BOOST_REQUIRE( live.LoadState( projectFiles() ) );
    SCHEMATIC&       sch = *live.GetSchematic();
    JOURNAL_FILES    complete = live.SaveState();
    SUB_SHEET_SYMBOL sub( sch );
    BOOST_REQUIRE( sub.symbol );

    const KIID     id = sub.symbol->m_Uuid;
    const wxString name = sub.symbol->GetSchSymbolLibraryName();
    const int      pins = (int) sub.symbol->GetLibSymbolRef()->GetPinCount();
    BOOST_REQUIRE_GT( pins, 0 );

    // What the old code recorded: the instance without (lib_symbols ...).
    std::string state = SCH_EDIT_JOURNAL::FormatItem( sub.symbol, sub.screen, sch );
    size_t      instance = state.find( "(symbol(lib_id" );

    if( instance == std::string::npos )
        instance = state.find( "(lib_id" ) == std::string::npos ? 0 : state.rfind( "(symbol", state.find( "(lib_id" ) );

    state = state.substr( instance );
    BOOST_REQUIRE( state.find( "(lib_symbols" ) == std::string::npos );

    EDIT_JOURNAL_CHANGE add;
    add.kiid = id.AsStdString();
    add.itemType = "SCH_SYMBOL";
    add.sheet = SCH_EDIT_JOURNAL::ScreenKey( sub.screen, sch );
    add.change = "add";
    add.after = state;

    // The design before the symbol was placed: no other user of its definition either.
    std::vector<SCH_ITEM*> users;

    for( SCH_ITEM* item : sub.screen->Items().OfType( SCH_SYMBOL_T ) )
    {
        if( static_cast<SCH_SYMBOL*>( item )->GetSchSymbolLibraryName() == name )
            users.push_back( item );
    }

    for( SCH_ITEM* item : users )
        sub.screen->Remove( item );

    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );
    journal.LogSnapshot( wxS( "Open" ), live.SaveState() );
    journal.LogCommit( wxS( "Place" ), { add } );
    journal.LogSnapshot( wxS( "Save" ), complete );
    journal.Flush();

    for( SCH_ITEM* item : users )
        delete item;

    JOURNAL_REPLAYER    replayer( EDIT_JOURNAL::EDITOR::SCH );
    SCH_JOURNAL_APPLIER replay;
    BOOST_REQUIRE( replayer.Open( m_path ) );
    BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), 3 );
    replayer.SetApplier( &replay );
    BOOST_REQUIRE( replayer.SeekTo( 1 ) );

    SCH_SYMBOL* placed = findSymbol( *replay.GetSchematic(), id );
    BOOST_REQUIRE( placed );
    BOOST_REQUIRE( placed->GetLibSymbolRef() );
    BOOST_CHECK_EQUAL( (int) placed->GetLibSymbolRef()->GetPinCount(), pins );
}


// "--skip-undone": the events a video shows.
BOOST_AUTO_TEST_CASE( ShownEventsSkipUndone )
{
    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );

    auto commit = [&]( const std::string& aId )
    {
        EDIT_JOURNAL_CHANGE c;
        c.kiid = aId;
        c.itemType = "SCH_LINE";
        c.sheet = "root.kicad_sch";
        c.change = "add";
        c.after = "(wire)";
        return journal.LogCommit( wxS( "edit" ), { c } );
    };

    journal.LogSnapshot( wxS( "Open" ), { { "root.kicad_sch", "x" } } ); // 0
    EDIT_JOURNAL::SEQ kept = commit( "1" );                              // 1, undone and redone
    EDIT_JOURNAL::SEQ first = commit( "2" );                             // 2, undone
    journal.LogSnapshot( wxS( "Save" ), { { "root.kicad_sch", "y" } } ); // 3, holds an undone edit
    EDIT_JOURNAL::SEQ second = commit( "3" );                            // 4, undone
    journal.LogUndo( wxS( "edit" ), second );                            // 5
    journal.LogUndo( wxS( "edit" ), first );                             // 6
    journal.LogUndo( wxS( "edit" ), kept );                              // 7
    journal.LogRedo( wxS( "edit" ), kept );                              // 8
    commit( "4" );                                                       // 9
    journal.Flush();

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( replayer.Open( m_path ) );
    BOOST_REQUIRE_EQUAL( replayer.GetEvents().size(), 10 );

    auto check = [&]( int aTo, bool aSkip, const std::vector<int>& aExpected )
    {
        std::vector<int> actual = JournalShownEvents( replayer, 0, aTo, aSkip );
        BOOST_CHECK_EQUAL_COLLECTIONS( actual.begin(), actual.end(), aExpected.begin(), aExpected.end() );
    };

    check( 9, true, { 0, 8, 9 } );
    check( 5, true, { 0, 1, 2, 3 } ); // a video that ends before the later undos
    check( 9, false, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 } );
}


// "--follow": the sheet shown at each event.
BOOST_AUTO_TEST_CASE( FollowedSheets )
{
    EDIT_JOURNAL journal( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( journal.Open( m_path ) );

    auto change = []( const std::string& aSheet, const std::string& aId )
    {
        EDIT_JOURNAL_CHANGE c;
        c.kiid = aId;
        c.itemType = "SCH_LINE";
        c.sheet = aSheet;
        c.change = "add";
        c.after = "(wire)";
        return c;
    };

    journal.LogSnapshot( wxS( "Open" ), { { "root.kicad_sch", "x" } } );
    EDIT_JOURNAL::SEQ a = journal.LogCommit( wxS( "a" ), { change( "a.kicad_sch", "1" ) } );
    journal.LogCommit( wxS( "both" ),
                       { change( "b.kicad_sch", "2" ), change( "b.kicad_sch", "3" ), change( "a.kicad_sch", "4" ) } );
    journal.LogCommit( wxS( "more b" ), { change( "root.kicad_sch", "5" ), change( "b.kicad_sch", "6" ),
                                          change( "b.kicad_sch", "7" ) } );
    journal.LogSnapshot( wxS( "Save" ), { { "root.kicad_sch", "y" } } );
    journal.LogUndo( wxS( "a" ), a );
    journal.Flush();

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::SCH );
    BOOST_REQUIRE( replayer.Open( m_path ) );

    // Before the first edit: the first edited sheet.  An event that touches the sheet on screen
    // does not switch; otherwise the sheet with the most changes wins.
    std::vector<std::string> expected = { "a.kicad_sch", "a.kicad_sch", "a.kicad_sch",
                                          "b.kicad_sch", "b.kicad_sch", "a.kicad_sch" };
    std::vector<std::string> actual = JournalFollowedSheets( replayer, { 0, 1, 2, 3, 4, 5 } );

    BOOST_CHECK_EQUAL_COLLECTIONS( actual.begin(), actual.end(), expected.begin(), expected.end() );
}


BOOST_AUTO_TEST_SUITE_END()
