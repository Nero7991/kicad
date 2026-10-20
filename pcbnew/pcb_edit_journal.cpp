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

#include <pcb_edit_journal.h>

#include <memory>

#include <wx/filename.h>
#include <wx/log.h>

#include <board.h>
#include <core/profile.h>
#include <board_commit.h>
#include <footprint.h>
#include <pcb_base_frame.h>
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr.h>
#include <project.h>
#include <richio.h>
#include <undo_redo_container.h>
#include <wildcards_and_files_ext.h>
#include <zone.h>


namespace
{
std::unique_ptr<EDIT_JOURNAL> s_journal;


bool isBoardEditor( PCB_BASE_FRAME* aFrame )
{
    return aFrame && aFrame->IsType( FRAME_PCB_EDITOR );
}


bool isJournaledType( KICAD_T aType )
{
    switch( aType )
    {
    case PCB_DIM_ALIGNED_T:
    case PCB_DIM_CENTER_T:
    case PCB_DIM_RADIAL_T:
    case PCB_DIM_ORTHOGONAL_T:
    case PCB_DIM_LEADER_T:
    case PCB_SHAPE_T:
    case PCB_REFERENCE_IMAGE_T:
    case PCB_POINT_T:
    case PCB_TARGET_T:
    case PCB_FOOTPRINT_T:
    case PCB_TEXT_T:
    case PCB_TEXTBOX_T:
    case PCB_BARCODE_T:
    case PCB_TABLE_T:
    case PCB_GROUP_T:
    case PCB_GENERATOR_T:
    case PCB_TRACE_T:
    case PCB_ARC_T:
    case PCB_VIA_T:
    case PCB_ZONE_T: return true;

    default: return false;
    }
}


/**
 * The journal file for the project that owns aFrame's board.  Falls back to the board file
 * name when the board was opened without a project.
 */
wxString journalPathFor( PCB_BASE_FRAME* aFrame )
{
    wxString projectFile = aFrame->Prj().GetProjectFullName();

    if( projectFile.IsEmpty() )
        projectFile = aFrame->GetBoard()->GetFileName();

    if( projectFile.IsEmpty() )
        return wxEmptyString;

    return EDIT_JOURNAL::JournalPathForProject( projectFile );
}


/// Make sure the journal for aFrame's project is open.  @return the journal or nullptr.
EDIT_JOURNAL* ensureJournal( PCB_BASE_FRAME* aFrame )
{
    if( !EDIT_JOURNAL::IsEnabled() )
    {
        s_journal.reset();
        return nullptr;
    }

    wxString path = journalPathFor( aFrame );

    if( path.IsEmpty() )
        return nullptr;

    if( !s_journal )
        s_journal = std::make_unique<EDIT_JOURNAL>( EDIT_JOURNAL::EDITOR::PCB );

    if( s_journal->IsOpen() && s_journal->GetPath() == path )
        return s_journal.get();

    if( !s_journal->Open( path ) )
    {
        s_journal.reset();
        return nullptr;
    }

    return s_journal.get();
}


/**
 * State of aFootprint before a change to one of its children: a detached clone with the child
 * swapped back to its pre-edit image.
 */
std::string formatFootprintBefore( const FOOTPRINT* aFootprint, const BOARD_ITEM* aChild,
                                   const BOARD_ITEM* aChildImage )
{
    std::unique_ptr<FOOTPRINT> clone( static_cast<FOOTPRINT*>( aFootprint->Clone() ) );

    // Detached, so swapping data cannot touch the live board's item caches.
    clone->SetParent( nullptr );

    if( aChildImage )
    {
        std::unique_ptr<BOARD_ITEM> image( static_cast<BOARD_ITEM*>( aChildImage->Clone() ) );
        BOARD_ITEM*                 target = nullptr;

        clone->RunOnChildren(
                [&]( BOARD_ITEM* aItem )
                {
                    if( aItem->m_Uuid == aChild->m_Uuid )
                        target = aItem;
                },
                RECURSE_MODE::RECURSE );

        if( target )
            target->SwapItemData( image.get() );
    }

    return PCB_EDIT_JOURNAL::FormatItem( clone.get() );
}
} // namespace


