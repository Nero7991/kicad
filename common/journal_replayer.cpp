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
#include <journal_snapshot_codec.h>

#include <regex>

#include <wx/filename.h>

#include <wx/filefn.h>

#include <wx/ffile.h>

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

    if( m_applier )
        m_applier->ForgetHistory();

    if( sqlite3_open_v2( aPath.utf8_str(), &m_db, SQLITE_OPEN_READONLY, nullptr ) != SQLITE_OK )
    {
        if( aError )
            *aError = wxString::Format( wxS( "Cannot open journal '%s': %s" ), aPath,
                                        m_db ? sqlite3_errmsg( m_db ) : "out of memory" );

        Close();
        return false;
    }

    sqlite3_busy_timeout( m_db, 5000 );
    m_hasEncoding = JOURNAL_SNAPSHOT_CODEC::HasEncodingColumns( m_db );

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

    int rc;

    while( ( rc = sqlite3_step( stmt.m_stmt ) ) == SQLITE_ROW )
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

    if( rc != SQLITE_DONE )
    {
        if( aError )
            *aError = wxString::Format( wxS( "Cannot read journal '%s': %s" ), aPath, sqlite3_errmsg( m_db ) );

        Close();
        return false;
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
    m_keyframeBytes = 0;
    m_emptySnapshots.clear();
    m_snapshotMemo.clear();
    m_hasEncoding = false;
    m_position = -1;
    m_lastAnchor = -1;
}


void JOURNAL_REPLAYER::SetApplier( JOURNAL_APPLIER* aApplier )
{
    m_applier = aApplier;

    if( m_applier )
        m_applier->ForgetHistory();

    ClearKeyframes();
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
    {
        m_readError = true;
        return changes;
    }

    sqlite3_bind_int64( stmt.m_stmt, 1, aEventId );

    int rc;

    while( ( rc = sqlite3_step( stmt.m_stmt ) ) == SQLITE_ROW )
    {
        CHANGE change;
        change.sheet = columnText( stmt.m_stmt, 0 ).value_or( "" );
        change.kiid = columnText( stmt.m_stmt, 1 ).value_or( "" );
        change.change = columnText( stmt.m_stmt, 2 ).value_or( "" );
        change.before = columnText( stmt.m_stmt, 3 );
        change.after = columnText( stmt.m_stmt, 4 );
        changes.push_back( std::move( change ) );
    }

    if( rc != SQLITE_DONE )
    {
        wxLogTrace( traceEditJournal, wxS( "Replay: cannot read changes of event %lld: %s" ), (long long) aEventId,
                    sqlite3_errmsg( m_db ) );
        m_readError = true;
    }

    return changes;
}


std::vector<JOURNAL_REPLAYER::CHANGE> JOURNAL_REPLAYER::RecordedChanges( int aIndex )
{
    if( aIndex < 0 || aIndex >= (int) m_events.size() || !m_db )
        return {};

    const JOURNAL_EVENT& event = m_events[aIndex];

    if( event.kind == "commit" )
        return loadChanges( event.id );

    if( ( event.kind == "undo" || event.kind == "redo" ) && event.ref )
        return loadChanges( event.ref );

    return {};
}


