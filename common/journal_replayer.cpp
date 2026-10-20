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

#include <journal_replayer.h>

#include <algorithm>

#include <sqlite3.h>
#include <wx/datetime.h>
#include <wx/log.h>


namespace
{
std::optional<std::string> columnText( sqlite3_stmt* aStmt, int aCol )
{
    if( sqlite3_column_type( aStmt, aCol ) == SQLITE_NULL )
        return std::nullopt;

    const char* text = reinterpret_cast<const char*>( sqlite3_column_blob( aStmt, aCol ) );
    int         len = sqlite3_column_bytes( aStmt, aCol );

    return std::string( text ? text : "", (size_t) len );
}


struct STMT
{
    STMT( sqlite3* aDb, const char* aSql )
    {
        if( sqlite3_prepare_v2( aDb, aSql, -1, &m_stmt, nullptr ) != SQLITE_OK )
            m_stmt = nullptr;
    }

    ~STMT() { sqlite3_finalize( m_stmt ); }

    sqlite3_stmt* m_stmt = nullptr;
};
} // namespace


JOURNAL_REPLAYER::JOURNAL_REPLAYER( EDIT_JOURNAL::EDITOR aEditor ) :
        m_editor( aEditor )
{
}


JOURNAL_REPLAYER::~JOURNAL_REPLAYER()
{
    Close();
}


bool JOURNAL_REPLAYER::Open( const wxString& aPath, wxString* aError )
{
    Close();

    if( sqlite3_open_v2( aPath.utf8_str(), &m_db, SQLITE_OPEN_READONLY, nullptr ) != SQLITE_OK )
    {
        if( aError )
            *aError = wxString::Format( wxS( "Cannot open journal '%s': %s" ), aPath,
                                        m_db ? sqlite3_errmsg( m_db ) : "out of memory" );

        Close();
        return false;
    }

    sqlite3_busy_timeout( m_db, 5000 );

    STMT stmt( m_db, "SELECT id, ts, kind, label, ref_event FROM events WHERE editor = ? "
                     "ORDER BY id" );

    if( !stmt.m_stmt )
    {
        if( aError )
            *aError = wxString::Format( wxS( "'%s' is not an edit journal: %s" ), aPath, sqlite3_errmsg( m_db ) );

        Close();
        return false;
    }

    sqlite3_bind_text( stmt.m_stmt, 1, m_editor == EDIT_JOURNAL::EDITOR::PCB ? "pcb" : "sch", -1, SQLITE_STATIC );

    while( sqlite3_step( stmt.m_stmt ) == SQLITE_ROW )
    {
        JOURNAL_EVENT event;
        event.id = sqlite3_column_int64( stmt.m_stmt, 0 );
        event.ts = sqlite3_column_double( stmt.m_stmt, 1 );
        event.kind = columnText( stmt.m_stmt, 2 ).value_or( "" );
        event.label = columnText( stmt.m_stmt, 3 ).value_or( "" );
        event.ref = sqlite3_column_int64( stmt.m_stmt, 4 );

        m_indexById[event.id] = (int) m_events.size();
        m_events.push_back( std::move( event ) );
    }

    return true;
}


void JOURNAL_REPLAYER::Close()
{
    if( m_db )
        sqlite3_close( m_db );

    m_db = nullptr;
    m_events.clear();
    m_indexById.clear();
    m_keyframes.clear();
    m_position = -1;
    m_lastAnchor = -1;
}


void JOURNAL_REPLAYER::SetApplier( JOURNAL_APPLIER* aApplier )
{
    m_applier = aApplier;
    m_keyframes.clear();
    m_position = -1;
    m_lastAnchor = -1;
}


int JOURNAL_REPLAYER::IndexOfEventId( int64_t aId ) const
{
    auto it = m_indexById.find( aId );
    return it == m_indexById.end() ? -1 : it->second;
}


wxString JOURNAL_REPLAYER::DescribeEvent( const JOURNAL_EVENT& aEvent )
{
    wxString line = wxString::Format( wxS( "%6lld  %s  %-8s  %s" ), (long long) aEvent.id,
                                      wxDateTime( (time_t) aEvent.ts ).FormatISOCombined( ' ' ),
                                      wxString::FromUTF8( aEvent.kind ), wxString::FromUTF8( aEvent.label ) );

    if( aEvent.ref )
        line << wxString::Format( wxS( "  (of %lld)" ), (long long) aEvent.ref );

    return line;
}


std::vector<JOURNAL_REPLAYER::CHANGE> JOURNAL_REPLAYER::loadChanges( int64_t aEventId )
{
    std::vector<CHANGE> changes;
    STMT                stmt( m_db, "SELECT sheet, kiid, change, before, after FROM changes WHERE event_id = ? "
                                                   "ORDER BY rowid" );

    if( !stmt.m_stmt )
        return changes;

    sqlite3_bind_int64( stmt.m_stmt, 1, aEventId );

    while( sqlite3_step( stmt.m_stmt ) == SQLITE_ROW )
    {
        CHANGE change;
        change.sheet = columnText( stmt.m_stmt, 0 ).value_or( "" );
        change.kiid = columnText( stmt.m_stmt, 1 ).value_or( "" );
        change.change = columnText( stmt.m_stmt, 2 ).value_or( "" );
        change.before = columnText( stmt.m_stmt, 3 );
        change.after = columnText( stmt.m_stmt, 4 );
        changes.push_back( std::move( change ) );
    }

    return changes;
}


