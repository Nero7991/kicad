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

#include <journal_replay_frame.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <set>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/datetime.h>
#include <wx/dialog.h>
#include <wx/filename.h>
#include <wx/filepicker.h>
#include <wx/listctrl.h>
#include <wx/msgdlg.h>
#include <wx/panel.h>
#include <wx/progdlg.h>
#include <wx/radiobox.h>
#include <wx/sizer.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>

#include <class_draw_panel_gal.h>
#include <eda_draw_frame.h>
#include <gal/color4d.h>
#include <gal/painter.h>
#include <view/view.h>


namespace
{
/// Playback speeds offered in the window and the export dialog.  0 means real time.
const double SPEEDS[] = { 1.0, 2.0, 5.0, 10.0, 30.0, 0.0 };
const int    DEFAULT_SPEED = 3;

/// Changed items stay brightened this long after each step.
const int HIGHLIGHT_MS = 400;


wxArrayString speedLabels()
{
    wxArrayString labels;

    for( double speed : SPEEDS )
    {
        if( speed > 0 )
            labels.Add( wxString::Format( _( "%g events/s" ), speed ) );
        else
            labels.Add( _( "Real time" ) );
    }

    return labels;
}


wxString eventLabel( const JOURNAL_EVENT& aEvent )
{
    wxString label = wxString::FromUTF8( aEvent.label );

    if( aEvent.kind == "undo" )
        return wxString::Format( _( "Undo: %s" ), label );

    if( aEvent.kind == "redo" )
        return wxString::Format( _( "Redo: %s" ), label );

    if( aEvent.kind == "snapshot" )
        return wxString::Format( _( "%s (snapshot)" ), label );

    return label;
}


/**
 * The OpenGL screenshot is the main buffer before the background is composited in, so empty
 * areas are transparent.  Flatten onto the canvas background.
 */
void flattenOnto( wxImage& aShot, const KIGFX::COLOR4D& aBackground )
{
    if( !aShot.HasAlpha() )
        return;

    unsigned char*       rgb = aShot.GetData();
    const unsigned char* alpha = aShot.GetAlpha();
    const double         bg[3] = { aBackground.r * 255, aBackground.g * 255, aBackground.b * 255 };

    for( int ii = 0; ii < aShot.GetWidth() * aShot.GetHeight(); ++ii )
    {
        double a = alpha[ii] / 255.0;

        for( int c = 0; c < 3; ++c )
            rgb[ii * 3 + c] = (unsigned char) ( rgb[ii * 3 + c] * a + bg[c] * ( 1.0 - a ) + 0.5 );
    }

    aShot.ClearAlpha();
}


/// Letterbox aShot into aWidth x aHeight, keeping its aspect ratio.
wxImage fitImage( const wxImage& aShot, int aWidth, int aHeight )
{
    double  scale = std::min( (double) aWidth / aShot.GetWidth(), (double) aHeight / aShot.GetHeight() );
    int     w = std::max( 1, (int) ( aShot.GetWidth() * scale ) );
    int     h = std::max( 1, (int) ( aShot.GetHeight() * scale ) );
    wxImage scaled = aShot.Scale( w, h, wxIMAGE_QUALITY_HIGH );
    wxImage out( aWidth, aHeight, false );

    // Fill with the canvas background so the bars blend in.
    out.SetRGB( wxRect( 0, 0, aWidth, aHeight ), aShot.GetRed( 0, 0 ), aShot.GetGreen( 0, 0 ), aShot.GetBlue( 0, 0 ) );
    out.Paste( scaled, ( aWidth - w ) / 2, ( aHeight - h ) / 2 );
    return out;
}
} // namespace


/// Virtual list of journal events: timestamp and label.
class JOURNAL_EVENT_LIST : public wxListCtrl
{
public:
    JOURNAL_EVENT_LIST( wxWindow* aParent, JOURNAL_REPLAY_FRAME* aFrame ) :
            wxListCtrl( aParent, wxID_ANY, wxDefaultPosition, wxSize( 320, -1 ),
                        wxLC_REPORT | wxLC_VIRTUAL | wxLC_SINGLE_SEL ),
            m_frame( aFrame )
    {
        AppendColumn( _( "Time" ), wxLIST_FORMAT_LEFT, 130 );
        AppendColumn( _( "Action" ), wxLIST_FORMAT_LEFT, 180 );
    }

