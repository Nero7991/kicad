/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <api/api_handler_journal.h>
#include <api/journal_feed.h>

#include <atomic>

#include <wx/filename.h>
#include <wx/process.h>
#include <wx/stdpaths.h>
#include <wx/utils.h>

#include <eda_base_frame.h>
#include <ki_exception.h>
#include <tool/actions.h>
#include <tool/tool_manager.h>
#include <journal_replayer.h>

using kiapi::common::types::DocumentSpecifier;


namespace
{
/// Flushing waits for the writer thread; it normally takes milliseconds.
constexpr int FLUSH_TIMEOUT_MS = 5000;

/// Output kept from kicad-cli; it prints a few lines per video.
constexpr size_t MAX_OUTPUT = 64 * 1024;

std::atomic<uint32_t> s_nextJobId{ 1 };


ApiResponseStatus badRequest( const std::string& aMessage )
{
    ApiResponseStatus e;
    e.set_status( ApiStatusCode::AS_BAD_REQUEST );
    e.set_error_message( aMessage );
    return e;
}


JournalEventKind kindOf( const std::string& aKind )
{
    if( aKind == "commit" )
        return JEK_COMMIT;

    if( aKind == "undo" )
        return JEK_UNDO;

    if( aKind == "redo" )
        return JEK_REDO;

    if( aKind == "snapshot" )
        return JEK_SNAPSHOT;

    return JEK_UNKNOWN;
}


JournalChangeType changeTypeOf( const std::string& aChange )
{
    if( aChange == "add" )
        return JCT_ADD;

    if( aChange == "modify" )
        return JCT_MODIFY;

    if( aChange == "delete" )
        return JCT_DELETE;

    return JCT_UNKNOWN;
}


void packEvent( const JOURNAL_EVENT& aEvent, JournalEvent* aOut )
{
    aOut->set_id( aEvent.id );
    aOut->set_timestamp( aEvent.ts );
    aOut->set_kind( kindOf( aEvent.kind ) );
    aOut->set_label( aEvent.label );
    aOut->set_ref_event_id( aEvent.ref );
}


void appendOutput( wxInputStream* aStream, std::string& aOutput )
{
    if( !aStream )
        return;

    char buffer[4096];

    while( aStream->CanRead() )
    {
        aStream->Read( buffer, sizeof( buffer ) );
        size_t count = aStream->LastRead();

        if( count == 0 )
            break;

        if( aOutput.size() < MAX_OUTPUT )
            aOutput.append( buffer, std::min( count, MAX_OUTPUT - aOutput.size() ) );
    }
}
} // namespace


struct API_HANDLER_JOURNAL::VIDEO_JOB
{
    JournalJobState state = JJS_RUNNING;
    int             exitCode = 0;
    std::string     output;
    wxString        path;
    wxProcess*      process = nullptr; ///< valid while running; UI thread only
};


namespace
{
/**
 * Runs kicad-cli.  wxWidgets deletes the object when the process ends; the job outlives it (and
 * the handler) through the shared pointer.
 */
class JOURNAL_VIDEO_PROCESS : public wxProcess
{
public:
    explicit JOURNAL_VIDEO_PROCESS( std::shared_ptr<API_HANDLER_JOURNAL::VIDEO_JOB> aJob ) :
            m_job( std::move( aJob ) )
    {
        Redirect();
    }

    void OnTerminate( int aPid, int aStatus ) override
    {
        appendOutput( GetInputStream(), m_job->output );
        appendOutput( GetErrorStream(), m_job->output );

        m_job->exitCode = aStatus;
        m_job->state = aStatus == 0 ? JJS_SUCCEEDED : JJS_FAILED;
        m_job->process = nullptr;

        wxProcess::OnTerminate( aPid, aStatus );
    }

private:
    std::shared_ptr<API_HANDLER_JOURNAL::VIDEO_JOB> m_job;
};
} // namespace