JOURNAL_FILES JOURNAL_REPLAYER::SnapshotFiles( int aIndex )
{
    JOURNAL_FILES files;

    if( aIndex < 0 || aIndex >= (int) m_events.size() || !m_db )
        return files;

    STMT stmt( m_db, "SELECT file FROM snapshots WHERE event_id = ? ORDER BY rowid" );

    if( !stmt.m_stmt )
    {
        m_readError = true;
        return files;
    }

    sqlite3_bind_int64( stmt.m_stmt, 1, m_events[aIndex].id );

    int rc;

    std::vector<std::string> names;

    while( ( rc = sqlite3_step( stmt.m_stmt ) ) == SQLITE_ROW )
        names.push_back( columnText( stmt.m_stmt, 0 ).value_or( "" ) );

    if( rc != SQLITE_DONE )
    {
        m_readError = true;
        return files;
    }

    // Deltas are resolved against earlier snapshots; a missing or corrupt base fails the read.
    for( const std::string& name : names )
    {
        std::string content;

        if( !JOURNAL_SNAPSHOT_CODEC::ReadFile( m_db, m_hasEncoding, m_events[aIndex].id, name, &content, nullptr,
                                               &m_snapshotMemo ) )
        {
            m_readError = true;
            files.clear();
            return files;
        }

        files.emplace_back( name, std::move( content ) );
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
        if( !event.ref )
        {
            // The editor logs a snapshot right after an undo it could not resolve.
            wxLogTrace( traceEditJournal, wxS( "Replay: undo event %lld names no commit" ), (long long) event.id );
        }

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
        {
            m_emptySnapshots.insert( aIndex );
            return !m_readError;
        }

        m_lastAnchor = aIndex;
        return m_applier->LoadState( files );
    }

    m_readError = false;
    std::vector<JOURNAL_ITEM_STATE> states = StatesForEvent( aIndex );

    if( m_readError )
        return false;

    m_applier->m_history = this;
    m_applier->m_historyIndex = aIndex;

    bool ok = false;

    try
    {
        ok = m_applier->Apply( states );
    }
    catch( ... )
    {
        m_applier->m_history = nullptr;
        throw;
    }

    m_applier->m_history = nullptr;

    // Never preserve a state that did not apply cleanly.
    if( ok && aIndex - m_lastAnchor >= KEYFRAME_INTERVAL )
    {
        storeKeyframe( aIndex, m_applier->SaveState() );
        m_lastAnchor = aIndex;
    }

    return ok;
}


bool JOURNAL_REPLAYER::isAnchor( int aIndex )
{
    if( m_keyframes.count( aIndex ) )
        return true;

    if( m_events[aIndex].kind != "snapshot" || m_emptySnapshots.count( aIndex ) )
        return false;

    STMT stmt( m_db, "SELECT 1 FROM snapshots WHERE event_id = ? LIMIT 1" );

    if( stmt.m_stmt )
    {
        sqlite3_bind_int64( stmt.m_stmt, 1, m_events[aIndex].id );

        if( sqlite3_step( stmt.m_stmt ) == SQLITE_ROW )
            return true;
    }

    m_emptySnapshots.insert( aIndex );
    return false;
}


void JOURNAL_REPLAYER::storeKeyframe( int aIndex, JOURNAL_FILES aState )
{
    auto sizeOf = []( const JOURNAL_FILES& aFiles )
    {
        size_t bytes = 0;

        for( const auto& [name, content] : aFiles )
            bytes += name.size() + content.size();

        return bytes;
    };

    // Bound memory: drop the keyframes farthest from the new one.
    size_t bytes = sizeOf( aState );

    while( !m_keyframes.empty() && m_keyframeBytes + bytes > m_keyframeBudget )
    {
        auto first = m_keyframes.begin();
        auto last = std::prev( m_keyframes.end() );
        auto victim = ( aIndex - first->first ) >= ( last->first - aIndex ) ? first : last;

        m_keyframeBytes -= sizeOf( victim->second );
        m_keyframes.erase( victim );
    }

    m_keyframeBytes += bytes;
    m_keyframes[aIndex] = std::move( aState );
}


bool JOURNAL_REPLAYER::SeekTo( int aIndex )
{
    if( !m_applier || m_events.empty() )
        return false;

    aIndex = std::clamp( aIndex, 0, (int) m_events.size() - 1 );

    int  start = m_position + 1;
    bool ok = true;

    if( aIndex < m_position || m_position < 0 )
    {
        // Restart from the nearest anchor at or before the target: a snapshot or a keyframe.
        int anchor = -1;

        for( int ii = aIndex; ii >= 0; --ii )
        {
            if( isAnchor( ii ) )
            {
                anchor = ii;
                break;
            }
        }

        if( anchor >= 0 && m_keyframes.count( anchor ) )
        {
            ok = m_applier->LoadState( m_keyframes[anchor] );
            m_lastAnchor = anchor;
            start = anchor + 1;
        }
        else if( anchor >= 0 )
        {
            start = anchor; // applyEvent loads the snapshot
        }
        else
        {
            ok = m_applier->LoadState( {} );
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
                ok = m_applier->LoadState( m_keyframes[ii] );
                m_lastAnchor = ii;
                start = ii + 1;
                break;
            }

            if( isAnchor( ii ) )
            {
                start = ii;
                break;
            }
        }
    }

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