    wxString OnGetItemText( long aItem, long aColumn ) const override
    {
        const std::vector<JOURNAL_EVENT>& events = m_frame->m_replayer.GetEvents();

        if( aItem < 0 || aItem >= (long) events.size() )
            return wxEmptyString;

        if( aColumn == 0 )
            return wxDateTime( (time_t) events[aItem].ts ).Format( wxS( "%Y-%m-%d %H:%M:%S" ) );

        return eventLabel( events[aItem] );
    }

private:
    JOURNAL_REPLAY_FRAME* m_frame;
};


/// What-you-see video frames: the replay window's own canvas, read back after each repaint.
class CANVAS_CAPTURE_SOURCE : public JOURNAL_FRAME_SOURCE
{
public:
    CANVAS_CAPTURE_SOURCE( JOURNAL_REPLAY_FRAME* aFrame, int aWidth, int aHeight ) :
            m_frame( aFrame ),
            m_width( aWidth ),
            m_height( aHeight )
    {
    }

    void BeforeSeek() override { m_frame->clearCanvas(); }

    // The camera is whatever the user set up in the window.
    BOX2I Extents() override { return BOX2I( VECTOR2I( 0, 0 ), VECTOR2I( 1, 1 ) ); }

    wxImage Render( const BOX2I& aFraming, const std::vector<KIID>& aHighlight ) override
    {
        m_frame->displayState( aHighlight, false );

        wxImage shot;

        if( !m_frame->m_canvas->GetScreenshot( shot ) || !shot.IsOk() )
            return wxImage();

        flattenOnto( shot, m_frame->m_canvas->GetView()->GetPainter()->GetSettings()->GetBackgroundColor() );

        m_frame->clearHighlight();
        return fitImage( shot, m_width, m_height );
    }

private:
    JOURNAL_REPLAY_FRAME* m_frame;
    int                   m_width;
    int                   m_height;
};


/// The offscreen renderer shares the window's model, so the canvas must let go before seeks.
class WINDOW_OFFSCREEN_SOURCE : public JOURNAL_FRAME_SOURCE
{
public:
    WINDOW_OFFSCREEN_SOURCE( std::function<void()> aClear, std::unique_ptr<JOURNAL_FRAME_SOURCE> aSource ) :
            m_clear( std::move( aClear ) ),
            m_source( std::move( aSource ) )
    {
    }

    void  BeforeSeek() override { m_clear(); }
    BOX2I Extents() override { return m_source->Extents(); }

    wxImage Render( const BOX2I& aFraming, const std::vector<KIID>& aHighlight ) override
    {
        return m_source->Render( aFraming, aHighlight );
    }

private:
    std::function<void()>                 m_clear;
    std::unique_ptr<JOURNAL_FRAME_SOURCE> m_source;
};


namespace
{
std::set<JOURNAL_REPLAY_FRAME*> s_replayFrames;
}


JOURNAL_REPLAY_FRAME::JOURNAL_REPLAY_FRAME( EDA_DRAW_FRAME* aOwner, const wxString& aTitle,
                                            EDIT_JOURNAL::EDITOR aEditor ) :
        wxFrame( nullptr, wxID_ANY, aTitle, wxDefaultPosition, wxSize( 1200, 800 ), wxDEFAULT_FRAME_STYLE ),
        m_owner( aOwner ),
        m_replayer( aEditor ),
        m_playTimer( this ),
        m_highlightTimer( this )
{
    if( aOwner )
    {
        const KIGFX::GAL_DISPLAY_OPTIONS& editorOptions = aOwner->GetGalDisplayOptions();
        m_displayOptions.antialiasing_mode = editorOptions.antialiasing_mode;
        m_displayOptions.m_scaleFactor = editorOptions.m_scaleFactor;
        SetPosition( aOwner->GetPosition() + wxPoint( 40, 40 ) );
    }

    s_replayFrames.insert( this );
    Bind( wxEVT_TIMER, &JOURNAL_REPLAY_FRAME::onTimer, this, m_playTimer.GetId() );
    Bind( wxEVT_TIMER, &JOURNAL_REPLAY_FRAME::onHighlightTimer, this, m_highlightTimer.GetId() );
}


