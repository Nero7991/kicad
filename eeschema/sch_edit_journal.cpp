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
#include <sch_edit_frame.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr_lib_cache.h>
#include <sch_symbol.h>
#include <sch_screen.h>
#include <sch_sheet_path.h>
#include <schematic.h>
#include <tools/sch_selection.h>
#include <undo_redo_container.h>
#include <wildcards_and_files_ext.h>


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


EDIT_JOURNAL* ensureJournal( SCH_EDIT_FRAME* aFrame )
{
    if( !EDIT_JOURNAL::IsEnabled() )
    {
        s_journal.reset();
        return nullptr;
    }

    wxString projectFile = aFrame->Prj().GetProjectFullName();

    if( projectFile.IsEmpty() )
        return nullptr;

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


std::string SCH_EDIT_JOURNAL::FormatItem( SCH_ITEM* aItem, SCH_SCREEN* aScreen, SCHEMATIC& aSchematic )
{
    if( !aItem || !isJournaledType( aItem->Type() ) || !aSchematic.HasHierarchy() )
        return std::string();

    // The virtual root holds the top-level sheets themselves, which are project structure
    // rather than schematic content.
    if( aScreen && aScreen == aSchematic.Root().GetScreen() )
        return std::string();

    // The selection formatter is what the clipboard uses; with aForClipboard false it writes
    // exactly what the file would, including every symbol instance.  The path is only consulted
    // for clipboard output but must be valid.
    SCH_SCREEN*    screen = aScreen;
    SCH_SCREEN     detached( &aSchematic );
    SCH_SHEET_PATH path = aSchematic.Hierarchy().front();

    STRING_FORMATTER   formatter;
    SCH_IO_KICAD_SEXPR io;

    // A deleted symbol's library definition is pruned from the screen before the journal sees
    // the commit.  Write it from the symbol's own copy instead, so undo can bring it back.
    if( aItem->Type() == SCH_SYMBOL_T )
    {
        SCH_SYMBOL* symbol = static_cast<SCH_SYMBOL*>( aItem );
        wxString    name =
                symbol->UseLibIdLookup() ? symbol->GetLibId().Format().wx_str() : symbol->GetSchSymbolLibraryName();

        if( aScreen && !aScreen->GetLibSymbols().count( name ) && symbol->GetLibSymbolRef() )
        {
            formatter.Print( "(lib_symbols" );
            SCH_IO_KICAD_SEXPR_LIB_CACHE::SaveSymbol( symbol->GetLibSymbolRef().get(), formatter, name, false );
            formatter.Print( ")" );
            screen = &detached;
        }
    }

    SCH_SELECTION selection( screen );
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
            change.before = FormatItem( link && item->Type() == SCH_GROUP_T ? link : item, screen, aSchematic );
            break;

        case UNDO_REDO::CHANGED:
            change.change = "modify";

            if( link )
                change.before = FormatItem( link, screen, aSchematic );

            change.after = FormatItem( item, screen, aSchematic );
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
    EDIT_JOURNAL* journal = GetJournal();

    if( !aFrame || !journal || !aStoredUndo )
        return;

    // The top undo command holds this commit's pickers plus anything connectivity cleanup
    // (wire merging, junctions) appended to it.
    PICKED_ITEMS_LIST* command = aFrame->PopCommandFromUndoList();

    if( !command )
        return;

    PROF_TIMER                       timer;
    std::vector<EDIT_JOURNAL_CHANGE> changes = BuildChanges( *command, aFrame->Schematic() );
    size_t                           count = changes.size();

    if( !changes.empty() )
        command->JournalEvents().push_back( journal->LogCommit( aLabel, std::move( changes ) ) );

    wxLogTrace( traceEditJournal, wxS( "Journaled '%s': %zu items in %.2f ms on the UI thread" ), aLabel, count,
                timer.msecs() );

    aFrame->PushCommandToUndoList( command );
}


void SCH_EDIT_JOURNAL::OnUndoRedo( SCH_EDIT_FRAME* aFrame, PICKED_ITEMS_LIST* aCommand, bool aIsRedo )
{
    EDIT_JOURNAL* journal = GetJournal();

    if( !aFrame || !journal || !aCommand )
        return;

    std::vector<uint64_t>& events = aCommand->JournalEvents();

    if( aIsRedo )
    {
        for( uint64_t seq : events )
            journal->LogRedo( aCommand->GetDescription(), seq );
    }
    else
    {
        for( auto it = events.rbegin(); it != events.rend(); ++it )
            journal->LogUndo( aCommand->GetDescription(), *it );
    }
}


void SCH_EDIT_JOURNAL::OnSchematicLoaded( SCH_EDIT_FRAME* aFrame )
{
    if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
        journal->LogSnapshot( wxS( "Open" ), SnapshotFiles( aFrame->Schematic() ) );
}


void SCH_EDIT_JOURNAL::OnSchematicSaved( SCH_EDIT_FRAME* aFrame )
{
    if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
        journal->LogSnapshot( wxS( "Save" ), SnapshotFiles( aFrame->Schematic() ) );
}


void SCH_EDIT_JOURNAL::OnFrameClosed( SCH_EDIT_FRAME* aFrame )
{
    s_journal.reset();
}
