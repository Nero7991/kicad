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

#include <boost/test/unit_test.hpp>

#include <wx/filename.h>

#include <pcbnew_utils/board_file_utils.h>
#include <pcbnew_utils/board_test_utils.h>
#include <settings/settings_manager.h>

#include <api/api_handler_journal.h>
#include <board.h>
#include <journal_replayer.h>
#include <pcb_edit_journal.h>
#include <pcb_journal_applier.h>
#include <pcb_track.h>
#include <undo_redo_container.h>

#include <chrono>
#include <thread>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/sub.h>

using kiapi::common::types::DocumentSpecifier;


namespace
{
struct API_JOURNAL_FIXTURE
{
    API_JOURNAL_FIXTURE()
    {
        m_path = wxFileName::CreateTempFileName( wxS( "api_journal" ) );
        wxRemoveFile( m_path );
        m_path += wxS( ".kicad_journal" );

        API_JOURNAL_BINDING binding;
        binding.editor = EDIT_JOURNAL::EDITOR::PCB;
        binding.documentType = kiapi::common::types::DOCTYPE_PCB;
        binding.isOpenDocument = []( const DocumentSpecifier& aDoc )
        {
            return aDoc.board_filename() == "board.kicad_pcb";
        };
        binding.journalPath = [this]()
        {
            return m_journalPath;
        };
        binding.liveJournal = [this]()
        {
            return m_live;
        };
        binding.makeApplier = []()
        {
            return std::make_unique<PCB_JOURNAL_APPLIER>();
        };
        binding.refillZones = []( JOURNAL_APPLIER& aApplier )
        {
            static_cast<PCB_JOURNAL_APPLIER&>( aApplier ).RefillZones();
        };
        binding.cliPath = wxS( "/nonexistent/kicad-cli" );

        // A fake editor history: undo and redo log to the journal as the editors' hooks do.
        binding.isBusy = [this]()
        {
            return m_busy;
        };
        binding.undoCount = [this]()
        {
            return (int) m_undoStack.size();
        };
        binding.redoCount = [this]()
        {
            return (int) m_redoStack.size();
        };
        binding.nextUndo = [this]()
        {
            return m_undoStack.back().first;
        };
        binding.nextRedo = [this]()
        {
            return m_redoStack.back().first;
        };
        binding.undo = [this]()
        {
            auto step = m_undoStack.back();
            m_undoStack.pop_back();
            m_redoStack.push_back( step );
            m_journal->LogUndo( step.first, step.second );
        };
        binding.redo = [this]()
        {
            auto step = m_redoStack.back();
            m_redoStack.pop_back();
            m_undoStack.push_back( step );
            m_journal->LogRedo( step.first, step.second );
        };

        m_handler = std::make_unique<API_HANDLER_JOURNAL>( std::move( binding ) );
        m_journalPath = m_path;
    }

    ~API_JOURNAL_FIXTURE()
    {
        m_live = nullptr;
        m_journal.reset();

        for( const wxString& suffix : { wxS( "" ), wxS( "-wal" ), wxS( "-shm" ) } )
        {
            if( wxFileExists( m_path + suffix ) )
                wxRemoveFile( m_path + suffix );
        }
    }

    static DocumentSpecifier board( const std::string& aName = "board.kicad_pcb" )
    {
        DocumentSpecifier doc;
        doc.set_type( kiapi::common::types::DOCTYPE_PCB );
        doc.set_board_filename( aName );
        return doc;
    }

    /// Send aRequest; on success unpack the reply into aReply.
    template <typename REQUEST, typename REPLY>
    API_RESULT send( const REQUEST& aRequest, REPLY* aReply )
    {
        ApiRequest envelope;
        envelope.mutable_header()->set_client_name( "qa" );
        envelope.mutable_message()->PackFrom( aRequest );

        API_RESULT result = m_handler->Handle( envelope );

        if( result.has_value() )
            BOOST_REQUIRE( result->message().UnpackTo( aReply ) );

        return result;
    }