JOURNAL_REPLAY_FRAME::~JOURNAL_REPLAY_FRAME()
{
    s_replayFrames.erase( this );
    m_playTimer.Stop();
    m_highlightTimer.Stop();
}


void JOURNAL_REPLAY_FRAME::CloseFor( wxWindow* aOwner )
{
    for( JOURNAL_REPLAY_FRAME* frame : s_replayFrames )
    {
        if( frame->m_owner != aOwner )
            continue;

        frame->m_owner = nullptr;
        frame->stopPlayback();
        frame->m_highlightTimer.Stop();
        frame->clearCanvas();
        frame->m_replayer.SetApplier( nullptr );
        frame->m_replayer.Close();
        frame->releaseModel();
        frame->Hide();
        frame->Destroy();
    }
}


void JOURNAL_REPLAY_FRAME::zoomToFit( const BOX2I& aBox )
{
    if( !m_canvas || aBox.GetWidth() <= 0 || aBox.GetHeight() <= 0 )
        return;

    KIGFX::VIEW* view = m_canvas->GetView();
    wxSize       client = m_canvas->GetClientSize();

    if( client.x <= 0 || client.y <= 0 )
        return;

    BOX2I box = aBox;
    box.Inflate( std::max( box.GetWidth(), box.GetHeight() ) / 20 );

    view->SetScale( 1.0 );
    VECTOR2D screen = view->ToWorld( VECTOR2D( client.x, client.y ), false );
    VECTOR2D size( box.GetWidth(), box.GetHeight() );
    double   scale = view->GetScale() / std::max( std::fabs( size.x / screen.x ), std::fabs( size.y / screen.y ) );

    if( std::isfinite( scale ) && scale > 0 )
        view->SetScale( scale );

    view->SetCenter( box.Centre() );
}


void JOURNAL_REPLAY_FRAME::finishLayout( EDA_DRAW_PANEL_GAL* aCanvas )
{
    m_canvas = aCanvas;

    wxPanel*    controls = new wxPanel( this );
    wxBoxSizer* bar = new wxBoxSizer( wxHORIZONTAL );

    auto button = [&]( const wxString& aLabel, const wxString& aTip, std::function<void()> aAction )
    {
        wxButton* btn = new wxButton( controls, wxID_ANY, aLabel, wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT );
        btn->SetToolTip( aTip );
        btn->Bind( wxEVT_BUTTON,
                   [aAction]( wxCommandEvent& )
                   {
                       aAction();
                   } );
        bar->Add( btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4 );
        return btn;
    };

    button( wxS( "|<" ), _( "First event" ),
            [this]()
            {
                stopPlayback();
                SeekTo( 0 );
            } );
    button( wxS( "<" ), _( "Previous event" ),
            [this]()
            {
                onStep( -1 );
            } );
    m_playButton = button( _( "Play" ), _( "Play or pause" ),
                           [this]()
                           {
                               wxCommandEvent dummy;
                               onPlayPause( dummy );
                           } );
    button( wxS( ">" ), _( "Next event" ),
            [this]()
            {
                onStep( 1 );
            } );
    button( wxS( ">|" ), _( "Last event" ),
            [this]()
            {
                stopPlayback();
                SeekTo( (int) m_replayer.GetEvents().size() - 1 );
            } );

    m_slider = new wxSlider( controls, wxID_ANY, 0, 0, 1 );
    m_slider->Bind( wxEVT_SLIDER, &JOURNAL_REPLAY_FRAME::onSlider, this );
    bar->Add( m_slider, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 8 );

    m_position = new wxStaticText( controls, wxID_ANY, wxS( "0 / 0" ) );
    bar->Add( m_position, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12 );

    m_speed = new wxChoice( controls, wxID_ANY, wxDefaultPosition, wxDefaultSize, speedLabels() );
    m_speed->SetSelection( DEFAULT_SPEED );
    m_speed->SetToolTip( _( "Playback speed; real time caps idle gaps at 2 s" ) );
    bar->Add( m_speed, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12 );

    wxButton* exportBtn = new wxButton( controls, wxID_ANY, _( "Export Video..." ) );
    exportBtn->Bind( wxEVT_BUTTON, &JOURNAL_REPLAY_FRAME::onExportVideo, this );
    bar->Add( exportBtn, 0, wxALIGN_CENTER_VERTICAL );

    wxBoxSizer* controlsSizer = new wxBoxSizer( wxVERTICAL );
    m_label = new wxStaticText( controls, wxID_ANY, wxEmptyString );
    controlsSizer->Add( m_label, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10 );
    controlsSizer->Add( bar, 0, wxEXPAND | wxALL, 10 );
    controls->SetSizer( controlsSizer );

    m_list = new JOURNAL_EVENT_LIST( this, this );
    m_list->Bind( wxEVT_LIST_ITEM_SELECTED, &JOURNAL_REPLAY_FRAME::onListSelect, this );

    wxBoxSizer* left = new wxBoxSizer( wxVERTICAL );
    left->Add( m_canvas, 1, wxEXPAND );
    left->Add( controls, 0, wxEXPAND );

    wxBoxSizer* main = new wxBoxSizer( wxHORIZONTAL );
    main->Add( left, 1, wxEXPAND );
    main->Add( m_list, 0, wxEXPAND );
    SetSizer( main );
    Layout();
}