API_HANDLER_JOURNAL::API_HANDLER_JOURNAL( API_JOURNAL_BINDING aBinding ) :
        m_binding( std::move( aBinding ) )
{
    registerHandler<GetJournalInfo, JournalInfoResponse>( &API_HANDLER_JOURNAL::handleGetInfo );
    registerHandler<GetJournalEvents, JournalEventsResponse>( &API_HANDLER_JOURNAL::handleGetEvents );
    registerHandler<GetJournalEventChanges, JournalEventChangesResponse>( &API_HANDLER_JOURNAL::handleGetEventChanges );
    registerHandler<GetJournalState, JournalStateResponse>( &API_HANDLER_JOURNAL::handleGetState );
    registerHandler<StartJournalVideo, JournalVideoJobResponse>( &API_HANDLER_JOURNAL::handleStartVideo );
    registerHandler<GetJournalVideoStatus, JournalVideoStatusResponse>( &API_HANDLER_JOURNAL::handleGetVideoStatus );
    registerHandler<GetJournalFeed, JournalFeedResponse>( &API_HANDLER_JOURNAL::handleGetFeed );
    registerHandler<GetUndoHistory, UndoHistoryResponse>( &API_HANDLER_JOURNAL::handleGetUndoHistory );
    registerHandler<UndoEdits, UndoRedoResponse>( &API_HANDLER_JOURNAL::handleUndo );
    registerHandler<RedoEdits, UndoRedoResponse>( &API_HANDLER_JOURNAL::handleRedo );

    JOURNAL_FEED::Acquire( m_binding.editor == EDIT_JOURNAL::EDITOR::PCB ? "pcb" : "sch" );
}


API_HANDLER_JOURNAL::~API_HANDLER_JOURNAL()
{
    JOURNAL_FEED::Release();

    // Running videos finish on their own; their processes own the job state.
    for( auto& [id, job] : m_jobs )
        job->process = nullptr;
}


wxString API_HANDLER_JOURNAL::FindKicadCli()
{
    wxFileName cli( wxStandardPaths::Get().GetExecutablePath() );

#ifdef __WXMAC__
    // Editors run as apps inside the main bundle: KiCad.app/Contents/Applications/pcbnew.app/...
    wxString dir = cli.GetPath();
    int      pos = dir.Find( wxS( "/Contents/Applications/" ) );

    if( pos != wxNOT_FOUND )
        cli.AssignDir( dir.Left( pos ) + wxS( "/Contents/MacOS" ) );
#else
    if( wxGetEnv( wxS( "KICAD_RUN_FROM_BUILD_DIR" ), nullptr ) )
    {
        cli.RemoveLastDir();
        cli.AppendDir( wxS( "kicad" ) );
    }
#endif

    // Keeps the executable's extension, so kicad-cli.exe on Windows.
    cli.SetName( wxS( "kicad-cli" ) );
    cli.Normalize( FN_NORMALIZE_FLAGS );
    return cli.GetFullPath();
}


HANDLER_RESULT<bool> API_HANDLER_JOURNAL::checkDocument( const DocumentSpecifier& aDocument ) const
{
    if( aDocument.type() != m_binding.documentType )
    {
        ApiResponseStatus e;
        // No message: the server tries the next handler
        e.set_status( ApiStatusCode::AS_UNHANDLED );
        return tl::unexpected( e );
    }

    if( !m_binding.isOpenDocument || !m_binding.isOpenDocument( aDocument ) )
        return tl::unexpected( badRequest( "the requested document is not open" ) );

    return true;
}


HANDLER_RESULT<wxString> API_HANDLER_JOURNAL::readablePath()
{
    wxString path = m_binding.journalPath ? m_binding.journalPath() : wxString();

    if( path.IsEmpty() )
        return tl::unexpected( badRequest( "the design has not been saved, so it has no journal" ) );

    EDIT_JOURNAL* live = m_binding.liveJournal ? m_binding.liveJournal() : nullptr;

    if( live && live->IsOpen() && live->GetPath() == path && !live->Flush( FLUSH_TIMEOUT_MS ) )
        return tl::unexpected( badRequest( "the journal is still writing; try again" ) );

    if( !wxFileName::FileExists( path ) )
    {
        return tl::unexpected( badRequest(
                fmt::format( "no journal at {}; turn on edit journal recording", path.ToStdString( wxConvUTF8 ) ) ) );
    }

    return path;
}