EDIT_JOURNAL* PCB_EDIT_JOURNAL::GetJournal()
{
    return s_journal && s_journal->IsOpen() ? s_journal.get() : nullptr;
}


std::string PCB_EDIT_JOURNAL::FormatItem( const BOARD_ITEM* aItem )
{
    if( !aItem || !isJournaledType( aItem->Type() ) )
        return std::string();

    std::unique_ptr<ZONE> unfilled;

    // Fills are derived data and can be huge; replay refills zones.
    if( aItem->Type() == PCB_ZONE_T )
    {
        unfilled.reset( static_cast<ZONE*>( aItem->Clone() ) );
        unfilled->SetParent( nullptr );
        unfilled->UnFill();
        aItem = unfilled.get();
    }

    STRING_FORMATTER   formatter;
    PCB_IO_KICAD_SEXPR io( CTL_FOR_BOARD );

    io.SetOutputFormatter( &formatter );
    io.Format( aItem );

    return formatter.GetString();
}


std::vector<EDIT_JOURNAL_CHANGE> PCB_EDIT_JOURNAL::BuildChanges( const PICKED_ITEMS_LIST& aList )
{
    std::vector<EDIT_JOURNAL_CHANGE> changes;

    for( unsigned ii = 0; ii < aList.GetCount(); ++ii )
    {
        EDA_ITEM* edaItem = aList.GetPickedItem( ii );
        EDA_ITEM* edaLink = aList.GetPickedItemLink( ii );

        if( !edaItem || !edaItem->IsBOARD_ITEM() )
            continue;

        BOARD_ITEM* item = static_cast<BOARD_ITEM*>( edaItem );
        BOARD_ITEM* link = edaLink && edaLink->IsBOARD_ITEM() ? static_cast<BOARD_ITEM*>( edaLink ) : nullptr;
        FOOTPRINT*  parentFP = item->GetParentFootprint();
        BOARD_ITEM* top = parentFP ? parentFP : item;

        if( !isJournaledType( top->Type() ) )
            continue;

        EDIT_JOURNAL_CHANGE change;
        change.kiid = top->m_Uuid.AsStdString();
        change.itemType = top->GetClass().ToStdString();

        if( parentFP )
        {
            // A footprint child was edited on its own (e.g. a field hidden from the board);
            // record it as a change to the whole footprint.
            change.change = "modify";
            change.before = formatFootprintBefore( parentFP, item, link );
            change.after = FormatItem( parentFP );
        }
        else
        {
            switch( aList.GetPickedItemStatus( ii ) )
            {
            case UNDO_REDO::NEWITEM:
                change.change = "add";
                change.after = FormatItem( item );
                break;

            case UNDO_REDO::DELETED:
                // Undo re-inserts the removed item itself, not its image: cloning a footprint
                // gives its default fields new KIIDs.  A group is the exception, because Push
                // empties a removed group before we see it and only the image lists members.
                change.change = "delete";
                change.before = FormatItem( link && item->Type() == PCB_GROUP_T ? link : item );
                break;

            case UNDO_REDO::CHANGED:
                change.change = "modify";

                if( link )
                    change.before = FormatItem( link );

                change.after = FormatItem( item );
                break;

            default: continue;
            }
        }

        changes.push_back( std::move( change ) );
    }

    return EDIT_JOURNAL::Coalesce( std::move( changes ) );
}


std::string PCB_EDIT_JOURNAL::FormatBoard( BOARD* aBoard )
{
    STRING_FORMATTER   formatter;
    PCB_IO_KICAD_SEXPR io;

    io.FormatBoardToFormatter( &formatter, aBoard );
    return formatter.GetString();
}


