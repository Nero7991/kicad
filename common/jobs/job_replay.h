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

#include <kicommon.h>
#include "job.h"

/**
 * Replay an edit journal (kicad-cli pcb replay / sch replay): list its events, rebuild the
 * design at one event, or export a video.  Type is "pcb_replay" or "sch_replay".
 */
class KICOMMON_API JOB_REPLAY : public JOB
{
public:
    JOB_REPLAY( const std::string& aType );

    wxString m_journalPath;
    bool     m_list;
    long     m_toEvent;    ///< journal event id; -1 for the last event
    wxString m_outputPath; ///< board file, or directory for a schematic
    wxString m_videoPath;
    int      m_fps;
    int      m_width;
    int      m_height;
    double   m_eventsPerSecond;
    bool     m_realTime;
    bool     m_overlay;
    bool     m_refillZones;
    wxString m_sheet;      ///< schematic sheet file to render, relative to the project
    bool     m_skipUndone; ///< video: leave out edits that were later undone
    bool     m_follow;     ///< show the schematic sheet each event changed instead of m_sheet
};
