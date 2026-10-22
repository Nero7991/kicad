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

#include <pcb_replay_frame.h>

#include <wx/filename.h>
#include <wx/msgdlg.h>

#include <bitmaps.h>
#include <board.h>
#include <pcb_draw_panel_gal.h>
#include <pcb_edit_frame.h>
#include <pcb_edit_journal.h>
#include <pcb_painter.h>
#include <pcb_replay_renderer.h>
#include <project.h>
#include <tool/action_menu.h>
#include <view/view.h>


namespace
{
const int ID_REPLAY_EDIT_HISTORY = wxWindow::NewControlId();

PCB_EDIT_FRAME* s_editor = nullptr;


wxString journalPath( PCB_EDIT_FRAME* aEditor )
{
    wxString project = aEditor->Prj().GetProjectFullName();

    if( project.IsEmpty() )
        project = aEditor->GetBoard()->GetFileName();

    return project.IsEmpty() ? wxString() : EDIT_JOURNAL::JournalPathForProject( project );
}


void onMenu( wxCommandEvent& aEvent )
{
    if( s_editor )
        PCB_REPLAY_FRAME::Show( s_editor );
}


void onUpdateUI( wxUpdateUIEvent& aEvent )
{
    aEvent.Enable( s_editor && wxFileName::FileExists( journalPath( s_editor ) ) );
}
} // namespace


void PCB_REPLAY_FRAME::AddMenuItem( ACTION_MENU* aFileMenu, PCB_EDIT_FRAME* aEditor )
{
    s_editor = aEditor;

    aFileMenu->Add( _( "Replay Edit History..." ),
                    _( "Play back the edit journal of this board, step by step or as a video" ), ID_REPLAY_EDIT_HISTORY,
                    BITMAPS::recent );

    // Menus are rebuilt (e.g. on language change); bind exactly once.
    aEditor->Unbind( wxEVT_MENU, &onMenu, ID_REPLAY_EDIT_HISTORY );
    aEditor->Unbind( wxEVT_UPDATE_UI, &onUpdateUI, ID_REPLAY_EDIT_HISTORY );
    aEditor->Bind( wxEVT_MENU, &onMenu, ID_REPLAY_EDIT_HISTORY );
    aEditor->Bind( wxEVT_UPDATE_UI, &onUpdateUI, ID_REPLAY_EDIT_HISTORY );
}


void PCB_REPLAY_FRAME::Show( PCB_EDIT_FRAME* aEditor )
{
    wxString path = journalPath( aEditor );

    if( path.IsEmpty() || !wxFileName::FileExists( path ) )
    {
        wxMessageBox( _( "This project has no edit journal yet.  Enable \"edit_journal.enabled\" "
                         "in the common preferences, or start KiCad with KICAD_EDIT_JOURNAL=1, "
                         "then reopen the board." ),
                      _( "Replay Edit History" ), wxOK | wxICON_INFORMATION, aEditor );
        return;
    }

    // Make sure the window sees every edit made so far.
    if( EDIT_JOURNAL* journal = PCB_EDIT_JOURNAL::GetJournal() )
        journal->Flush();

    PCB_REPLAY_FRAME* frame = new PCB_REPLAY_FRAME( aEditor );
    wxString          error;

    // Show first, so the canvas has its real size when the first state is fitted to it.
    frame->JOURNAL_REPLAY_FRAME::Show();
    frame->SendSizeEvent();
    wxYield();

    if( !frame->OpenJournal( path, &error ) )
    {
        frame->Destroy();
        wxMessageBox( error, _( "Replay Edit History" ), wxOK | wxICON_WARNING, aEditor );
    }
}


PCB_REPLAY_FRAME::PCB_REPLAY_FRAME( PCB_EDIT_FRAME* aEditor ) :
        JOURNAL_REPLAY_FRAME( aEditor,
                              wxString::Format( _( "Replay Edit History - %s" ),
                                                wxFileName( aEditor->GetBoard()->GetFileName() ).GetFullName() ),
                              EDIT_JOURNAL::EDITOR::PCB ),
        m_visibleLayers( aEditor->GetBoard()->GetVisibleLayers() ),
        m_visibleElements( aEditor->GetBoard()->GetVisibleElements() )
{
    // The ratsnest is a design aid, not part of the history.
    m_visibleElements.set( LAYER_RATSNEST, false );

    m_pcbCanvas = new PCB_DRAW_PANEL_GAL( this, wxID_ANY, wxDefaultPosition, wxSize( 800, 600 ), m_displayOptions,
                                          aEditor->GetCanvas()->GetBackend() );
    m_pcbCanvas->UpdateColors();
    finishLayout( m_pcbCanvas );
    m_pcbCanvas->StartDrawing();
}


void PCB_REPLAY_FRAME::clearHighlight()
{
    for( BOARD_ITEM* item : m_brightened )
    {
        item->ClearBrightened();
        m_pcbCanvas->GetView()->Update( item, KIGFX::REPAINT );
    }

    m_brightened.clear();
}


void PCB_REPLAY_FRAME::clearCanvas()
{
    for( BOARD_ITEM* item : m_brightened )
        item->ClearBrightened();

    m_brightened.clear();
    m_pcbCanvas->GetView()->Clear();
}


void PCB_REPLAY_FRAME::displayState( const std::vector<KIID>& aHighlight, bool aZoomToFit )
{
    BOARD* board = m_applier.GetBoard();

    board->SetVisibleLayers( m_visibleLayers );
    board->SetVisibleElements( m_visibleElements );

    for( const KIID& id : aHighlight )
    {
        if( BOARD_ITEM* item = board->ResolveItem( id, true ) )
        {
            item->SetBrightened();
            m_brightened.push_back( item );
        }
    }

    m_pcbCanvas->DisplayBoard( board );
    m_pcbCanvas->SyncLayersVisibility( board );

    // The replay board has no project, so its own visibility settings do nothing; apply the
    // editor's layer visibility to the view directly.  The ratsnest is never shown.
    KIGFX::VIEW* view = m_pcbCanvas->GetView();

    for( PCB_LAYER_ID layer : LSET::AllLayersMask().Seq() )
        view->SetLayerVisible( layer, m_visibleLayers.Contains( layer ) );

    view->SetLayerVisible( LAYER_RATSNEST, false );

    if( aZoomToFit )
    {
        zoomToFit( PCB_REPLAY_RENDERER::BoardExtents( board ) );
    }

    m_pcbCanvas->ForceRefresh();
}


std::unique_ptr<JOURNAL_FRAME_SOURCE> PCB_REPLAY_FRAME::createOffscreenSource( int aWidth, int aHeight )
{
    return std::make_unique<PCB_REPLAY_RENDERER>( m_applier, aWidth, aHeight );
}