HANDLER_RESULT<JournalInfoResponse> API_HANDLER_JOURNAL::handleGetInfo( const HANDLER_CONTEXT<GetJournalInfo>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    JournalInfoResponse reply;
    wxString            path = m_binding.journalPath ? m_binding.journalPath() : wxString();
    EDIT_JOURNAL*       live = m_binding.liveJournal ? m_binding.liveJournal() : nullptr;

    reply.set_path( path.ToStdString( wxConvUTF8 ) );

    if( live && live->IsOpen() && !path.IsEmpty() && live->GetPath() == path )
    {
        live->Flush( FLUSH_TIMEOUT_MS );
        reply.set_recording( true );
        reply.set_pending_writes( live->PendingCount() );
        reply.set_failed_writes( live->FailureCount() );
        reply.set_last_error( live->LastError().ToStdString( wxConvUTF8 ) );
    }

    if( !path.IsEmpty() && wxFileName::FileExists( path ) )
    {
        reply.set_exists( true );

        JOURNAL_REPLAYER replayer( m_binding.editor );
        wxString         error;

        if( !replayer.Open( path, &error ) )
            return tl::unexpected( badRequest( error.ToStdString( wxConvUTF8 ) ) );

        reply.set_event_count( (uint32_t) replayer.GetEvents().size() );

        if( !replayer.GetEvents().empty() )
            reply.set_last_event_id( replayer.GetEvents().back().id );
    }

    return reply;
}


HANDLER_RESULT<JournalEventsResponse>
API_HANDLER_JOURNAL::handleGetEvents( const HANDLER_CONTEXT<GetJournalEvents>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    HANDLER_RESULT<wxString> path = readablePath();

    if( !path )
        return tl::unexpected( path.error() );

    JOURNAL_REPLAYER replayer( m_binding.editor );
    wxString         error;

    if( !replayer.Open( *path, &error ) )
        return tl::unexpected( badRequest( error.ToStdString( wxConvUTF8 ) ) );

    JournalEventsResponse reply;
    uint32_t              limit = aCtx.Request.limit();

    for( const JOURNAL_EVENT& event : replayer.GetEvents() )
    {
        if( event.id <= aCtx.Request.after_event_id() )
            continue;

        if( limit && (uint32_t) reply.events_size() >= limit )
        {
            reply.set_more( true );
            break;
        }

        packEvent( event, reply.add_events() );
    }

    return reply;
}


HANDLER_RESULT<JournalEventChangesResponse>
API_HANDLER_JOURNAL::handleGetEventChanges( const HANDLER_CONTEXT<GetJournalEventChanges>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    HANDLER_RESULT<wxString> path = readablePath();

    if( !path )
        return tl::unexpected( path.error() );

    JOURNAL_REPLAYER replayer( m_binding.editor );
    wxString         error;

    if( !replayer.Open( *path, &error ) )
        return tl::unexpected( badRequest( error.ToStdString( wxConvUTF8 ) ) );

    int index = replayer.IndexOfEventId( aCtx.Request.event_id() );

    if( index < 0 )
    {
        return tl::unexpected(
                badRequest( fmt::format( "event {} is not an event of this editor", aCtx.Request.event_id() ) ) );
    }

    JournalEventChangesResponse reply;
    packEvent( replayer.GetEvents()[index], reply.mutable_event() );

    for( JOURNAL_REPLAYER::CHANGE& change : replayer.RecordedChanges( index ) )
    {
        JournalItemChange* out = reply.add_changes();
        out->set_sheet( change.sheet );
        out->mutable_id()->set_value( change.kiid );
        out->set_change( changeTypeOf( change.change ) );

        if( change.before )
            out->set_before( std::move( *change.before ) );

        if( change.after )
            out->set_after( std::move( *change.after ) );
    }

    if( replayer.HadReadError() )
        return tl::unexpected( badRequest( "the journal could not be read" ) );

    return reply;
}


