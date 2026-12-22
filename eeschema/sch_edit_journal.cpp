/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 3
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you may find one here:
 * http://www.gnu.org/licenses/gpl-3.0.html
 * or you may search the http://www.gnu.org website for the version 3 license,
 * or you may write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA
 */

#include <sch_edit_journal.h>

#include <memory>
#include <set>

#include <wx/filename.h>

#include <core/profile.h>
#include <project.h>
#include <richio.h>
#include <journal_replay_frame.h>
#include <sch_commit.h>
#include <sch_edit_frame.h>
#include <sch_sheet.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr_lib_cache.h>
#include <sch_symbol.h>
#include <sch_screen.h>
#include <sch_sheet_path.h>
#include <schematic.h>
#include <tools/sch_selection.h>
#include <undo_redo_container.h>
#include <wildcards_and_files_ext.h>

#include <api/api_handler_journal.h>
#include <api/api_handler_sch_wiring.h>
#include <api/sch_context.h>
#include <api/api_server.h>
#include <pgm_base.h>
#include <sch_journal_applier.h>


namespace
{
std::unique_ptr<EDIT_JOURNAL> s_journal;


bool isJournaledType( KICAD_T aType )
{
    switch( aType )
    {
    case SCH_SYMBOL_T:
    case SCH_BITMAP_T:
    case SCH_SHEET_T:
    case SCH_JUNCTION_T:
    case SCH_NO_CONNECT_T:
    case SCH_BUS_WIRE_ENTRY_T:
    case SCH_BUS_BUS_ENTRY_T:
    case SCH_LINE_T:
    case SCH_SHAPE_T:
    case SCH_RULE_AREA_T:
    case SCH_TEXT_T:
    case SCH_LABEL_T:
    case SCH_GLOBAL_LABEL_T:
    case SCH_HIER_LABEL_T:
    case SCH_DIRECTIVE_LABEL_T:
    case SCH_TEXTBOX_T:
    case SCH_TABLE_T:
    case SCH_GROUP_T: return true;

    default: return false;
    }
}


wxString projectDir( const SCHEMATIC& aSchematic )
{
    return aSchematic.Project().GetProjectPath();
}


std::unique_ptr<API_HANDLER_JOURNAL>    s_apiHandler;
std::unique_ptr<API_HANDLER_SCH_WIRING> s_wiringHandler;


/// Serve the journal, undo and wiring commands of the IPC API for aFrame's schematic until the
/// frame closes.
void registerApi( SCH_EDIT_FRAME* aFrame )
{
    if( s_apiHandler )
        return;

    API_JOURNAL_BINDING binding;
    binding.editor = EDIT_JOURNAL::EDITOR::SCH;
    binding.documentType = kiapi::common::types::DOCTYPE_SCHEMATIC;

    // The stock schematic handler does not check the sheet path either; one schematic is open.
    binding.isOpenDocument = [aFrame]( const kiapi::common::types::DocumentSpecifier& )
    {
        return !aFrame->Prj().GetProjectFullName().IsEmpty();
    };

    binding.journalPath = [aFrame]()
    {
        wxString projectFile = aFrame->Prj().GetProjectFullName();
        return projectFile.IsEmpty() ? wxString() : EDIT_JOURNAL::JournalPathForProject( projectFile );
    };

    binding.liveJournal = []()
    {
        return s_journal.get();
    };

    binding.makeApplier = []()
    {
        return std::make_unique<SCH_JOURNAL_APPLIER>();
    };

    binding.BindUndo( aFrame );

    s_apiHandler = std::make_unique<API_HANDLER_JOURNAL>( std::move( binding ) );
    Pgm().GetApiServer().RegisterHandler( s_apiHandler.get() );

    s_wiringHandler = std::make_unique<API_HANDLER_SCH_WIRING>( CreateSchFrameContext( aFrame ) );
    Pgm().GetApiServer().RegisterHandler( s_wiringHandler.get() );
}


void deregisterApi()
{
    if( !s_apiHandler )
        return;

    Pgm().GetApiServer().DeregisterHandler( s_apiHandler.get() );
    s_apiHandler.reset();

    if( s_wiringHandler )
    {
        Pgm().GetApiServer().DeregisterHandler( s_wiringHandler.get() );
        s_wiringHandler.reset();
    }
}


EDIT_JOURNAL* ensureJournal( SCH_EDIT_FRAME* aFrame )
{
    if( !EDIT_JOURNAL::IsEnabled() )
    {
        s_journal.reset();
        return nullptr;
    }

    wxString projectFile = aFrame->Prj().GetProjectFullName();

    // No project (a new, unsaved schematic): never keep logging into the last journal.
    if( projectFile.IsEmpty() )
    {
        s_journal.reset();
        return nullptr;
    }

    wxString path = EDIT_JOURNAL::JournalPathForProject( projectFile );

    if( !s_journal )
        s_journal = std::make_unique<EDIT_JOURNAL>( EDIT_JOURNAL::EDITOR::SCH );

    if( s_journal->IsOpen() && s_journal->GetPath() == path )
        return s_journal.get();

    if( !s_journal->Open( path ) )
    {
        s_journal.reset();
        return nullptr;
    }

    return s_journal.get();
}


/// The journal for an edit, or nullptr; closes it when recording was switched off or the frame
/// now shows another project.
EDIT_JOURNAL* activeJournal( SCH_EDIT_FRAME* aFrame )
{
    EDIT_JOURNAL* journal = SCH_EDIT_JOURNAL::GetJournal();

    if( !journal )
        return nullptr;

    wxString projectFile = aFrame->Prj().GetProjectFullName();

    if( !EDIT_JOURNAL::IsEnabled() || projectFile.IsEmpty()
        || journal->GetPath() != EDIT_JOURNAL::JournalPathForProject( projectFile ) )
    {
        s_journal.reset();
        return nullptr;
    }

    return journal;
}


/// Set by commits and undo/redo that replay cannot follow from item changes alone.
wxString s_pendingSnapshot;


/// Sheets created, deleted or pointed at another file need a snapshot: their screens are not
/// item changes.
bool changesSheetStructure( const PICKED_ITEMS_LIST& aList )
{
    for( unsigned ii = 0; ii < aList.GetCount(); ++ii )
    {
        SCH_SHEET* sheet = dynamic_cast<SCH_SHEET*>( aList.GetPickedItem( ii ) );

        if( !sheet )
            continue;

        UNDO_REDO status = aList.GetPickedItemStatus( ii );

        if( status == UNDO_REDO::NEWITEM || status == UNDO_REDO::DELETED )
            return true;

        SCH_SHEET* link = dynamic_cast<SCH_SHEET*>( aList.GetPickedItemLink( ii ) );

        if( link && link->GetFileName() != sheet->GetFileName() )
            return true;
    }

    return false;
}


void logSnapshot( SCH_EDIT_FRAME* aFrame, EDIT_JOURNAL* aJournal, const wxString& aLabel )
{
    aJournal->LogSnapshot( aLabel, SCH_EDIT_JOURNAL::SnapshotFiles( aFrame->Schematic() ) );
}
} // namespace


