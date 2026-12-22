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

#include "command_replay.h"

#include <cli/exit_codes.h>
#include <jobs/job_replay.h>
#include <kiway.h>
#include <string_utils.h>
#include <wx/crt.h>
#include <wx/file.h>

#define ARG_LIST "--list"
#define ARG_TO_EVENT "--to-event"
#define ARG_VIDEO "--video"
#define ARG_FPS "--fps"
#define ARG_SIZE "--size"
#define ARG_EVENTS_PER_SECOND "--events-per-second"
#define ARG_REAL_TIME "--real-time"
#define ARG_OVERLAY "--overlay"
#define ARG_NO_REFILL "--no-refill"
#define ARG_SHEET "--sheet"
#define ARG_FOLLOW "--follow"
#define ARG_SKIP_UNDONE "--skip-undone"


CLI::REPLAY_COMMAND::REPLAY_COMMAND( bool aIsBoard ) :
        COMMAND( "replay" ),
        m_isBoard( aIsBoard )
{
    addCommonArgs( true, true, IO_TYPE::FILE, aIsBoard ? IO_TYPE::FILE : IO_TYPE::DIRECTORY );

    m_argParser.add_description(
            UTF8STDSTR( aIsBoard ? _( "Replay the board events of an edit journal (.kicad_journal)" )
                                 : _( "Replay the schematic events of an edit journal (.kicad_journal)" ) ) );

    m_argParser.add_argument( ARG_LIST ).help( UTF8STDSTR( _( "List the journal events and exit" ) ) ).flag();

    m_argParser.add_argument( ARG_TO_EVENT )
            .default_value( -1 )
            .scan<'i', int>()
            .help( UTF8STDSTR( _( "Event id to stop at (see --list); default is the last event" ) ) )
            .metavar( "ID" );

    m_argParser.add_argument( ARG_VIDEO )
            .default_value( std::string() )
            .help( UTF8STDSTR( _( "Export a video of the replay (MP4 through ffmpeg; PNG frames "
                                  "if ffmpeg is not found)" ) ) )
            .metavar( "FILE" );

    m_argParser.add_argument( ARG_FPS ).default_value( 30 ).scan<'i', int>().help(
            UTF8STDSTR( _( "Video frame rate" ) ) );

    m_argParser.add_argument( ARG_SIZE )
            .default_value( std::string( "1920x1080" ) )
            .help( UTF8STDSTR( _( "Video size as WIDTHxHEIGHT" ) ) )
            .metavar( "WxH" );

    m_argParser.add_argument( ARG_EVENTS_PER_SECOND )
            .default_value( 10.0 )
            .scan<'g', double>()
            .help( UTF8STDSTR( _( "Playback speed in events per second" ) ) );

    m_argParser.add_argument( ARG_REAL_TIME )
            .help( UTF8STDSTR( _( "Play at the recorded pace, idle gaps capped at 2 s" ) ) )
            .flag();

    m_argParser.add_argument( ARG_OVERLAY )
            .help( UTF8STDSTR( _( "Draw the event label, time, sheet and counter on each frame" ) ) )
            .flag();

    m_argParser.add_argument( ARG_SKIP_UNDONE )
            .help( UTF8STDSTR( _( "Leave edits that were later undone, and their undo, out of the video" ) ) )
            .flag();

    if( aIsBoard )
    {
        m_argParser.add_argument( ARG_NO_REFILL )
                .help( UTF8STDSTR( _( "Do not refill zones (faster; zones changed after the last "
                                      "snapshot are drawn unfilled)" ) ) )
                .flag();
    }
    else
    {
        m_argParser.add_argument( ARG_SHEET )
                .default_value( std::string( "/" ) )
                .help( UTF8STDSTR( _( "Sheet file to render, relative to the project; '/' is the "
                                      "root sheet" ) ) )
                .metavar( "FILE" );

        m_argParser.add_argument( ARG_FOLLOW )
                .help( UTF8STDSTR( _( "Show the sheet each event changed, so one video covers the "
                                      "whole schematic; not with --sheet" ) ) )
                .flag();
    }
}