HANDLER_RESULT<JournalStateResponse> API_HANDLER_JOURNAL::handleGetState( const HANDLER_CONTEXT<GetJournalState>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    HANDLER_RESULT<wxString> path = readablePath();

    if( !path )
        return tl::unexpected( path.error() );

    if( !m_binding.makeApplier )
        return tl::unexpected( badRequest( "this editor cannot rebuild its design" ) );

    JOURNAL_REPLAYER replayer( m_binding.editor );
    wxString         error;

    if( !replayer.Open( *path, &error ) )
        return tl::unexpected( badRequest( error.ToStdString( wxConvUTF8 ) ) );

    if( replayer.GetEvents().empty() )
        return tl::unexpected( badRequest( "the journal has no events for this editor" ) );

    int index = (int) replayer.GetEvents().size() - 1;

    if( aCtx.Request.event_id() != 0 )
    {
        index = replayer.IndexOfEventId( aCtx.Request.event_id() );

        if( index < 0 )
        {
            return tl::unexpected(
                    badRequest( fmt::format( "event {} is not an event of this editor", aCtx.Request.event_id() ) ) );
        }
    }

    JournalStateResponse reply;

    try
    {
        std::unique_ptr<JOURNAL_APPLIER> applier = m_binding.makeApplier();
        replayer.SetApplier( applier.get() );

        reply.set_clean( replayer.SeekTo( index ) );

        if( aCtx.Request.refill_zones() && m_binding.refillZones )
            m_binding.refillZones( *applier );

        for( auto& [name, content] : applier->SaveState() )
        {
            JournalFile* file = reply.add_files();
            file->set_name( name );
            file->set_content( std::move( content ) );
        }

        replayer.SetApplier( nullptr );
    }
    catch( const IO_ERROR& e )
    {
        return tl::unexpected( badRequest( "rebuilding the design failed: " + e.What().ToStdString( wxConvUTF8 ) ) );
    }
    catch( const std::exception& e )
    {
        return tl::unexpected( badRequest( std::string( "rebuilding the design failed: " ) + e.what() ) );
    }

    reply.set_event_id( replayer.GetEvents()[index].id );
    return reply;
}


HANDLER_RESULT<JournalVideoJobResponse>
API_HANDLER_JOURNAL::handleStartVideo( const HANDLER_CONTEXT<StartJournalVideo>& aCtx )
{
    const StartJournalVideo& req = aCtx.Request;

    if( HANDLER_RESULT<bool> valid = checkDocument( req.document() ); !valid )
        return tl::unexpected( valid.error() );

    HANDLER_RESULT<wxString> journal = readablePath();

    if( !journal )
        return tl::unexpected( journal.error() );

    wxFileName video( wxString::FromUTF8( req.path() ) );

    if( req.path().empty() || video.GetExt().Lower() != wxS( "mp4" ) )
        return tl::unexpected( badRequest( "path must name an .mp4 file" ) );

    video.MakeAbsolute( wxFileName( *journal ).GetPath() );

    if( !video.DirExists() )
        return tl::unexpected( badRequest( "the folder for the video does not exist" ) );

    for( const auto& [id, job] : m_jobs )
    {
        if( job->state == JJS_RUNNING && job->path == video.GetFullPath() )
            return tl::unexpected( badRequest( fmt::format( "job {} is already writing that file", id ) ) );
    }

    wxString cli = m_binding.cliPath.IsEmpty() ? FindKicadCli() : m_binding.cliPath;

    if( !wxFileName::FileExists( cli ) )
    {
        return tl::unexpected(
                badRequest( fmt::format( "kicad-cli was not found at {}", cli.ToStdString( wxConvUTF8 ) ) ) );
    }

    bool                  isBoard = m_binding.editor == EDIT_JOURNAL::EDITOR::PCB;
    std::vector<wxString> args = { cli, isBoard ? wxS( "pcb" ) : wxS( "sch" ), wxS( "replay" ), wxS( "--video" ),
                                   video.GetFullPath() };

    if( req.to_event_id() != 0 )
        args.insert( args.end(),
                     { wxS( "--to-event" ), wxString::Format( wxS( "%lld" ), (long long) req.to_event_id() ) } );

    if( req.fps() )
        args.insert( args.end(), { wxS( "--fps" ), wxString::Format( wxS( "%u" ), req.fps() ) } );

    if( req.width() || req.height() )
    {
        args.insert( args.end(), { wxS( "--size" ), wxString::Format( wxS( "%ux%u" ), req.width() ? req.width() : 1920,
                                                                      req.height() ? req.height() : 1080 ) } );
    }

    if( req.events_per_second() > 0.0 )
    {
        args.insert( args.end(), { wxS( "--events-per-second" ), wxString::FromCDouble( req.events_per_second() ) } );
    }

    if( req.real_time() )
        args.push_back( wxS( "--real-time" ) );

    if( req.overlay() )
        args.push_back( wxS( "--overlay" ) );

    if( isBoard && req.no_refill() )
        args.push_back( wxS( "--no-refill" ) );

    if( !isBoard && !req.sheet().empty() )
        args.insert( args.end(), { wxS( "--sheet" ), wxString::FromUTF8( req.sheet() ) } );

    args.push_back( *journal );

    std::vector<const wchar_t*> argv;

    for( const wxString& arg : args )
        argv.push_back( arg.wc_str() );

    argv.push_back( nullptr );

    auto job = std::make_shared<VIDEO_JOB>();
    job->path = video.GetFullPath();

    auto* process = new JOURNAL_VIDEO_PROCESS( job );
    job->process = process;

    long pid = wxExecute( const_cast<wchar_t**>( argv.data() ), wxEXEC_ASYNC | wxEXEC_HIDE_CONSOLE, process );

    if( pid <= 0 )
    {
        delete process;
        return tl::unexpected( badRequest( "kicad-cli could not be started" ) );
    }

    uint32_t id = s_nextJobId++;
    m_jobs[id] = job;

    JournalVideoJobResponse reply;
    reply.set_job_id( id );
    return reply;
}