JOURNAL_FILES JOURNAL_REPLAYER::SnapshotFiles( int aIndex )
{
    JOURNAL_FILES files;

    if( aIndex < 0 || aIndex >= (int) m_events.size() || !m_db )
        return files;

    STMT stmt( m_db, "SELECT file, content FROM snapshots WHERE event_id = ? ORDER BY rowid" );

    if( !stmt.m_stmt )
        return files;

    sqlite3_bind_int64( stmt.m_stmt, 1, m_events[aIndex].id );

    while( sqlite3_step( stmt.m_stmt ) == SQLITE_ROW )
    {
        files.emplace_back( columnText( stmt.m_stmt, 0 ).value_or( "" ), columnText( stmt.m_stmt, 1 ).value_or( "" ) );
    }

    return files;
}


std::vector<JOURNAL_ITEM_STATE> JOURNAL_REPLAYER::StatesForEvent( int aIndex )
{
    std::vector<JOURNAL_ITEM_STATE> states;

    if( aIndex < 0 || aIndex >= (int) m_events.size() )
        return states;

    const JOURNAL_EVENT& event = m_events[aIndex];

    if( event.kind == "commit" || event.kind == "redo" )
    {
        int64_t commitId = event.kind == "commit" ? event.id : event.ref;

        for( CHANGE& change : loadChanges( commitId ) )
        {
            JOURNAL_ITEM_STATE state{ change.sheet, change.kiid, std::nullopt };

            if( change.change != "delete" )
                state.state = std::move( change.after );

            states.push_back( std::move( state ) );
        }
    }
    else if( event.kind == "undo" )
    {
        std::vector<CHANGE> changes = loadChanges( event.ref );

        // Reverse order, so an item changed twice in one commit ends in its first state.
        for( auto it = changes.rbegin(); it != changes.rend(); ++it )
        {
            JOURNAL_ITEM_STATE state{ it->sheet, it->kiid, std::nullopt };

            if( it->change != "add" )
            {
                // A modify recorded without its before-state cannot be reverted.
                if( !it->before )
                    continue;

                state.state = std::move( it->before );
            }

            states.push_back( std::move( state ) );
        }
    }

    return states;
}


bool JOURNAL_REPLAYER::applyEvent( int aIndex )
{
    const JOURNAL_EVENT& event = m_events[aIndex];

    if( event.kind == "snapshot" )
    {
        JOURNAL_FILES files = SnapshotFiles( aIndex );

        // A snapshot that holds no files for this editor (e.g. a board saved before it existed
        // on disk) is not an anchor.
        if( files.empty() )
            return true;

        m_lastAnchor = aIndex;
        return m_applier->LoadState( files );
    }

    bool ok = m_applier->Apply( StatesForEvent( aIndex ) );

    if( aIndex - m_lastAnchor >= KEYFRAME_INTERVAL )
    {
        m_keyframes[aIndex] = m_applier->SaveState();
        m_lastAnchor = aIndex;
    }

    return ok;
}


bool JOURNAL_REPLAYER::SeekTo( int aIndex )
{
    if( !m_applier || m_events.empty() )
        return false;

    aIndex = std::clamp( aIndex, 0, (int) m_events.size() - 1 );

    int start = m_position + 1;

    if( aIndex < m_position || m_position < 0 )
    {
        // Restart from the nearest anchor at or before the target: a snapshot or a keyframe.
        int anchor = -1;

        for( int ii = aIndex; ii >= 0; --ii )
        {
            if( m_keyframes.count( ii ) || m_events[ii].kind == "snapshot" )
            {
                anchor = ii;
                break;
            }
        }

        if( anchor >= 0 && m_keyframes.count( anchor ) )
        {
            m_applier->LoadState( m_keyframes[anchor] );
            m_lastAnchor = anchor;
            start = anchor + 1;
        }
        else if( anchor >= 0 )
        {
            start = anchor; // applyEvent loads the snapshot
        }
        else
        {
            m_applier->LoadState( {} );
            m_lastAnchor = -1;
            start = 0;
        }
    }
    else
    {
        // Moving forward: jump over intermediate events when a later anchor exists.
        for( int ii = aIndex; ii > m_position; --ii )
        {
            if( m_keyframes.count( ii ) )
            {
                m_applier->LoadState( m_keyframes[ii] );
                m_lastAnchor = ii;
                start = ii + 1;
                break;
            }

            if( m_events[ii].kind == "snapshot" )
            {
                start = ii;
                break;
            }
        }
    }

    bool ok = true;

    for( int ii = start; ii <= aIndex; ++ii )
    {
        if( !applyEvent( ii ) )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: event %lld did not apply cleanly" ),
                        (long long) m_events[ii].id );
            ok = false;
        }
    }

    m_position = aIndex;
    return ok;
}
