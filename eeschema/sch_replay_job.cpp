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

#include <sch_replay_job.h>

#include <wx/ffile.h>
#include <wx/filename.h>

#include <cli/exit_codes.h>
#include <jobs/job_replay.h>
#include <journal_replayer.h>
#include <journal_video.h>
#include <ki_exception.h>
#include <reporter.h>
#include <sch_journal_applier.h>
#include <sch_replay_renderer.h>


static int runSchReplayJob( JOB* aJob, REPORTER* aReporter )
{
    JOB_REPLAY* job = dynamic_cast<JOB_REPLAY*>( aJob );

    if( !job )
        return CLI::EXIT_CODES::ERR_UNKNOWN;

    JOURNAL_REPLAYER replayer( EDIT_JOURNAL::EDITOR::SCH );
    wxString         error;

    if( !replayer.Open( job->m_journalPath, &error ) )
    {
        aReporter->Report( error, RPT_SEVERITY_ERROR );
        return CLI::EXIT_CODES::ERR_INVALID_INPUT_FILE;
    }

    const std::vector<JOURNAL_EVENT>& events = replayer.GetEvents();

    if( job->m_list )
    {
        for( const JOURNAL_EVENT& event : events )
            aReporter->Report( JOURNAL_REPLAYER::DescribeEvent( event ), RPT_SEVERITY_INFO );

        aReporter->Report( wxString::Format( wxS( "%zu schematic events" ), events.size() ), RPT_SEVERITY_INFO );
    }

    if( job->m_outputPath.IsEmpty() && job->m_videoPath.IsEmpty() )
        return CLI::EXIT_CODES::SUCCESS;

    if( events.empty() )
    {
        aReporter->Report( wxS( "The journal has no schematic events." ), RPT_SEVERITY_ERROR );
        return CLI::EXIT_CODES::ERR_INVALID_INPUT_FILE;
    }

    int target = (int) events.size() - 1;

    if( job->m_toEvent >= 0 )
    {
        target = replayer.IndexOfEventId( job->m_toEvent );

        if( target < 0 )
        {
            aReporter->Report( wxString::Format( wxS( "Event %ld is not a schematic event of this "
                                                      "journal." ),
                                                 job->m_toEvent ),
                               RPT_SEVERITY_ERROR );
            return CLI::EXIT_CODES::ERR_ARGS;
        }
    }

    // The project folder holds the real design; replay output must never replace it.
    if( !job->m_outputPath.IsEmpty()
        && JournalSamePath( job->m_outputPath, wxFileName( job->m_journalPath ).GetPath() ) )
    {
        aReporter->Report( wxS( "The output folder is the project folder; choose another folder." ),
                           RPT_SEVERITY_ERROR );
        return CLI::EXIT_CODES::ERR_INVALID_OUTPUT_CONFLICT;
    }

    SCH_JOURNAL_APPLIER applier;
    replayer.SetApplier( &applier );

    if( !job->m_outputPath.IsEmpty() )
    {
        if( !replayer.SeekTo( target ) )
            aReporter->Report( wxS( "Some events did not apply cleanly." ), RPT_SEVERITY_WARNING );

        // A schematic is several files; --output names the directory that receives them.  Never
        // write outside it (sheets stored outside the project are skipped).
        for( const auto& [key, content] : applier.SaveState() )
        {
            wxString path;

            if( !JournalOutputPath( job->m_outputPath, key, &path ) )
            {
                aReporter->Report( wxString::Format( wxS( "Skipped %s: it is outside the output folder." ),
                                                     wxString::FromUTF8( key ) ),
                                   RPT_SEVERITY_WARNING );
                continue;
            }

            wxFileName::Mkdir( wxFileName( path ).GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

            if( !JournalWriteFile( path, content ) )
            {
                aReporter->Report( wxString::Format( wxS( "Cannot write %s" ), path ), RPT_SEVERITY_ERROR );
                return CLI::EXIT_CODES::ERR_INVALID_OUTPUT_CONFLICT;
            }
        }

        aReporter->Report( wxString::Format( wxS( "Wrote the schematic at event %lld to %s" ),
                                             (long long) events[target].id, job->m_outputPath ),
                           RPT_SEVERITY_ACTION );
    }

    if( !job->m_videoPath.IsEmpty() )
    {
        SCH_REPLAY_RENDERER renderer( applier, job->m_sheet.ToStdString( wxConvUTF8 ), job->m_width, job->m_height );

        JOURNAL_VIDEO_OPTIONS options;
        options.path = job->m_videoPath;
        options.width = job->m_width;
        options.height = job->m_height;
        options.fps = job->m_fps;
        options.eventsPerSecond = job->m_eventsPerSecond;
        options.realTime = job->m_realTime;
        options.overlay = job->m_overlay;
        options.skipUndone = job->m_skipUndone;
        options.follow = job->m_follow;
        options.toIndex = target;

        int lastPercent = -1;

        auto progress = [&]( int aDone, int aTotal )
        {
            int percent = aTotal ? 100 * aDone / aTotal : 100;

            if( percent / 10 != lastPercent / 10 )
            {
                aReporter->Report( wxString::Format( wxS( "Rendering %d%%" ), percent ), RPT_SEVERITY_INFO );
                lastPercent = percent;
            }

            return true;
        };

        wxString message;
        bool     ok = ExportJournalVideo( replayer, renderer, options, progress, &message );

        aReporter->Report( message, ok ? RPT_SEVERITY_ACTION : RPT_SEVERITY_ERROR );

        if( !ok )
            return CLI::EXIT_CODES::ERR_UNKNOWN;
    }

    return CLI::EXIT_CODES::SUCCESS;
}


int RunSchReplayJob( JOB* aJob, REPORTER* aReporter )
{
    try
    {
        return runSchReplayJob( aJob, aReporter );
    }
    catch( const std::exception& e )
    {
        aReporter->Report( wxString::Format( wxS( "Replay failed: %s" ), e.what() ), RPT_SEVERITY_ERROR );
    }
    catch( const IO_ERROR& e )
    {
        aReporter->Report( wxString::Format( wxS( "Replay failed: %s" ), e.What() ), RPT_SEVERITY_ERROR );
    }

    return CLI::EXIT_CODES::ERR_UNKNOWN;
}