bool JOURNAL_REPLAY_FRAME::OpenJournal( const wxString& aPath, wxString* aError )
{
    if( !m_replayer.Open( aPath, aError ) )
        return false;

    if( m_replayer.GetEvents().empty() )
    {
        if( aError )
            *aError = _( "The edit journal has no events for this editor yet." );

        return false;
    }

    m_replayer.SetApplier( applier() );

    int count = (int) m_replayer.GetEvents().size();
    m_slider->SetRange( 0, std::max( 1, count - 1 ) );
    m_list->SetItemCount( count );

    SeekTo( count - 1 );
    return true;
}


void JOURNAL_REPLAY_FRAME::SeekTo( int aIndex )
{
    const std::vector<JOURNAL_EVENT>& events = m_replayer.GetEvents();

    if( events.empty() )
        return;

    aIndex = std::clamp( aIndex, 0, (int) events.size() - 1 );

    m_highlightTimer.Stop();
    clearCanvas();
    m_replayer.SeekTo( aIndex );

    std::vector<KIID> changed;

    for( const JOURNAL_ITEM_STATE& state : m_replayer.StatesForEvent( aIndex ) )
        changed.emplace_back( wxString::FromUTF8( state.kiid ) );

    displayState( changed, m_firstDisplay );
    m_firstDisplay = false;

    if( !changed.empty() )
        m_highlightTimer.StartOnce( HIGHLIGHT_MS );

    updateControls();
}


void JOURNAL_REPLAY_FRAME::updateControls()
{
    int                               index = m_replayer.GetPosition();
    const std::vector<JOURNAL_EVENT>& events = m_replayer.GetEvents();

    if( index < 0 || index >= (int) events.size() )
        return;

    m_slider->SetValue( index );
    m_position->SetLabel( wxString::Format( wxS( "%d / %d" ), index + 1, (int) events.size() ) );
    m_label->SetLabel( wxString::Format( wxS( "%s    %s" ),
                                         wxDateTime( (time_t) events[index].ts ).FormatISOCombined( ' ' ),
                                         eventLabel( events[index] ) ) );

    long selected = m_list->GetNextItem( -1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED );

    if( selected != index )
    {
        m_list->SetItemState( index, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED,
                              wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED );
        m_list->EnsureVisible( index );
    }

    m_playButton->SetLabel( m_playing ? _( "Pause" ) : _( "Play" ) );
    GetSizer()->Layout();
}


double JOURNAL_REPLAY_FRAME::secondsPerEvent( int aIndex ) const
{
    double speed = SPEEDS[std::max( 0, m_speed->GetSelection() )];

    if( speed > 0 )
        return 1.0 / speed;

    const std::vector<JOURNAL_EVENT>& events = m_replayer.GetEvents();

    if( aIndex + 1 < (int) events.size() )
        return std::clamp( events[aIndex + 1].ts - events[aIndex].ts, 0.02, 2.0 );

    return 1.0;
}


void JOURNAL_REPLAY_FRAME::scheduleNext()
{
    m_playTimer.StartOnce( std::max( 15, (int) ( 1000 * secondsPerEvent( GetCurrentIndex() ) ) ) );
}


void JOURNAL_REPLAY_FRAME::stopPlayback()
{
    m_playing = false;
    m_playTimer.Stop();
    updateControls();
}