HANDLER_RESULT<JournalVideoStatusResponse>
API_HANDLER_JOURNAL::handleGetVideoStatus( const HANDLER_CONTEXT<GetJournalVideoStatus>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    auto it = m_jobs.find( aCtx.Request.job_id() );

    if( it == m_jobs.end() )
        return tl::unexpected( badRequest( fmt::format( "no video job {}", aCtx.Request.job_id() ) ) );

    VIDEO_JOB& job = *it->second;

    // Keep the pipes drained so a chatty kicad-cli never blocks on a full pipe.
    if( job.process )
    {
        appendOutput( job.process->GetInputStream(), job.output );
        appendOutput( job.process->GetErrorStream(), job.output );
    }

    JournalVideoStatusResponse reply;
    reply.set_state( job.state );
    reply.set_path( job.path.ToStdString( wxConvUTF8 ) );

    if( job.state != JJS_RUNNING )
    {
        reply.set_exit_code( job.exitCode );
        reply.set_output( job.output );
    }

    return reply;
}


EDIT_JOURNAL* API_HANDLER_JOURNAL::recordingJournal() const
{
    wxString      path = m_binding.journalPath ? m_binding.journalPath() : wxString();
    EDIT_JOURNAL* live = m_binding.liveJournal ? m_binding.liveJournal() : nullptr;

    if( live && live->IsOpen() && !path.IsEmpty() && live->GetPath() == path )
        return live;

    return nullptr;
}


HANDLER_RESULT<JournalFeedResponse> API_HANDLER_JOURNAL::handleGetFeed( const HANDLER_CONTEXT<GetJournalFeed>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    std::string url = JOURNAL_FEED::Url();

    if( url.empty() )
    {
        ApiResponseStatus e;
        e.set_status( ApiStatusCode::AS_INTERNAL_ERROR );
        e.set_error_message( "the journal feed could not be started" );
        return tl::unexpected( e );
    }

    JournalFeedResponse reply;
    reply.set_url( url );
    return reply;
}


UndoHistoryResponse API_HANDLER_JOURNAL::undoHistory() const
{
    UndoHistoryResponse reply;

    if( m_binding.undoCount )
        reply.set_undo_count( (uint32_t) std::max( 0, m_binding.undoCount() ) );

    if( m_binding.redoCount )
        reply.set_redo_count( (uint32_t) std::max( 0, m_binding.redoCount() ) );

    if( reply.undo_count() && m_binding.nextUndo )
        reply.set_next_undo( m_binding.nextUndo().ToStdString( wxConvUTF8 ) );

    if( reply.redo_count() && m_binding.nextRedo )
        reply.set_next_redo( m_binding.nextRedo().ToStdString( wxConvUTF8 ) );

    return reply;
}