    /**
     * Journal: snapshot, add a track, move it, undo the move.  The writes are left queued so
     * the handler has to flush them.
     */
    void record()
    {
        KI_TEST::LoadBoard( m_settingsManager, "api_kitchen_sink", m_board );

        m_journal = std::make_unique<EDIT_JOURNAL>( EDIT_JOURNAL::EDITOR::PCB );
        BOOST_REQUIRE( m_journal->Open( m_path ) );
        m_live = m_journal.get();

        m_journal->LogSnapshot( wxS( "Open" ),
                                { { "board.kicad_pcb", PCB_EDIT_JOURNAL::FormatBoard( m_board.get() ) } } );

        m_track = new PCB_TRACK( m_board.get() );
        m_track->SetStart( VECTOR2I( 0, 0 ) );
        m_track->SetEnd( VECTOR2I( pcbIUScale.mmToIU( 5 ), 0 ) );
        m_track->SetLayer( F_Cu );
        m_board->Add( m_track );

        PICKED_ITEMS_LIST added;
        added.PushItem( ITEM_PICKER( nullptr, m_track, UNDO_REDO::NEWITEM ) );
        EDIT_JOURNAL::SEQ addSeq = m_journal->LogCommit( wxS( "Add Track" ), PCB_EDIT_JOURNAL::BuildChanges( added ) );

        std::unique_ptr<EDA_ITEM> image( m_track->Clone() );
        m_track->Move( VECTOR2I( pcbIUScale.mmToIU( 1 ), 0 ) );

        PICKED_ITEMS_LIST moved;
        ITEM_PICKER       picker( nullptr, m_track, UNDO_REDO::CHANGED );
        picker.SetLink( image.get() );
        moved.PushItem( picker );
        EDIT_JOURNAL::SEQ moveSeq = m_journal->LogCommit( wxS( "Move" ), PCB_EDIT_JOURNAL::BuildChanges( moved ) );

        m_journal->LogUndo( wxS( "Move" ), moveSeq );

        // The editor's history after this: Add Track can be undone, Move redone.
        m_undoStack = { { wxS( "Add Track" ), addSeq } };
        m_redoStack = { { wxS( "Move" ), moveSeq } };
    }

    SETTINGS_MANAGER                     m_settingsManager;
    std::unique_ptr<BOARD>               m_board;
    std::unique_ptr<EDIT_JOURNAL>        m_journal;
    EDIT_JOURNAL*                        m_live = nullptr;
    PCB_TRACK*                           m_track = nullptr;
    std::unique_ptr<API_HANDLER_JOURNAL> m_handler;
    wxString                             m_path;
    wxString                             m_journalPath;

    bool                                                m_busy = false;
    std::vector<std::pair<wxString, EDIT_JOURNAL::SEQ>> m_undoStack;
    std::vector<std::pair<wxString, EDIT_JOURNAL::SEQ>> m_redoStack;
};
} // namespace


BOOST_FIXTURE_TEST_SUITE( ApiJournal, API_JOURNAL_FIXTURE )


// Another editor's document goes to the next handler; a board that is not open is an error.
BOOST_AUTO_TEST_CASE( DocumentRouting )
{
    GetJournalInfo      request;
    JournalInfoResponse reply;

    request.mutable_document()->set_type( kiapi::common::types::DOCTYPE_SCHEMATIC );
    API_RESULT result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_UNHANDLED );

    *request.mutable_document() = board( "other.kicad_pcb" );
    result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_BAD_REQUEST );
}