std::vector<KIID> JournalGroupMembers( const std::string& aState )
{
    static const std::regex membersRe( R"re(\(members((?:\s+"[^"]*")+)\s*\))re" );
    static const std::regex uuidRe( R"re("([^"]*)")re" );

    std::vector<KIID> members;
    std::smatch       match;

    if( std::regex_search( aState, match, membersRe ) )
    {
        std::string list = match[1].str();

        for( std::sregex_iterator it( list.begin(), list.end(), uuidRe ), end; it != end; ++it )
            members.emplace_back( wxString::FromUTF8( ( *it )[1].str() ) );
    }

    return members;
}


namespace
{
/// Split a path into its components, either separator accepted.
std::vector<wxString> pathComponents( const wxString& aPath )
{
    std::vector<wxString> parts;
    wxString              part;

    for( wxUniChar c : aPath )
    {
        if( c == '/' || c == '\\' )
        {
            if( !part.IsEmpty() )
                parts.push_back( part );

            part.clear();
        }
        else
        {
            part += c;
        }
    }

    if( !part.IsEmpty() )
        parts.push_back( part );

    return parts;
}


/// Absolute path with "." and ".." resolved textually (wxFileName leaves a trailing "..").
wxString normalizedPath( const wxString& aPath )
{
    wxFileName fn( aPath );
    fn.MakeAbsolute();

    wxString              full = fn.GetFullPath();
    wxString              volume = fn.HasVolume() ? fn.GetVolume() + wxFileName::GetVolumeSeparator() : wxString();
    std::vector<wxString> resolved;

    for( const wxString& part : pathComponents( full.Mid( volume.Length() ) ) )
    {
        if( part == wxS( "." ) )
            continue;

        if( part == wxS( ".." ) )
        {
            if( !resolved.empty() )
                resolved.pop_back();

            continue;
        }

        resolved.push_back( part );
    }

    wxString path = volume;

    for( const wxString& part : resolved )
        path << wxFileName::GetPathSeparator() << part;

    return path.IsEmpty() ? wxString( wxFileName::GetPathSeparator() ) : path;
}
} // namespace


bool JournalSamePath( const wxString& aPathA, const wxString& aPathB )
{
#ifdef _WIN32
    return normalizedPath( aPathA ).CmpNoCase( normalizedPath( aPathB ) ) == 0;
#else
    return normalizedPath( aPathA ) == normalizedPath( aPathB );
#endif
}


bool JournalOutputPath( const wxString& aOutputDir, const std::string& aKey, wxString* aPath )
{
    wxString key = wxString::FromUTF8( aKey );

    if( key.IsEmpty() || key.StartsWith( wxS( "/" ) ) || key.StartsWith( wxS( "\\" ) ) || key.Contains( wxS( ":" ) ) )
        return false;

    // Resolve the key on its own: it must never climb above the output folder, even briefly,
    // and must name something below it.
    std::vector<wxString> parts;

    for( const wxString& part : pathComponents( key ) )
    {
        if( part == wxS( "." ) )
            continue;

        if( part == wxS( ".." ) )
        {
            if( parts.empty() )
                return false;

            parts.pop_back();
            continue;
        }

        parts.push_back( part );
    }

    if( parts.empty() )
        return false;

    wxString path = normalizedPath( aOutputDir );

    for( const wxString& part : parts )
        path << wxFileName::GetPathSeparator() << part;

    *aPath = path;
    return true;
}


bool JournalWriteFile( const wxString& aPath, const std::string& aContent )
{
    wxLogNull silence; // failures are reported by the caller
    wxString  temp = aPath + wxS( ".replay-tmp" );

    {
        wxFFile file( temp, wxS( "wb" ) );

        if( !file.IsOpened() || !file.Write( aContent.data(), aContent.size() ) || !file.Close() )
        {
            wxRemoveFile( temp );
            return false;
        }
    }

    if( !wxRenameFile( temp, aPath, true ) )
    {
        wxRemoveFile( temp );
        return false;
    }

    return true;
}