HANDLER_RESULT<UndoHistoryResponse>
API_HANDLER_JOURNAL::handleGetUndoHistory( const HANDLER_CONTEXT<GetUndoHistory>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.document() ); !valid )
        return tl::unexpected( valid.error() );

    return undoHistory();
}


HANDLER_RESULT<UndoRedoResponse> API_HANDLER_JOURNAL::handleUndo( const HANDLER_CONTEXT<UndoEdits>& aCtx )
{
    return undoRedo( aCtx.Request.document(), aCtx.Request.count(), false );
}


HANDLER_RESULT<UndoRedoResponse> API_HANDLER_JOURNAL::handleRedo( const HANDLER_CONTEXT<RedoEdits>& aCtx )
{
    return undoRedo( aCtx.Request.document(), aCtx.Request.count(), true );
}


HANDLER_RESULT<UndoRedoResponse> API_HANDLER_JOURNAL::undoRedo( const DocumentSpecifier& aDocument, uint32_t aCount,
                                                                bool aRedo )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aDocument ); !valid )
        return tl::unexpected( valid.error() );

    const std::function<void()>& step = aRedo ? m_binding.redo : m_binding.undo;
    const std::function<int()>&  count = aRedo ? m_binding.redoCount : m_binding.undoCount;

    if( !step || !count )
    {
        ApiResponseStatus e;
        e.set_status( ApiStatusCode::AS_UNIMPLEMENTED );
        e.set_error_message( "this editor has no undo history" );
        return tl::unexpected( e );
    }

    if( m_binding.isBusy && m_binding.isBusy() )
    {
        ApiResponseStatus e;
        e.set_status( ApiStatusCode::AS_BUSY );
        e.set_error_message( "the editor is busy; finish the active tool or dialog first" );
        return tl::unexpected( e );
    }

    // Note where the journal stands, so the events written for these steps can be reported.
    EDIT_JOURNAL* journal = recordingJournal();
    int64_t       lastId = 0;

    if( journal && journal->Flush( FLUSH_TIMEOUT_MS ) )
    {
        JOURNAL_REPLAYER replayer( m_binding.editor );

        if( replayer.Open( journal->GetPath() ) && !replayer.GetEvents().empty() )
            lastId = replayer.GetEvents().back().id;
    }
    else
    {
        journal = nullptr;
    }

    UndoRedoResponse reply;
    uint32_t         wanted = std::max<uint32_t>( aCount, 1 );

    while( reply.performed() < wanted && count() > 0 )
    {
        int before = count();
        step();

        // The editor refused (e.g. read-only content); stop rather than spin.
        if( count() >= before )
            break;

        reply.set_performed( reply.performed() + 1 );
    }

    *reply.mutable_history() = undoHistory();

    if( journal && recordingJournal() == journal && journal->Flush( FLUSH_TIMEOUT_MS ) )
    {
        JOURNAL_REPLAYER replayer( m_binding.editor );

        if( replayer.Open( journal->GetPath() ) )
        {
            for( const JOURNAL_EVENT& event : replayer.GetEvents() )
            {
                if( event.id > lastId )
                    packEvent( event, reply.add_events() );
            }
        }
    }

    return reply;
}


void API_JOURNAL_BINDING::BindUndo( EDA_BASE_FRAME* aFrame )
{
    isBusy = [aFrame]()
    {
        return !aFrame->CanAcceptApiCommands();
    };

    undoCount = [aFrame]()
    {
        return aFrame->GetUndoCommandCount();
    };

    redoCount = [aFrame]()
    {
        return aFrame->GetRedoCommandCount();
    };

    nextUndo = [aFrame]()
    {
        return aFrame->GetUndoActionDescription();
    };

    nextRedo = [aFrame]()
    {
        return aFrame->GetRedoActionDescription();
    };

    // Runs the editor's own Undo and Redo, which also update the view and journal the step.
    undo = [aFrame]()
    {
        aFrame->GetToolManager()->RunAction( ACTIONS::undo );
    };

    redo = [aFrame]()
    {
        aFrame->GetToolManager()->RunAction( ACTIONS::redo );
    };
}