// Without a journal file, info reports it and the readers explain why they cannot answer.
BOOST_AUTO_TEST_CASE( NoJournal )
{
    GetJournalInfo      info;
    JournalInfoResponse infoReply;
    *info.mutable_document() = board();

    BOOST_REQUIRE( send( info, &infoReply ).has_value() );
    BOOST_CHECK( !infoReply.recording() );
    BOOST_CHECK( !infoReply.exists() );
    BOOST_CHECK_EQUAL( infoReply.path(), m_path.ToStdString() );

    GetJournalEvents      events;
    JournalEventsResponse eventsReply;
    *events.mutable_document() = board();

    API_RESULT result = send( events, &eventsReply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK( result.error().error_message().find( "no journal" ) != std::string::npos );

    m_journalPath.clear();
    result = send( events, &eventsReply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK( result.error().error_message().find( "not been saved" ) != std::string::npos );
}


// Queued writes are flushed before reading, so the newest edit is always listed.
BOOST_AUTO_TEST_CASE( InfoAndEvents )
{
    record();

    GetJournalInfo      info;
    JournalInfoResponse infoReply;
    *info.mutable_document() = board();

    BOOST_REQUIRE( send( info, &infoReply ).has_value() );
    BOOST_CHECK( infoReply.recording() );
    BOOST_CHECK( infoReply.exists() );
    BOOST_CHECK_EQUAL( infoReply.pending_writes(), 0 );
    BOOST_CHECK_EQUAL( infoReply.failed_writes(), 0 );
    BOOST_CHECK_EQUAL( infoReply.event_count(), 4 );

    GetJournalEvents      request;
    JournalEventsResponse reply;
    *request.mutable_document() = board();

    BOOST_REQUIRE( send( request, &reply ).has_value() );
    BOOST_REQUIRE_EQUAL( reply.events_size(), 4 );
    BOOST_CHECK( !reply.more() );
    BOOST_CHECK_EQUAL( reply.events( 3 ).id(), infoReply.last_event_id() );

    BOOST_CHECK_EQUAL( reply.events( 0 ).kind(), JEK_SNAPSHOT );
    BOOST_CHECK_EQUAL( reply.events( 0 ).label(), "Open" );
    BOOST_CHECK_EQUAL( reply.events( 1 ).kind(), JEK_COMMIT );
    BOOST_CHECK_EQUAL( reply.events( 2 ).label(), "Move" );
    BOOST_CHECK_EQUAL( reply.events( 3 ).kind(), JEK_UNDO );
    BOOST_CHECK_EQUAL( reply.events( 3 ).ref_event_id(), reply.events( 2 ).id() );
    BOOST_CHECK( reply.events( 0 ).timestamp() > 1.6e9 );

    // Paging
    request.set_after_event_id( reply.events( 0 ).id() );
    request.set_limit( 2 );

    JournalEventsResponse page;
    BOOST_REQUIRE( send( request, &page ).has_value() );
    BOOST_REQUIRE_EQUAL( page.events_size(), 2 );
    BOOST_CHECK( page.more() );
    BOOST_CHECK_EQUAL( page.events( 0 ).id(), reply.events( 1 ).id() );

    request.set_after_event_id( page.events( 1 ).id() );
    BOOST_REQUIRE( send( request, &page ).has_value() );
    BOOST_REQUIRE_EQUAL( page.events_size(), 1 );
    BOOST_CHECK( !page.more() );
}


BOOST_AUTO_TEST_CASE( EventChanges )
{
    record();

    GetJournalEvents      list;
    JournalEventsResponse events;
    *list.mutable_document() = board();
    BOOST_REQUIRE( send( list, &events ).has_value() );
    BOOST_REQUIRE_EQUAL( events.events_size(), 4 );

    GetJournalEventChanges      request;
    JournalEventChangesResponse reply;
    *request.mutable_document() = board();

    // The add: one item, no before-state.
    request.set_event_id( events.events( 1 ).id() );
    BOOST_REQUIRE( send( request, &reply ).has_value() );
    BOOST_CHECK_EQUAL( reply.event().label(), "Add Track" );
    BOOST_REQUIRE_EQUAL( reply.changes_size(), 1 );
    BOOST_CHECK_EQUAL( reply.changes( 0 ).change(), JCT_ADD );
    BOOST_CHECK_EQUAL( reply.changes( 0 ).id().value(), m_track->m_Uuid.AsStdString() );
    BOOST_CHECK( !reply.changes( 0 ).has_before() );
    BOOST_CHECK( reply.changes( 0 ).has_after() );

    // The undo carries the changes of the move it reverts.
    request.set_event_id( events.events( 3 ).id() );
    BOOST_REQUIRE( send( request, &reply ).has_value() );
    BOOST_CHECK_EQUAL( reply.event().kind(), JEK_UNDO );
    BOOST_REQUIRE_EQUAL( reply.changes_size(), 1 );
    BOOST_CHECK_EQUAL( reply.changes( 0 ).change(), JCT_MODIFY );
    BOOST_CHECK( reply.changes( 0 ).has_before() );
    BOOST_CHECK( reply.changes( 0 ).has_after() );
    BOOST_CHECK_NE( reply.changes( 0 ).before(), reply.changes( 0 ).after() );

    // A snapshot has no item changes.
    request.set_event_id( events.events( 0 ).id() );
    BOOST_REQUIRE( send( request, &reply ).has_value() );
    BOOST_CHECK_EQUAL( reply.changes_size(), 0 );

    request.set_event_id( 999999 );
    API_RESULT result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_BAD_REQUEST );
}


// The rebuilt board at each event matches what the editor had at that point.
BOOST_AUTO_TEST_CASE( StateAtEvent )
{
    record();

    GetJournalEvents      list;
    JournalEventsResponse events;
    *list.mutable_document() = board();
    BOOST_REQUIRE( send( list, &events ).has_value() );

    // The board the API returns for an event, loaded back.
    auto stateAt = [&]( int64_t aEventId )
    {
        GetJournalState      request;
        JournalStateResponse reply;
        *request.mutable_document() = board();
        request.set_event_id( aEventId );

        BOOST_REQUIRE( send( request, &reply ).has_value() );
        BOOST_CHECK( reply.clean() );
        BOOST_REQUIRE_EQUAL( reply.files_size(), 1 );
        BOOST_CHECK_EQUAL( reply.files( 0 ).name(), "board.kicad_pcb" );
        BOOST_CHECK_EQUAL( reply.event_id(), aEventId ? aEventId : events.events( 3 ).id() );

        auto applier = std::make_unique<PCB_JOURNAL_APPLIER>();
        BOOST_REQUIRE( applier->LoadState( { { reply.files( 0 ).name(), reply.files( 0 ).content() } } ) );
        return applier;
    };

    auto trackStart = [&]( const std::unique_ptr<PCB_JOURNAL_APPLIER>& aState ) -> std::optional<VECTOR2I>
    {
        BOARD_ITEM* item = aState->GetBoard()->ResolveItem( m_track->m_Uuid, true );

        if( !item )
            return std::nullopt;

        return static_cast<PCB_TRACK*>( item )->GetStart();
    };

    BOOST_CHECK( !trackStart( stateAt( events.events( 0 ).id() ) ) );
    BOOST_CHECK( trackStart( stateAt( events.events( 1 ).id() ) ) == VECTOR2I( 0, 0 ) );
    BOOST_CHECK( trackStart( stateAt( events.events( 2 ).id() ) ) == VECTOR2I( pcbIUScale.mmToIU( 1 ), 0 ) );

    // 0 is the newest event: the move was undone.
    BOOST_CHECK( trackStart( stateAt( 0 ) ) == VECTOR2I( 0, 0 ) );

    GetJournalState      bad;
    JournalStateResponse badReply;
    *bad.mutable_document() = board();
    bad.set_event_id( 999999 );
    BOOST_CHECK( !send( bad, &badReply ).has_value() );
}


// Video requests are checked before kicad-cli is started.
BOOST_AUTO_TEST_CASE( VideoRequestChecks )
{
    record();

    StartJournalVideo       request;
    JournalVideoJobResponse reply;
    *request.mutable_document() = board();

    request.set_path( "replay.gif" );
    API_RESULT result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK( result.error().error_message().find( ".mp4" ) != std::string::npos );

    request.set_path( "no-such-folder/replay.mp4" );
    result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK( result.error().error_message().find( "folder" ) != std::string::npos );

    request.set_path( "replay.mp4" );
    result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK( result.error().error_message().find( "kicad-cli was not found" ) != std::string::npos );

    GetJournalVideoStatus      status;
    JournalVideoStatusResponse statusReply;
    *status.mutable_document() = board();
    status.set_job_id( 12345 );
    BOOST_CHECK( !send( status, &statusReply ).has_value() );
}

// Undo and redo run the editor's own steps and report the journal events they wrote.
BOOST_AUTO_TEST_CASE( UndoRedo )
{
    record();

    GetUndoHistory      historyRequest;
    UndoHistoryResponse history;
    *historyRequest.mutable_document() = board();
    BOOST_REQUIRE( send( historyRequest, &history ).has_value() );
    BOOST_CHECK_EQUAL( history.undo_count(), 1u );
    BOOST_CHECK_EQUAL( history.redo_count(), 1u );
    BOOST_CHECK_EQUAL( history.next_undo(), "Add Track" );
    BOOST_CHECK_EQUAL( history.next_redo(), "Move" );

    GetJournalEvents      eventsRequest;
    JournalEventsResponse events;
    *eventsRequest.mutable_document() = board();
    BOOST_REQUIRE( send( eventsRequest, &events ).has_value() );
    BOOST_REQUIRE_EQUAL( events.events_size(), 4 );
    int64_t addId = events.events( 1 ).id();
    int64_t moveId = events.events( 2 ).id();

    // More steps than the history holds: only one is done.
    UndoEdits        undo;
    UndoRedoResponse undone;
    *undo.mutable_document() = board();
    undo.set_count( 5 );
    BOOST_REQUIRE( send( undo, &undone ).has_value() );
    BOOST_CHECK_EQUAL( undone.performed(), 1u );
    BOOST_CHECK_EQUAL( undone.history().undo_count(), 0u );
    BOOST_CHECK_EQUAL( undone.history().redo_count(), 2u );
    BOOST_CHECK_EQUAL( undone.history().next_redo(), "Add Track" );
    BOOST_REQUIRE_EQUAL( undone.events_size(), 1 );
    BOOST_CHECK_EQUAL( undone.events( 0 ).kind(), JEK_UNDO );
    BOOST_CHECK_EQUAL( undone.events( 0 ).ref_event_id(), addId );

    // Nothing left to undo is not an error.
    BOOST_REQUIRE( send( undo, &undone ).has_value() );
    BOOST_CHECK_EQUAL( undone.performed(), 0u );
    BOOST_CHECK_EQUAL( undone.events_size(), 0 );

    RedoEdits        redo;
    UndoRedoResponse redone;
    *redo.mutable_document() = board();
    redo.set_count( 2 );
    BOOST_REQUIRE( send( redo, &redone ).has_value() );
    BOOST_CHECK_EQUAL( redone.performed(), 2u );
    BOOST_CHECK_EQUAL( redone.history().undo_count(), 2u );
    BOOST_CHECK_EQUAL( redone.history().next_undo(), "Move" );
    BOOST_REQUIRE_EQUAL( redone.events_size(), 2 );
    BOOST_CHECK_EQUAL( redone.events( 0 ).kind(), JEK_REDO );
    BOOST_CHECK_EQUAL( redone.events( 0 ).ref_event_id(), addId );
    BOOST_CHECK_EQUAL( redone.events( 1 ).ref_event_id(), moveId );

    // A busy editor refuses, and nothing changes.
    m_busy = true;
    API_RESULT result = send( undo, &undone );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_BUSY );
    BOOST_CHECK_EQUAL( m_undoStack.size(), 2u );

    // Another editor's document is not ours to undo.
    m_busy = false;
    undo.mutable_document()->set_type( kiapi::common::types::DOCTYPE_SCHEMATIC );
    result = send( undo, &undone );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_UNHANDLED );
}


