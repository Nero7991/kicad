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

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include <wx/image.h>
#include <wx/string.h>

#include <kiid.h>
#include <math/box2.h>

class JOURNAL_REPLAYER;


/**
 * Encodes frames into a video by piping raw RGB into an external ffmpeg process, started
 * directly (no shell) so the file name is passed as one argument.  When ffmpeg is not found
 * (see FindFfmpeg) it writes a numbered PNG sequence instead.  KiCad does not link libav.
 */
class JOURNAL_VIDEO_WRITER
{
public:
    ~JOURNAL_VIDEO_WRITER();

    /// @param aMessage receives a note about the output actually produced.
    bool Open( const wxString& aPath, int aWidth, int aHeight, int aFps, wxString* aMessage );
    bool AddFrame( const wxImage& aImage );
    bool Close();

    bool            IsPngSequence() const { return !m_pngDir.IsEmpty(); }
    const wxString& GetPngDir() const { return m_pngDir; }
    int             GetFrameCount() const { return m_frames; }

    static bool FfmpegAvailable();

    /**
     * Find the ffmpeg executable: the first one in the directories of aPathEnv, then in
     * aExtraDirs.  Apps started from the macOS Dock or Finder get a PATH without Homebrew's
     * folders, hence the extra ones.  @return its full path, or an empty string.
     */
    static std::string FindFfmpeg( const std::string& aPathEnv, const std::vector<std::string>& aExtraDirs );

    /// Where package managers install ffmpeg when it is not on the PATH.
    static std::vector<std::string> FfmpegFallbackDirs();

private:
#ifdef _WIN32
    FILE* m_pipe = nullptr;
#else
    int m_fd = -1;
    int m_pid = -1;
    void ( *m_oldSigpipe )( int ) = nullptr;
#endif
    wxString m_pngDir;
    int      m_width = 0;
    int      m_height = 0;
    int      m_frames = 0;
};


/// The editor-specific part of video export: framing and rendering the replayed design.
class JOURNAL_FRAME_SOURCE
{
public:
    virtual ~JOURNAL_FRAME_SOURCE() = default;

    /// Called before every replayer seek, while the previous model is still alive.
    virtual void BeforeSeek() {}

    /// Choose the sheet to draw, by its journal key (schematic only).
    virtual void SetSheet( const std::string& aKey ) {}

    /// Name of the sheet being drawn, for the caption; empty if there is only one.
    virtual wxString SheetName() { return wxEmptyString; }

    /// Extents of the design in its current replayed state (world units).
    virtual BOX2I Extents() = 0;

    /// Render the current state into a frame of the configured size.
    virtual wxImage Render( const BOX2I& aFraming, const std::vector<KIID>& aHighlight ) = 0;
};


struct JOURNAL_VIDEO_OPTIONS
{
    wxString path;
    int      width = 1920;
    int      height = 1080;
    int      fps = 30;
    double   eventsPerSecond = 10.0; ///< used when realTime is false
    bool     realTime = false;       ///< play at recorded pace, idle gaps capped at maxGap
    double   maxGap = 2.0;           ///< seconds
    bool     overlay = false;        ///< draw event label, time, sheet and counter
    bool     follow = false;         ///< show the sheet each event changed (schematic only)
    bool     skipUndone = false;     ///< leave out edits that were later undone
    double   minVisit = 1.0;         ///< seconds a sheet stays on screen when following
    int      fromIndex = 0;
    int      toIndex = -1; ///< -1: last event
};


/**
 * Drive aReplayer through its events and write one or more frames per event.
 * The camera is fixed to the union of the design extents over the whole range, so the view
 * never jumps; when following, each sheet has its own fixed camera.  Timing comes from the frame count, not the wall clock.
 *
 * @param aProgress called with (done, total); return false to cancel.
 */
bool ExportJournalVideo( JOURNAL_REPLAYER& aReplayer, JOURNAL_FRAME_SOURCE& aSource,
                         const JOURNAL_VIDEO_OPTIONS& aOptions, const std::function<bool( int, int )>& aProgress,
                         wxString* aMessage );


/**
 * The events from aFrom to aTo a video shows, by index.  With aSkipUndone, an undo hides
 * everything from the commit (or redo) it reverts up to itself: the design is then back where it
 * was before that edit, so what remains is still a continuous history.
 */
std::vector<int> JournalShownEvents( const JOURNAL_REPLAYER& aReplayer, int aFrom, int aTo, bool aSkipUndone );


/**
 * The sheet to show at each of aEvents when following the edits: the sheet the event changed.  It switches only when an event leaves the current sheet untouched, then to the
 * sheet with the most changes.  Events before the first edit show the first edited sheet.
 */
std::vector<std::string> JournalFollowedSheets( JOURNAL_REPLAYER& aReplayer, const std::vector<int>& aEvents );


/// Draw a caption strip at the bottom of aImage (headless; uses cairo, not wxDC).
void DrawJournalOverlay( wxImage& aImage, const wxString& aText );