EDIT_JOURNAL* SCH_EDIT_JOURNAL::GetJournal()
{
    return s_journal && s_journal->IsOpen() ? s_journal.get() : nullptr;
}


std::string SCH_EDIT_JOURNAL::ScreenKey( const SCH_SCREEN* aScreen, const SCHEMATIC& aSchematic )
{
    if( !aScreen )
        return std::string();

    wxFileName fn( aScreen->GetFileName() );

    if( fn.IsAbsolute() )
        fn.MakeRelativeTo( projectDir( aSchematic ) );

    return fn.GetFullPath( wxPATH_UNIX ).ToStdString( wxConvUTF8 );
}


std::string SCH_EDIT_JOURNAL::FormatItem( SCH_ITEM* aItem, SCH_SCREEN* aScreen, SCHEMATIC& aSchematic,
                                          bool aOwnLibSymbol )
{
    if( !aItem || !isJournaledType( aItem->Type() ) || !aSchematic.HasHierarchy() )
        return std::string();

    // The virtual root holds the top-level sheets themselves, which are project structure
    // rather than schematic content.
    if( aScreen && aScreen == aSchematic.Root().GetScreen() )
        return std::string();

    // The selection formatter is what the clipboard uses; with aForClipboard false it writes
    // exactly what the file would, including every symbol instance.  It takes library symbols
    // from the screen the path ends in, so that must be the item's own.  A scratch sheet with an
    // empty screen stands in when the screen is not in the hierarchy (a deleted sheet) or its
    // definition must not be used.
    SCH_SHEET scratchSheet;
    scratchSheet.SetScreen( new SCH_SCREEN( &aSchematic ) );

    SCH_SHEET_PATH path;
    path.push_back( &scratchSheet );

    bool detached = true;

    for( const SCH_SHEET_PATH& candidate : aSchematic.Hierarchy() )
    {
        if( aScreen && candidate.LastScreen() == aScreen )
        {
            path = candidate;
            detached = false;
            break;
        }
    }

    STRING_FORMATTER   formatter;
    SCH_IO_KICAD_SEXPR io;

    // A deleted symbol's library definition is pruned from the screen before the journal sees
    // the commit.  Write it from the symbol's own copy instead, so undo can bring it back.
    if( aItem->Type() == SCH_SYMBOL_T )
    {
        SCH_SYMBOL* symbol = static_cast<SCH_SYMBOL*>( aItem );
        wxString    name =
                symbol->UseLibIdLookup() ? symbol->GetLibId().Format().wx_str() : symbol->GetSchSymbolLibraryName();

        // Pre-edit images use their own copy too: "Update Symbols from Library" replaces the
        // screen's definition under the same name before the journal sees the commit.
        if( aScreen && ( detached || aOwnLibSymbol || !aScreen->GetLibSymbols().count( name ) )
            && symbol->GetLibSymbolRef() )
        {
            formatter.Print( "(lib_symbols" );
            SCH_IO_KICAD_SEXPR_LIB_CACHE::SaveSymbol( symbol->GetLibSymbolRef().get(), formatter, name, false );
            formatter.Print( ")" );
            path.clear();
            path.push_back( &scratchSheet );
        }
    }

    SCH_SELECTION selection( path.LastScreen() );
    selection.Add( aItem );

    io.Format( &selection, &path, aSchematic, &formatter, false );

    return formatter.GetString();
}


