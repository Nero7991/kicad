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

#include <functional>
#include <memory>

#include <wx/filename.h>
#include <wx/log.h>

#include <board.h>
#include <core/profile.h>
#include <board_commit.h>
#include <footprint.h>
#include <journal_replay_frame.h>
#include <ki_exception.h>
#include <pcb_field.h>
#include <pcb_group.h>
#include <pcb_base_frame.h>
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr.h>
#include <project.h>
#include <richio.h>
#include <undo_redo_container.h>
#include <wildcards_and_files_ext.h>
#include <zone.h>

#ifdef KICAD_IPC_API
#include <api/api_handler_journal.h>
#include <api/api_server.h>
#include <pcb_journal_applier.h>
#include <pgm_base.h>
#endif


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


#ifdef KICAD_IPC_API
std::unique_ptr<API_HANDLER_JOURNAL> s_apiHandler;


/// Serve the journal commands of the IPC API for aFrame's board until the frame closes.
void registerApi( PCB_BASE_FRAME* aFrame )
{
    if( s_apiHandler )
        return;

    API_JOURNAL_BINDING binding;
    binding.editor = EDIT_JOURNAL::EDITOR::PCB;
    binding.documentType = kiapi::common::types::DOCTYPE_PCB;

    binding.isOpenDocument = [aFrame]( const kiapi::common::types::DocumentSpecifier& aDocument )
    {
        wxString name = wxFileName( aFrame->GetCurrentFileName() ).GetFullName();
        return !name.IsEmpty() && aDocument.board_filename() == name.ToStdString( wxConvUTF8 );
    };

    binding.journalPath = [aFrame]()
    {
        return journalPathFor( aFrame );
    };

    binding.liveJournal = []()
    {
        return s_journal.get();
    };

    binding.makeApplier = []()
    {
        return std::make_unique<PCB_JOURNAL_APPLIER>();
    };

    binding.refillZones = []( JOURNAL_APPLIER& aApplier )
    {
        static_cast<PCB_JOURNAL_APPLIER&>( aApplier ).RefillZones();
    };

    s_apiHandler = std::make_unique<API_HANDLER_JOURNAL>( std::move( binding ) );
    Pgm().GetApiServer().RegisterHandler( s_apiHandler.get() );
}


void deregisterApi()
{
    if( !s_apiHandler )
        return;

    Pgm().GetApiServer().DeregisterHandler( s_apiHandler.get() );
    s_apiHandler.reset();
}
#endif