void JOURNAL_REPLAY_FRAME::onPlayPause( wxCommandEvent& aEvent )
{
    if( m_playing )
    {
        stopPlayback();
        return;
    }

    // Playing from the end starts over.
    if( GetCurrentIndex() >= (int) m_replayer.GetEvents().size() - 1 )
        SeekTo( 0 );

    m_playing = true;
    updateControls();
    scheduleNext();
}


void JOURNAL_REPLAY_FRAME::onTimer( wxTimerEvent& aEvent )
{
    if( !m_playing )
        return;

    int next = GetCurrentIndex() + 1;

    if( next >= (int) m_replayer.GetEvents().size() )
    {
        stopPlayback();
        return;
    }

    SeekTo( next );
    scheduleNext();
}


void JOURNAL_REPLAY_FRAME::onHighlightTimer( wxTimerEvent& aEvent )
{
    clearHighlight();
    m_canvas->Refresh();
}


void JOURNAL_REPLAY_FRAME::onStep( int aDelta )
{
    stopPlayback();
    SeekTo( GetCurrentIndex() + aDelta );
}


void JOURNAL_REPLAY_FRAME::onSlider( wxCommandEvent& aEvent )
{
    stopPlayback();
    SeekTo( m_slider->GetValue() );
}


void JOURNAL_REPLAY_FRAME::onListSelect( wxListEvent& aEvent )
{
    if( aEvent.GetIndex() != GetCurrentIndex() )
    {
        stopPlayback();
        SeekTo( (int) aEvent.GetIndex() );
    }
}


std::unique_ptr<JOURNAL_FRAME_SOURCE> JOURNAL_REPLAY_FRAME::CreateCanvasCaptureSource( int aWidth, int aHeight )
{
    return std::make_unique<CANVAS_CAPTURE_SOURCE>( this, aWidth, aHeight );
}


