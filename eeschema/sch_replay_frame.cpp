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

#include <sch_replay_frame.h>

#include <wx/filename.h>
#include <wx/msgdlg.h>

#include <bitmaps.h>
#include <core/kicad_algo.h>
#include <project.h>
#include <gal/graphics_abstraction_layer.h>
#include <gal/painter.h>
#include <sch_draw_panel.h>
#include <settings/color_settings.h>
#include <sch_edit_frame.h>
#include <sch_edit_journal.h>
#include <sch_replay_renderer.h>
#include <sch_screen.h>
#include <sch_view.h>
#include <schematic.h>
#include <tool/action_menu.h>


namespace
{
const int ID_REPLAY_EDIT_HISTORY = wxWindow::NewControlId();

SCH_EDIT_FRAME* s_editor = nullptr;


wxString journalPath( SCH_EDIT_FRAME* aEditor )
{
    wxString project = aEditor->Prj().GetProjectFullName();
    return project.IsEmpty() ? wxString() : EDIT_JOURNAL::JournalPathForProject( project );
}


void onMenu( wxCommandEvent& aEvent )
{
    if( s_editor )
        SCH_REPLAY_FRAME::Show( s_editor );
}


void onUpdateUI( wxUpdateUIEvent& aEvent )
{
    aEvent.Enable( s_editor && wxFileName::FileExists( journalPath( s_editor ) ) );
}
} // namespace


void SCH_REPLAY_FRAME::AddMenuItem( ACTION_MENU* aFileMenu, SCH_EDIT_FRAME* aEditor )
{
    s_editor = aEditor;

    aFileMenu->Add( _( "Replay Edit History..." ),
                    _( "Play back the edit journal of this schematic, step by step or as a video" ),
                    ID_REPLAY_EDIT_HISTORY, BITMAPS::recent );

    // Menus are rebuilt (e.g. on language change); bind exactly once.
    aEditor->Unbind( wxEVT_MENU, &onMenu, ID_REPLAY_EDIT_HISTORY );
    aEditor->Unbind( wxEVT_UPDATE_UI, &onUpdateUI, ID_REPLAY_EDIT_HISTORY );
    aEditor->Bind( wxEVT_MENU, &onMenu, ID_REPLAY_EDIT_HISTORY );
    aEditor->Bind( wxEVT_UPDATE_UI, &onUpdateUI, ID_REPLAY_EDIT_HISTORY );
}


void SCH_REPLAY_FRAME::Show( SCH_EDIT_FRAME* aEditor )
{
    wxString path = journalPath( aEditor );

    if( path.IsEmpty() || !wxFileName::FileExists( path ) )
    {
        wxMessageBox( _( "This project has no edit journal yet.  Enable \"edit_journal.enabled\" "
                         "in the common preferences, or start KiCad with KICAD_EDIT_JOURNAL=1, "
                         "then reopen the schematic." ),
                      _( "Replay Edit History" ), wxOK | wxICON_INFORMATION, aEditor );
        return;
    }

    if( EDIT_JOURNAL* journal = SCH_EDIT_JOURNAL::GetJournal() )
        journal->Flush();

    SCH_REPLAY_FRAME* frame = new SCH_REPLAY_FRAME( aEditor );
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


SCH_REPLAY_FRAME::SCH_REPLAY_FRAME( SCH_EDIT_FRAME* aEditor ) :
        JOURNAL_REPLAY_FRAME( aEditor,
                              wxString::Format( _( "Replay Edit History - %s" ), aEditor->Prj().GetProjectName() ),
                              EDIT_JOURNAL::EDITOR::SCH )
{
    m_schCanvas = new SCH_DRAW_PANEL( this, wxID_ANY, wxDefaultPosition, wxSize( 800, 600 ), m_displayOptions,
                                      aEditor->GetCanvas()->GetBackend() );

    // Without an owning editor the canvas starts with the default theme; use the editor's.
    if( COLOR_SETTINGS* colors = aEditor->GetColorSettings() )
    {
        KIGFX::RENDER_SETTINGS* settings = m_schCanvas->GetView()->GetPainter()->GetSettings();
        settings->LoadColors( colors );
        m_schCanvas->GetGAL()->SetClearColor( settings->GetBackgroundColor() );
    }

    finishLayout( m_schCanvas );
    m_schCanvas->StartDrawing();
}


void SCH_REPLAY_FRAME::clearHighlight()
{
    for( SCH_ITEM* item : m_brightened )
    {
        item->ClearBrightened();
        m_schCanvas->GetView()->Update( item, KIGFX::REPAINT );
    }

    m_brightened.clear();
}


void SCH_REPLAY_FRAME::clearCanvas()
{
    for( SCH_ITEM* item : m_brightened )
        item->ClearBrightened();

    m_brightened.clear();
    m_schCanvas->GetView()->Clear();
}


void SCH_REPLAY_FRAME::displayState( const std::vector<KIID>& aHighlight, bool aZoomToFit )
{
    SCHEMATIC* schematic = m_applier.GetSchematic();

    if( !schematic )
        return;

    // Follow the edit: show the screen holding the first changed item.
    SCH_SCREEN* shown = nullptr;
    SCH_SCREENS screens( schematic->Root() );

    for( SCH_SCREEN* screen = screens.GetFirst(); screen && !shown && !aHighlight.empty(); screen = screens.GetNext() )
    {
        for( SCH_ITEM* item : screen->Items() )
        {
            if( item->m_Uuid == aHighlight.front() )
            {
                shown = screen;
                break;
            }
        }
    }

    std::string key = shown ? SCH_EDIT_JOURNAL::ScreenKey( shown, *schematic ) : m_sheetKey;

    if( !shown )
        shown = key.empty() ? schematic->RootScreen() : m_applier.FindScreen( key );

    if( !shown )
    {
        shown = schematic->RootScreen();
        key.clear();
    }

    bool sheetChanged = key != m_sheetKey;
    m_sheetKey = key;

    for( SCH_ITEM* item : shown->Items() )
    {
        if( alg::contains( aHighlight, item->m_Uuid ) )
        {
            item->SetBrightened();
            m_brightened.push_back( item );
        }
    }

    m_schCanvas->DisplaySheet( shown );

    if( aZoomToFit || sheetChanged )
    {
        zoomToFit( SCH_REPLAY_RENDERER::ScreenExtents( shown ) );
    }

    m_schCanvas->ForceRefresh();
}


std::unique_ptr<JOURNAL_FRAME_SOURCE> SCH_REPLAY_FRAME::createOffscreenSource( int aWidth, int aHeight )
{
    return std::make_unique<SCH_REPLAY_RENDERER>( m_applier, m_sheetKey.empty() ? "/" : m_sheetKey, aWidth, aHeight );
}
