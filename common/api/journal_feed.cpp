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


#include <api/journal_feed.h>

#include <mutex>

#include <fmt/format.h>
#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include <wx/filename.h>
#include <wx/log.h>
#include <wx/utils.h>

#include <api/api_server.h>
#include <api/common/commands/journal_commands.pb.h>
#include <edit_journal.h>

using namespace kiapi::common::commands;


namespace
{
std::mutex  s_mutex;
int         s_holders = 0;
bool        s_open = false;
nng_socket  s_socket = NNG_SOCKET_INITIALIZER;
std::string s_url;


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


/// Runs on a journal writer thread.
void publish( const EDIT_JOURNAL::WRITTEN_EVENT& aEvent )
{
    JournalFeedEvent message;

    message.set_document_type( aEvent.editor == EDIT_JOURNAL::EDITOR::PCB ? kiapi::common::types::DOCTYPE_PCB
                                                                          : kiapi::common::types::DOCTYPE_SCHEMATIC );
    message.set_journal_path( aEvent.path );

    JournalEvent* event = message.mutable_event();
    event->set_id( aEvent.id );
    event->set_timestamp( aEvent.ts );
    event->set_kind( kindOf( aEvent.kind ) );
    event->set_label( aEvent.label );
    event->set_ref_event_id( aEvent.ref );

    for( const EDIT_JOURNAL::WRITTEN_EVENT::ITEM& item : aEvent.items )
    {
        JournalFeedChange* change = message.add_changes();
        change->set_sheet( item.sheet );
        change->mutable_id()->set_value( item.kiid );
        change->set_change( changeTypeOf( item.change ) );
        change->set_item_type( item.itemType );
    }

    std::string bytes = message.SerializeAsString();

    std::lock_guard<std::mutex> lock( s_mutex );

    // Pub sockets drop messages for slow subscribers rather than block.
    if( s_open )
        nng_send( s_socket, bytes.data(), bytes.size(), NNG_FLAG_NONBLOCK );
}
} // namespace


std::string JOURNAL_FEED::DefaultUrl( const std::string& aName )
{
    wxFileName socket = KICAD_API_SERVER::StandardSocketPath();
    socket.SetFullName(
            wxString::Format( wxS( "api-feed-%lu-%s.sock" ), wxGetProcessId(), wxString::FromUTF8( aName ) ) );
    return fmt::format( "ipc://{}", socket.GetFullPath().ToStdString( wxConvUTF8 ) );
}


void JOURNAL_FEED::Acquire( const std::string& aName )
{
    std::lock_guard<std::mutex> lock( s_mutex );

    if( s_holders++ > 0 )
        return;

    wxFileName dir = KICAD_API_SERVER::StandardSocketPath();

    if( !dir.DirExists() )
        dir.Mkdir( wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

    std::string url = DefaultUrl( aName );
    int         ret = nng_pub0_open( &s_socket );

    if( ret == 0 )
    {
        ret = nng_listen( s_socket, url.c_str(), nullptr, 0 );

        if( ret != 0 )
            nng_close( s_socket );
    }

    if( ret != 0 )
    {
        wxLogTrace( traceEditJournal, wxS( "Journal feed could not listen at %s: %s" ), url, nng_strerror( ret ) );
        return;
    }

    s_open = true;
    s_url = url;
    EDIT_JOURNAL::SetWrittenListener( &publish );
}


void JOURNAL_FEED::Release()
{
    std::lock_guard<std::mutex> lock( s_mutex );

    if( s_holders == 0 || --s_holders > 0 )
        return;

    if( s_open )
    {
        EDIT_JOURNAL::SetWrittenListener( nullptr );
        nng_close( s_socket );
        s_open = false;
        s_url.clear();
    }
}


std::string JOURNAL_FEED::Url()
{
    std::lock_guard<std::mutex> lock( s_mutex );
    return s_url;
}