// Without undo bindings the commands say so rather than pretend to succeed.
BOOST_AUTO_TEST_CASE( UndoUnavailable )
{
    API_JOURNAL_BINDING binding;
    binding.isOpenDocument = []( const DocumentSpecifier& )
    {
        return true;
    };
    API_HANDLER_JOURNAL handler( std::move( binding ) );

    UndoEdits request;
    *request.mutable_document() = board();

    ApiRequest envelope;
    envelope.mutable_message()->PackFrom( request );
    API_RESULT result = handler.Handle( envelope );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_UNIMPLEMENTED );
}


// Each written event is published on the feed, with the items a commit changed.
BOOST_AUTO_TEST_CASE( ChangeFeed )
{
    record();
    BOOST_REQUIRE( m_journal->Flush() );

    GetJournalFeed      request;
    JournalFeedResponse feed;
    *request.mutable_document() = board();
    BOOST_REQUIRE( send( request, &feed ).has_value() );
    BOOST_REQUIRE( feed.url().rfind( "ipc://", 0 ) == 0 );
    BOOST_CHECK( feed.url().find( "-pcb.sock" ) != std::string::npos );

    nng_socket sub;
    BOOST_REQUIRE_EQUAL( nng_sub0_open( &sub ), 0 );
    BOOST_REQUIRE_EQUAL( nng_socket_set( sub, NNG_OPT_SUB_SUBSCRIBE, "", 0 ), 0 );
    BOOST_REQUIRE_EQUAL( nng_socket_set_ms( sub, NNG_OPT_RECVTIMEO, 5000 ), 0 );
    BOOST_REQUIRE_EQUAL( nng_dial( sub, feed.url().c_str(), nullptr, 0 ), 0 );

    // The subscription reaches the publisher asynchronously.
    std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );

    PCB_TRACK* track = new PCB_TRACK( m_board.get() );
    track->SetEnd( VECTOR2I( pcbIUScale.mmToIU( 2 ), 0 ) );
    m_board->Add( track );

    PICKED_ITEMS_LIST added;
    added.PushItem( ITEM_PICKER( nullptr, track, UNDO_REDO::NEWITEM ) );
    m_journal->LogCommit( wxS( "Route Track" ), PCB_EDIT_JOURNAL::BuildChanges( added ) );
    BOOST_REQUIRE( m_journal->Flush() );

    char*  buffer = nullptr;
    size_t size = 0;
    BOOST_REQUIRE_EQUAL( nng_recv( sub, &buffer, &size, NNG_FLAG_ALLOC ), 0 );

    JournalFeedEvent event;
    BOOST_REQUIRE( event.ParseFromArray( buffer, (int) size ) );
    nng_free( buffer, size );
    nng_close( sub );

    BOOST_CHECK_EQUAL( event.document_type(), kiapi::common::types::DOCTYPE_PCB );
    BOOST_CHECK_EQUAL( event.journal_path(), m_path.ToStdString( wxConvUTF8 ) );
    BOOST_CHECK_EQUAL( event.event().kind(), JEK_COMMIT );
    BOOST_CHECK_EQUAL( event.event().label(), "Route Track" );
    BOOST_CHECK( event.event().id() > 0 );
    BOOST_REQUIRE_EQUAL( event.changes_size(), 1 );
    BOOST_CHECK_EQUAL( event.changes( 0 ).id().value(), track->m_Uuid.AsStdString() );
    BOOST_CHECK_EQUAL( event.changes( 0 ).change(), JCT_ADD );
    BOOST_CHECK_EQUAL( event.changes( 0 ).item_type(), "PCB_TRACK" );

    // The feed's id is the journal's: GetJournalEvents agrees.
    GetJournalEvents      eventsRequest;
    JournalEventsResponse events;
    *eventsRequest.mutable_document() = board();
    BOOST_REQUIRE( send( eventsRequest, &events ).has_value() );
    BOOST_CHECK_EQUAL( events.events( events.events_size() - 1 ).id(), event.event().id() );
}


BOOST_AUTO_TEST_SUITE_END()