std::vector<EDIT_JOURNAL_CHANGE> SCH_EDIT_JOURNAL::BuildChanges( const PICKED_ITEMS_LIST& aList, SCHEMATIC& aSchematic )
{
    std::vector<EDIT_JOURNAL_CHANGE> changes;

    for( unsigned ii = 0; ii < aList.GetCount(); ++ii )
    {
        SCH_ITEM*   item = dynamic_cast<SCH_ITEM*>( aList.GetPickedItem( ii ) );
        SCH_ITEM*   link = dynamic_cast<SCH_ITEM*>( aList.GetPickedItemLink( ii ) );
        SCH_SCREEN* screen = dynamic_cast<SCH_SCREEN*>( aList.GetScreenForItem( ii ) );

        if( !item || !screen || !isJournaledType( item->Type() ) || screen == aSchematic.Root().GetScreen() )
        {
            continue;
        }

        EDIT_JOURNAL_CHANGE change;
        change.kiid = item->m_Uuid.AsStdString();
        change.itemType = item->GetClass().ToStdString();
        change.sheet = ScreenKey( screen, aSchematic );

        switch( aList.GetPickedItemStatus( ii ) )
        {
        case UNDO_REDO::NEWITEM:
            change.change = "add";
            change.after = FormatItem( item, screen, aSchematic );
            break;

        case UNDO_REDO::DELETED:
            change.change = "delete";
            // Undo re-inserts the removed item itself, not its image, except for groups,
            // which lose their members on removal (see the PCB side).
            if( link && item->Type() == SCH_GROUP_T )
                change.before = FormatItem( link, screen, aSchematic, true );
            else
                change.before = FormatItem( item, screen, aSchematic );

            break;

        case UNDO_REDO::CHANGED:
            change.change = "modify";

            if( link )
                change.before = FormatItem( link, screen, aSchematic, true );

            change.after = FormatItem( item, screen, aSchematic );

            if( change.before == change.after )
                continue;

            break;

        default: continue;
        }

        changes.push_back( std::move( change ) );
    }

    return EDIT_JOURNAL::Coalesce( std::move( changes ) );
}