std::vector<std::pair<std::string, std::string>> PCB_EDIT_JOURNAL::SnapshotFiles( BOARD*          aBoard,
                                                                                  const wxString& aBoardFile )
{
    std::vector<std::pair<std::string, std::string>> files;
    wxFileName                                       boardFn( aBoardFile );
    wxString                                         projectDir = boardFn.GetPath();

    auto add = [&]( const wxString& aPath )
    {
        if( !wxFileName::FileExists( aPath ) )
            return;

        wxFileName rel( aPath );
        rel.MakeRelativeTo( projectDir );
        files.emplace_back( rel.GetFullPath( wxPATH_UNIX ).ToStdString( wxConvUTF8 ),
                            EDIT_JOURNAL::ReadFileContent( aPath ) );
    };

    // The in-memory board, not the file: KIIDs assigned at load (older files, recovered
    // autosaves) must match the ones later commits refer to.
    wxFileName boardRel( aBoardFile );
    boardRel.MakeRelativeTo( projectDir );
    files.emplace_back( boardRel.GetFullPath( wxPATH_UNIX ).ToStdString( wxConvUTF8 ), FormatBoard( aBoard ) );

    // Net classes and most design rules live in the project file.
    wxFileName projectFn( aBoardFile );
    projectFn.SetExt( FILEEXT::ProjectFileExtension );
    add( projectFn.GetFullPath() );

    return files;
}


void PCB_EDIT_JOURNAL::OnCommitPushed( PCB_BASE_FRAME* aFrame, const PICKED_ITEMS_LIST& aUndoList,
                                       const wxString& aLabel, int aCommitFlags )
{
    if( !isBoardEditor( aFrame ) || ( aCommitFlags & ( SKIP_UNDO | ZONE_FILL_OP ) ) )
        return;

    EDIT_JOURNAL* journal = GetJournal();

    if( !journal || !aUndoList.GetCount() )
        return;

    PROF_TIMER timer;

    std::vector<EDIT_JOURNAL_CHANGE> changes = BuildChanges( aUndoList );

    if( changes.empty() )
        return;

    size_t            count = changes.size();
    EDIT_JOURNAL::SEQ seq = journal->LogCommit( aLabel, std::move( changes ) );

    wxLogTrace( traceEditJournal, wxS( "Journaled '%s': %zu items in %.2f ms on the UI thread" ), aLabel, count,
                timer.msecs() );

    // Tag the undo command so undo and redo can name the commit they reverse.
    if( PICKED_ITEMS_LIST* command = aFrame->PopCommandFromUndoList() )
    {
        command->JournalEvents().push_back( seq );
        aFrame->PushCommandToUndoList( command );
    }
}


void PCB_EDIT_JOURNAL::OnUndoRedo( PCB_BASE_FRAME* aFrame, PICKED_ITEMS_LIST* aCommand, bool aIsRedo )
{
    EDIT_JOURNAL* journal = GetJournal();

    if( !isBoardEditor( aFrame ) || !journal || !aCommand )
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


void PCB_EDIT_JOURNAL::OnBoardLoaded( PCB_BASE_FRAME* aFrame )
{
    if( !isBoardEditor( aFrame ) )
        return;

    if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
    {
        BOARD* board = aFrame->GetBoard();
        journal->LogSnapshot( wxS( "Open" ), SnapshotFiles( board, board->GetFileName() ) );
    }
}


void PCB_EDIT_JOURNAL::OnBoardSaved( PCB_BASE_FRAME* aFrame, const wxString& aFileName )
{
    if( !isBoardEditor( aFrame ) )
        return;

    if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
        journal->LogSnapshot( wxS( "Save" ), SnapshotFiles( aFrame->GetBoard(), aFileName ) );
}


void PCB_EDIT_JOURNAL::OnFrameClosed( PCB_BASE_FRAME* aFrame )
{
    if( isBoardEditor( aFrame ) )
        s_journal.reset();
}