void JOURNAL_REPLAY_FRAME::onExportVideo( wxCommandEvent& aEvent )
{
    stopPlayback();

    wxDialog         dlg( this, wxID_ANY, _( "Export Video" ) );
    wxBoxSizer*      top = new wxBoxSizer( wxVERTICAL );
    wxFlexGridSizer* grid = new wxFlexGridSizer( 2, 8, 12 );
    grid->AddGrowableCol( 1 );

    auto label = [&]( const wxString& aText )
    {
        grid->Add( new wxStaticText( &dlg, wxID_ANY, aText ), 0, wxALIGN_CENTER_VERTICAL );
    };

    label( _( "File:" ) );
    wxFilePickerCtrl* file = new wxFilePickerCtrl( &dlg, wxID_ANY, wxEmptyString, _( "Save Video" ),
                                                   _( "MP4 video (*.mp4)|*.mp4" ), wxDefaultPosition, wxSize( 360, -1 ),
                                                   wxFLP_SAVE | wxFLP_OVERWRITE_PROMPT | wxFLP_USE_TEXTCTRL );
    grid->Add( file, 1, wxEXPAND );

    label( _( "Renderer:" ) );
    wxArrayString renderers;
    renderers.Add( _( "Canvas capture (zoom, layers and colors as shown)" ) );
    renderers.Add( _( "Offscreen (fixed framing of the whole design)" ) );
    wxRadioBox* renderer = new wxRadioBox( &dlg, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, renderers,
                                           1, wxRA_SPECIFY_COLS );
    renderer->SetSelection( m_canvas->GetBackend() == EDA_DRAW_PANEL_GAL::GAL_TYPE_OPENGL ? 0 : 1 );
    grid->Add( renderer, 1, wxEXPAND );

    label( _( "Size:" ) );
    wxBoxSizer* sizeRow = new wxBoxSizer( wxHORIZONTAL );
    wxSpinCtrl* width = new wxSpinCtrl( &dlg, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                        wxSP_ARROW_KEYS, 64, 7680, 1920 );
    wxSpinCtrl* height = new wxSpinCtrl( &dlg, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                         wxSP_ARROW_KEYS, 64, 4320, 1080 );
    sizeRow->Add( width );
    sizeRow->Add( new wxStaticText( &dlg, wxID_ANY, wxS( " x " ) ), 0, wxALIGN_CENTER_VERTICAL );
    sizeRow->Add( height );
    grid->Add( sizeRow );

    label( _( "Frame rate:" ) );
    wxSpinCtrl* fps = new wxSpinCtrl( &dlg, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS,
                                      1, 120, 30 );
    grid->Add( fps );

    label( _( "Speed:" ) );
    wxChoice* speed = new wxChoice( &dlg, wxID_ANY, wxDefaultPosition, wxDefaultSize, speedLabels() );
    speed->SetSelection( m_speed->GetSelection() );
    grid->Add( speed );

    grid->AddSpacer( 0 );
    wxCheckBox* overlay = new wxCheckBox( &dlg, wxID_ANY, _( "Show event label, time and counter" ) );
    overlay->SetValue( true );
    grid->Add( overlay );

    grid->AddSpacer( 0 );
    wxCheckBox* upToHere = new wxCheckBox( &dlg, wxID_ANY, _( "Stop at the current event" ) );
    grid->Add( upToHere );

    top->Add( grid, 1, wxEXPAND | wxALL, 16 );
    top->Add( dlg.CreateStdDialogButtonSizer( wxOK | wxCANCEL ), 0, wxEXPAND | wxALL, 12 );
    dlg.SetSizerAndFit( top );

    if( dlg.ShowModal() != wxID_OK || file->GetPath().IsEmpty() )
        return;

    JOURNAL_VIDEO_OPTIONS options;
    options.path = file->GetPath();

    if( !options.path.Lower().EndsWith( wxS( ".mp4" ) ) )
    {
        options.path += wxS( ".mp4" );

        // The picker only asked about the name as typed.
        if( wxFileName::FileExists( options.path )
            && wxMessageBox( wxString::Format( _( "%s already exists.  Replace it?" ), options.path ),
                             _( "Export Video" ), wxYES_NO | wxICON_QUESTION, this )
                       != wxYES )
        {
            return;
        }
    }

    options.width = width->GetValue() & ~1;
    options.height = height->GetValue() & ~1;
    options.fps = fps->GetValue();
    options.overlay = overlay->GetValue();

    double chosenSpeed = SPEEDS[std::max( 0, speed->GetSelection() )];
    options.realTime = chosenSpeed <= 0;
    options.eventsPerSecond = chosenSpeed > 0 ? chosenSpeed : 10.0;

    int returnTo = GetCurrentIndex();

    if( upToHere->GetValue() )
        options.toIndex = returnTo;

    std::unique_ptr<JOURNAL_FRAME_SOURCE> source;

    if( renderer->GetSelection() == 0 )
    {
        if( m_canvas->GetBackend() != EDA_DRAW_PANEL_GAL::GAL_TYPE_OPENGL )
        {
            wxMessageBox( _( "Canvas capture needs the accelerated (OpenGL) canvas.  Use the "
                             "offscreen renderer instead." ),
                          _( "Export Video" ), wxOK | wxICON_INFORMATION, this );
            return;
        }

        source = CreateCanvasCaptureSource( options.width, options.height );
    }
    else
    {
        source = std::make_unique<WINDOW_OFFSCREEN_SOURCE>(
                [this]()
                {
                    clearCanvas();
                },
                createOffscreenSource( options.width, options.height ) );
    }

    wxProgressDialog progress( _( "Export Video" ), _( "Rendering frames..." ), 1000, this,
                               wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_ELAPSED_TIME | wxPD_REMAINING_TIME );

    wxString message;
    bool     ok = false;

    try
    {
        ok = ExportJournalVideo(
                m_replayer, *source, options,
                [&]( int aDone, int aTotal )
                {
                    int value = aTotal ? 1000 * aDone / aTotal : 1000;
                    return progress.Update( std::min( value, 999 ) );
                },
                &message );
    }
    catch( const std::exception& e )
    {
        // E.g. no memory for a frame of this size.
        message = wxString::Format( _( "Video export failed: %s" ), e.what() );
    }

    progress.Hide();
    source.reset();

    // A cancelled or failed export leaves an unplayable file.
    if( !ok && wxFileName::FileExists( options.path ) )
        wxRemoveFile( options.path );

    // Put the window back where the user was.
    SeekTo( returnTo );

    if( message.IsEmpty() )
        message = ok ? _( "Video exported." ) : _( "Video export cancelled." );

    wxMessageBox( message, _( "Export Video" ), wxOK | ( ok ? wxICON_INFORMATION : wxICON_WARNING ), this );
}