std::vector<std::pair<std::string, std::string>> SCH_EDIT_JOURNAL::FormatScreens( SCHEMATIC& aSchematic )
{
    std::vector<std::pair<std::string, std::string>> files;
    std::set<SCH_SCREEN*>                            done;
    SCH_IO_KICAD_SEXPR                               io;

    // The in-memory screens, not the files: KIIDs assigned at load (older files, recovered
    // autosaves) must match the ones later commits refer to.
    for( const SCH_SHEET_PATH& path : aSchematic.Hierarchy() )
    {
        SCH_SCREEN* screen = path.LastScreen();

        if( !screen || !done.insert( screen ).second )
            continue;

        STRING_FORMATTER formatter;
        io.FormatSchematicToFormatter( &formatter, path.Last(), &aSchematic );
        files.emplace_back( ScreenKey( screen, aSchematic ), formatter.GetString() );
    }

    return files;
}


std::vector<std::pair<std::string, std::string>> SCH_EDIT_JOURNAL::SnapshotFiles( SCHEMATIC& aSchematic )
{
    std::vector<std::pair<std::string, std::string>> files = FormatScreens( aSchematic );

    wxString projectFile = aSchematic.Project().GetProjectFullName();

    if( wxFileName::FileExists( projectFile ) )
    {
        files.emplace_back( wxFileName( projectFile ).GetFullName().ToStdString( wxConvUTF8 ),
                            EDIT_JOURNAL::ReadFileContent( projectFile ) );
    }

    return files;
}


void SCH_EDIT_JOURNAL::OnCommitPushed( SCH_EDIT_FRAME* aFrame, const wxString& aLabel, bool aStoredUndo )
{
    if( !aFrame || !aStoredUndo )
        return;

    EDIT_JOURNAL* journal = activeJournal( aFrame );

    if( !journal )
        return;

    // SaveCopyInUndoList( ..., aAppend = false ) just stored this commit as the top command.
    PICKED_ITEMS_LIST* command = aFrame->PopCommandFromUndoList();

    if( !command )
        return;

    EDIT_JOURNAL::SEQ seq = EDIT_JOURNAL::NOTHING_JOURNALED;

    EDIT_JOURNAL::RunHook( s_journal, aFrame,
                           [&]()
                           {
                               PROF_TIMER                       timer;
                               std::vector<EDIT_JOURNAL_CHANGE> changes = BuildChanges( *command, aFrame->Schematic() );
                               size_t                           count = changes.size();

                               if( !changes.empty() )
                                   seq = journal->LogCommit( aLabel, std::move( changes ) );

                               if( changesSheetStructure( *command ) )
                                   s_pendingSnapshot = aLabel;

                               wxLogTrace( traceEditJournal,
                                           wxS( "Journaled '%s': %zu items in %.2f ms on the UI thread" ), aLabel,
                                           count, timer.msecs() );
                           } );

    // Tagged even when nothing was journaled, so its undo is not taken for an untracked edit.
    try
    {
        command->JournalEvents().push_back( seq );
    }
    catch( ... )
    {
    }

    aFrame->PushCommandToUndoList( command );
}