/// Make sure the journal for aFrame's project is open.  @return the journal or nullptr.
EDIT_JOURNAL* ensureJournal( PCB_BASE_FRAME* aFrame )
{
    if( !EDIT_JOURNAL::IsEnabled() )
    {
        s_journal.reset();
        return nullptr;
    }

    wxString path = journalPathFor( aFrame );

    // An unnamed board (File > New) has no journal; never keep logging into the last one.
    if( path.IsEmpty() )
    {
        s_journal.reset();
        return nullptr;
    }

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
 * The journal for an edit, or nullptr.  Closes the journal when recording was switched off or
 * the frame now shows another (or an unnamed) board; the next open or save reopens it with a
 * fresh snapshot.
 */
EDIT_JOURNAL* activeJournal( PCB_BASE_FRAME* aFrame )
{
    EDIT_JOURNAL* journal = PCB_EDIT_JOURNAL::GetJournal();

    if( journal && ( !EDIT_JOURNAL::IsEnabled() || journal->GetPath() != journalPathFor( aFrame ) ) )
    {
        s_journal.reset();
        return nullptr;
    }

    return journal;
}


void guarded( PCB_BASE_FRAME* aFrame, const std::function<void()>& aHook )
{
    EDIT_JOURNAL::RunHook( s_journal, aFrame, aHook );
}


void logSnapshot( PCB_BASE_FRAME* aFrame, EDIT_JOURNAL* aJournal, const wxString& aLabel )
{
    BOARD* board = aFrame->GetBoard();
    aJournal->LogSnapshot( aLabel, PCB_EDIT_JOURNAL::SnapshotFiles( board, board->GetFileName() ) );
}


/**
 * Cloning a footprint gives its mandatory fields new KIIDs.  Give them back the KIIDs of
 * aIdentity's fields, which are the ones undo keeps on the board.
 */
void restoreFieldIds( FOOTPRINT* aClone, const FOOTPRINT* aIdentity )
{
    if( !aIdentity )
        return;

    for( PCB_FIELD* field : aClone->GetFields() )
    {
        if( !field->IsMandatory() )
            continue;

        if( const PCB_FIELD* original = aIdentity->GetField( field->GetId() ) )
            field->SetUuidDirect( original->m_Uuid );
    }
}


/// Format aState, a pre-edit image of a footprint, with the live footprint's field KIIDs.
std::string formatFootprintImage( const FOOTPRINT* aState, const FOOTPRINT* aIdentity )
{
    std::unique_ptr<FOOTPRINT> clone( static_cast<FOOTPRINT*>( aState->Clone() ) );
    clone->SetParent( nullptr );
    restoreFieldIds( clone.get(), aIdentity );
    return PCB_EDIT_JOURNAL::FormatItem( clone.get() );
}


/**
 * State of aFootprint before a change to one of its children: a detached clone with the child
 * swapped back to its pre-edit image, or put back if the change removed it.
 */
std::string formatFootprintBefore( const FOOTPRINT* aFootprint, const BOARD_ITEM* aChild, const BOARD_ITEM* aChildImage,
                                   bool aChildRemoved )
{
    std::unique_ptr<FOOTPRINT> clone( static_cast<FOOTPRINT*>( aFootprint->Clone() ) );

    // Detached, so swapping data cannot touch the live board's item caches.
    clone->SetParent( nullptr );
    restoreFieldIds( clone.get(), aFootprint );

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
        else if( aChildRemoved )
            clone->Add( image.release(), ADD_MODE::APPEND, true );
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
    auto formatLink = []( const BOARD_ITEM* aLink, const BOARD_ITEM* aItem )
    {
        if( aLink->Type() == PCB_FOOTPRINT_T && aItem->Type() == PCB_FOOTPRINT_T )
            return formatFootprintImage( static_cast<const FOOTPRINT*>( aLink ),
                                         static_cast<const FOOTPRINT*>( aItem ) );

        return FormatItem( aLink );
    };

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
            change.before = formatFootprintBefore( parentFP, item, link,
                                                   aList.GetPickedItemStatus( ii ) == UNDO_REDO::DELETED );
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
                // gives its default fields new KIIDs.  Groups and generators are the exception,
                // because Push empties them before we see them and only the image lists members.
                change.change = "delete";
                change.before = FormatItem( link && dynamic_cast<PCB_GROUP*>( item ) ? link : item );
                break;

            case UNDO_REDO::CHANGED:
                change.change = "modify";

                if( link )
                    change.before = formatLink( link, item );

                change.after = FormatItem( item );

                // Nothing the journal records changed (e.g. only a zone fill).
                if( change.before == change.after )
                    continue;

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
    // Zone fill commits are not skipped: "Update PCB from Schematic" also pushes with
    // ZONE_FILL_OP.  Fill-only changes drop out in BuildChanges.
    if( !isBoardEditor( aFrame ) || ( aCommitFlags & SKIP_UNDO ) || !aUndoList.GetCount() )
        return;

    EDIT_JOURNAL* journal = activeJournal( aFrame );

    if( !journal )
        return;

    EDIT_JOURNAL::SEQ seq = EDIT_JOURNAL::NOTHING_JOURNALED;

    guarded( aFrame,
             [&]()
             {
                 PROF_TIMER timer;

                 std::vector<EDIT_JOURNAL_CHANGE> changes = BuildChanges( aUndoList );

                 if( changes.empty() )
                     return;

                 size_t count = changes.size();
                 seq = journal->LogCommit( aLabel, std::move( changes ) );

                 wxLogTrace( traceEditJournal, wxS( "Journaled '%s': %zu items in %.2f ms on the UI thread" ), aLabel,
                             count, timer.msecs() );
             } );

    // Tag the undo command so undo and redo can name the commit they reverse.  A command with
    // nothing journaled is tagged too, so its undo is not mistaken for an untracked edit.
    if( PICKED_ITEMS_LIST* command = aFrame->PopCommandFromUndoList() )
    {
        try
        {
            command->JournalEvents().push_back( seq );
        }
        catch( ... )
        {
        }

        aFrame->PushCommandToUndoList( command );
    }
}


void PCB_EDIT_JOURNAL::OnUndoRedo( PCB_BASE_FRAME* aFrame, PICKED_ITEMS_LIST* aCommand, bool aIsRedo )
{
    if( !isBoardEditor( aFrame ) || !aCommand )
        return;

    EDIT_JOURNAL* journal = activeJournal( aFrame );

    if( !journal )
        return;

    guarded( aFrame,
             [&]()
             {
                 // Called after the board was changed, so a resync snapshot shows the result.
                 if( !journal->LogUndoRedo( aCommand->GetDescription(), aCommand->JournalEvents(), aIsRedo ) )
                     logSnapshot( aFrame, journal, aIsRedo ? wxS( "Redo (resync)" ) : wxS( "Undo (resync)" ) );
             } );
}


void PCB_EDIT_JOURNAL::OnDesignChanged( PCB_BASE_FRAME* aFrame, const wxString& aLabel )
{
    if( !isBoardEditor( aFrame ) )
        return;

    if( EDIT_JOURNAL* journal = activeJournal( aFrame ) )
    {
        guarded( aFrame,
                 [&]()
                 {
                     logSnapshot( aFrame, journal, aLabel );
                 } );
    }
}


void PCB_EDIT_JOURNAL::OnBoardLoaded( PCB_BASE_FRAME* aFrame )
{
    if( !isBoardEditor( aFrame ) )
        return;

#ifdef KICAD_IPC_API
    registerApi( aFrame );
#endif

    guarded( aFrame,
             [&]()
             {
                 if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
                     logSnapshot( aFrame, journal, wxS( "Open" ) );
             } );
}


void PCB_EDIT_JOURNAL::OnBoardSaved( PCB_BASE_FRAME* aFrame, const wxString& aFileName )
{
    if( !isBoardEditor( aFrame ) )
        return;

    guarded( aFrame,
             [&]()
             {
                 if( EDIT_JOURNAL* journal = ensureJournal( aFrame ) )
                     journal->LogSnapshot( wxS( "Save" ), SnapshotFiles( aFrame->GetBoard(), aFileName ) );
             } );
}


void PCB_EDIT_JOURNAL::OnProjectChanging( PCB_BASE_FRAME* aFrame )
{
    JOURNAL_REPLAY_FRAME::CloseFor( aFrame );
}


void PCB_EDIT_JOURNAL::OnFrameClosed( PCB_BASE_FRAME* aFrame )
{
    if( !isBoardEditor( aFrame ) )
        return;

    JOURNAL_REPLAY_FRAME::CloseFor( aFrame );

#ifdef KICAD_IPC_API
    deregisterApi();
#endif

    s_journal.reset();
}