/// Largest video side; 8K.  Larger frames need gigabytes per frame buffer.
static constexpr int MAX_VIDEO_SIZE = 8192;


int CLI::REPLAY_COMMAND::doPerform( KIWAY& aKiway )
{
    auto job = std::make_unique<JOB_REPLAY>( m_isBoard ? "pcb_replay" : "sch_replay" );

    job->m_journalPath = m_argInput;
    job->m_outputPath = m_argOutput;
    job->m_list = m_argParser.get<bool>( ARG_LIST );
    job->m_toEvent = m_argParser.get<int>( ARG_TO_EVENT );
    job->m_videoPath = From_UTF8( m_argParser.get<std::string>( ARG_VIDEO ).c_str() );
    job->m_fps = m_argParser.get<int>( ARG_FPS );
    job->m_eventsPerSecond = m_argParser.get<double>( ARG_EVENTS_PER_SECOND );
    job->m_realTime = m_argParser.get<bool>( ARG_REAL_TIME );
    job->m_overlay = m_argParser.get<bool>( ARG_OVERLAY );
    job->m_skipUndone = m_argParser.get<bool>( ARG_SKIP_UNDONE );

    if( m_isBoard )
        job->m_refillZones = !m_argParser.get<bool>( ARG_NO_REFILL );
    else
    {
        job->m_sheet = From_UTF8( m_argParser.get<std::string>( ARG_SHEET ).c_str() );
        job->m_follow = m_argParser.get<bool>( ARG_FOLLOW );

        if( job->m_follow && m_argParser.is_used( ARG_SHEET ) )
        {
            wxFprintf( stderr, _( "--follow and --sheet cannot be used together\n" ) );
            return EXIT_CODES::ERR_ARGS;
        }
    }

    wxString size = From_UTF8( m_argParser.get<std::string>( ARG_SIZE ).c_str() );
    long     width = 0;
    long     height = 0;

    if( !size.BeforeFirst( 'x' ).ToLong( &width ) || !size.AfterFirst( 'x' ).ToLong( &height ) || width < 16
        || height < 16 || width > MAX_VIDEO_SIZE || height > MAX_VIDEO_SIZE )
    {
        wxFprintf( stderr, _( "Invalid --size '%s'; expected WIDTHxHEIGHT, each 16 to %d\n" ), size, MAX_VIDEO_SIZE );
        return EXIT_CODES::ERR_ARGS;
    }

    if( job->m_fps < 1 || job->m_fps > 240 )
    {
        wxFprintf( stderr, _( "Invalid --fps %d; expected 1 to 240\n" ), job->m_fps );
        return EXIT_CODES::ERR_ARGS;
    }

    // Also rejects NaN.
    if( !( job->m_eventsPerSecond >= 0.1 && job->m_eventsPerSecond <= 1000.0 ) )
    {
        wxFprintf( stderr, _( "Invalid --events-per-second; expected 0.1 to 1000\n" ) );
        return EXIT_CODES::ERR_ARGS;
    }

    // H.264 in yuv420p needs even dimensions.
    job->m_width = (int) width & ~1;
    job->m_height = (int) height & ~1;

    if( !wxFile::Exists( job->m_journalPath ) )
    {
        wxFprintf( stderr, _( "Journal file does not exist or is not accessible\n" ) );
        return EXIT_CODES::ERR_INVALID_INPUT_FILE;
    }

    if( !job->m_list && job->m_outputPath.IsEmpty() && job->m_videoPath.IsEmpty() )
    {
        wxFprintf( stderr, _( "Nothing to do: give --list, --output or --video\n" ) );
        return EXIT_CODES::ERR_ARGS;
    }

    return aKiway.ProcessJob( m_isBoard ? KIWAY::FACE_PCB : KIWAY::FACE_SCH, job.get() );
}