void SCH_EDIT_JOURNAL::OnUndoRedo( SCH_EDIT_FRAME* aFrame, PICKED_ITEMS_LIST* aCommand, bool aIsRedo )
{
    if( !aFrame || !aCommand )
        return;

    EDIT_JOURNAL* journal = activeJournal( aFrame );

    if( !journal )
        return;

    EDIT_JOURNAL::RunHook(
            s_journal, aFrame,
            [&]()
            {
                wxString label = aIsRedo ? wxS( "Redo (resync)" ) : wxS( "Undo (resync)" );

                if( !journal->LogUndoRedo( aCommand->GetDescription(), aCommand->JournalEvents(), aIsRedo ) )
                {
                    s_pendingSnapshot = label;
                }
                else if( changesSheetStructure( *aCommand ) )
                {
                    s_pendingSnapshot = label;
                }
            } );
}


void SCH_EDIT_JOURNAL::OnConnectivityCleanup( SCH_EDIT_FRAME* aFrame, const SCH_COMMIT& aCleanup )
{
    if( !aFrame )
        return;

    EDIT_JOURNAL* journal = activeJournal( aFrame );

    if( !journal )
        return;

    EDIT_JOURNAL::RunHook( s_journal, aFrame,
                           [&]()
                           {
                               PICKED_ITEMS_LIST pickers;
                               aCleanup.GetJournalPickers( pickers );

                               std::vector<EDIT_JOURNAL_CHANGE> changes = BuildChanges( pickers, aFrame->Schematic() );
                               pickers.ClearItemsList();

                               // Not part of any undo command: undo leaves cleanup in place, and the
                               // cleanup that follows the undo is journaled again here.
                               if( !changes.empty() )
                                   journal->LogCommit( _( "Clean Up Connections" ), std::move( changes ) );
                           } );
}


void SCH_EDIT_JOURNAL::OnEditFinished( SCH_EDIT_FRAME* aFrame )
{
    if( s_pendingSnapshot.IsEmpty() || !aFrame )
        return;

    wxString label = s_pendingSnapshot;
    s_pendingSnapshot.clear();

    if( EDIT_JOURNAL* journal = activeJournal( aFrame ) )
    {
        EDIT_JOURNAL::RunHook( s_journal, aFrame,
                               [&]()
                               {
                                   logSnapshot( aFrame, journal, label );
                               } );
    }
}


void SCH_EDIT_JOURNAL::OnDesignChanged( SCH_EDIT_FRAME* aFrame, const wxString& aLabel )
{
    if( !aFrame )
        return;

    if( EDIT_JOURNAL* journal = activeJournal( aFrame ) )
    {
        EDIT_JOURNAL::RunHook( s_journal, aFrame,
                               [&]()
                               {
                                   logSnapshot( aFrame, journal, aLabel );
                               } );
    }
}


void SCH_EDIT_JOURNAL::OnSchematicLoaded( SCH_EDIT_FRAME* aFrame )
{
    s_pendingSnapshot.clear();

    registerApi( aFrame );

    EDIT_JOURNAL::RunHook( s_journal, aFrame,
                           [&]()
                           {
                               if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
                                   logSnapshot( aFrame, journal, wxS( "Open" ) );
                           } );
}


void SCH_EDIT_JOURNAL::OnSchematicSaved( SCH_EDIT_FRAME* aFrame )
{
    EDIT_JOURNAL::RunHook( s_journal, aFrame,
                           [&]()
                           {
                               if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
                                   logSnapshot( aFrame, journal, wxS( "Save" ) );
                           } );
}


void SCH_EDIT_JOURNAL::OnProjectChanging( SCH_EDIT_FRAME* aFrame )
{
    JOURNAL_REPLAY_FRAME::CloseFor( aFrame );
}


void SCH_EDIT_JOURNAL::OnFrameClosed( SCH_EDIT_FRAME* aFrame )
{
    JOURNAL_REPLAY_FRAME::CloseFor( aFrame );
    s_pendingSnapshot.clear();

    deregisterApi();

    s_journal.reset();
}
