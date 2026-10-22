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

#pragma once

#include <memory>
#include <vector>

#include <wx/frame.h>
#include <wx/timer.h>

#include <gal/gal_display_options.h>
#include <journal_replayer.h>
#include <journal_video.h>

class EDA_DRAW_FRAME;
class EDA_DRAW_PANEL_GAL;
class wxBitmapButton;
class wxButton;
class wxChoice;
class wxListCtrl;
class wxListEvent;
class wxSlider;
class wxStaticText;
class JOURNAL_EVENT_LIST;


/**
 * Read-only window that replays an edit journal on a private copy of the design.
 *
 * The base class owns the replayer, the timeline controls, the event list and video export.
 * Editor subclasses supply the canvas and put the replayed design on it.  Nothing here touches
 * the user's open design, and replay never writes to the journal.
 *
 * The window is deliberately not a child of the editor: a canvas looks up its owning editor
 * through its parents, and a replay canvas bound to the live editor would reset its tools and
 * write its view state.  The editor closes its replay windows with CloseFor().
 */
class JOURNAL_REPLAY_FRAME : public wxFrame
{
public:
    JOURNAL_REPLAY_FRAME( EDA_DRAW_FRAME* aOwner, const wxString& aTitle, EDIT_JOURNAL::EDITOR aEditor );
    ~JOURNAL_REPLAY_FRAME() override;

    /// Close every replay window opened from aOwner.  Called when the editor goes away or is
    /// about to open another project; the replayed models are released immediately.
    static void CloseFor( wxWindow* aOwner );

    /// Open the journal and show its last event.  @return false (with aError) on failure.
    bool OpenJournal( const wxString& aPath, wxString* aError );

    void SeekTo( int aIndex );

    JOURNAL_REPLAYER& GetReplayer() { return m_replayer; }
    int               GetCurrentIndex() const { return m_replayer.GetPosition(); }

    /// Frame source that captures what the canvas shows (zoom, layers, colors, highlight).
    std::unique_ptr<JOURNAL_FRAME_SOURCE> CreateCanvasCaptureSource( int aWidth, int aHeight );

protected:
    /// Build the controls around aCanvas.  Subclasses call this from their constructor.
    void finishLayout( EDA_DRAW_PANEL_GAL* aCanvas );

    /// Show aBox (world units) with a 5% margin, measured against the canvas's client size
    /// like the editors' Zoom to Fit (the GAL's own screen size can lag behind).
    void zoomToFit( const BOX2I& aBox );

    virtual JOURNAL_APPLIER* applier() = 0;

    /// Drop every replayed item from the canvas; called before the replayer changes the model.
    virtual void clearCanvas() = 0;

    /// Put the replayed design on the canvas, brightening aHighlight.
    virtual void displayState( const std::vector<KIID>& aHighlight, bool aZoomToFit ) = 0;

    /// Clear the brightening set by displayState().
    virtual void clearHighlight() = 0;

    /// Offscreen renderer for video export, sharing this window's replayed model.
    virtual std::unique_ptr<JOURNAL_FRAME_SOURCE> createOffscreenSource( int aWidth, int aHeight ) = 0;

    /// Free the replayed model now (the window itself is destroyed later, on idle).  Needed
    /// when it holds process-wide state such as a loaded project.
    virtual void releaseModel() {}

    EDA_DRAW_PANEL_GAL* m_canvas = nullptr;

    /// The replay canvas's own display options, so it never subscribes to the editor's.
    KIGFX::GAL_DISPLAY_OPTIONS m_displayOptions;

private:
    void onPlayPause( wxCommandEvent& aEvent );
    void onStep( int aDelta );
    void onSlider( wxCommandEvent& aEvent );
    void onListSelect( wxListEvent& aEvent );
    void onTimer( wxTimerEvent& aEvent );
    void onHighlightTimer( wxTimerEvent& aEvent );
    void onExportVideo( wxCommandEvent& aEvent );

    void   updateControls();
    void   scheduleNext();
    double secondsPerEvent( int aIndex ) const;
    void   stopPlayback();

private:
    friend class JOURNAL_EVENT_LIST;
    friend class CANVAS_CAPTURE_SOURCE;

    wxWindow*        m_owner = nullptr;
    JOURNAL_REPLAYER m_replayer;
    bool             m_firstDisplay = true;
    bool             m_playing = false;

    wxTimer m_playTimer;
    wxTimer m_highlightTimer;

    wxButton*           m_playButton = nullptr;
    wxSlider*           m_slider = nullptr;
    wxStaticText*       m_position = nullptr;
    wxStaticText*       m_label = nullptr;
    wxChoice*           m_speed = nullptr;
    JOURNAL_EVENT_LIST* m_list = nullptr;
};
