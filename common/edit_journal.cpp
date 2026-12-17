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

#include <edit_journal.h>
#include <journal_snapshot_codec.h>

#include <chrono>
#include <map>

#include <sqlite3.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/log.h>
#include <wx/utils.h>

#include <build_version.h>
#include <eda_base_frame.h>
#include <ki_exception.h>
#include <pgm_base.h>
#include <settings/common_settings.h>


const wxChar* const traceEditJournal = wxT( "KICAD_EDIT_JOURNAL" );


static const char* SCHEMA_SQL = R"SQL(
CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT);

CREATE TABLE IF NOT EXISTS events (
    id        INTEGER PRIMARY KEY,
    ts        REAL NOT NULL,
    editor    TEXT NOT NULL,
    kind      TEXT NOT NULL,
    label     TEXT,
    ref_event INTEGER REFERENCES events(id)
);

CREATE TABLE IF NOT EXISTS changes (
    event_id  INTEGER NOT NULL REFERENCES events(id),
    kiid      TEXT NOT NULL,
    item_type TEXT NOT NULL,
    change    TEXT NOT NULL,
    sheet     TEXT,
    before    TEXT,
    after     TEXT
);

CREATE INDEX IF NOT EXISTS changes_event ON changes(event_id);

CREATE TABLE IF NOT EXISTS snapshots (
    event_id   INTEGER NOT NULL REFERENCES events(id),
    file       TEXT NOT NULL,
    content    BLOB NOT NULL,
    encoding   TEXT,
    base_event INTEGER
);

CREATE INDEX IF NOT EXISTS snapshots_event ON snapshots(event_id);
)SQL";


static double nowSeconds()
{
    using namespace std::chrono;
    return duration<double>( system_clock::now().time_since_epoch() ).count();
}


std::atomic<EDIT_JOURNAL::SEQ> EDIT_JOURNAL::s_nextSeq{ 1 };


static const char* kindName( int aKind )
{
    static const char* names[] = { "commit", "undo", "redo", "snapshot" };
    return names[aKind];
}


static std::mutex                                      s_listenerMutex;
static std::shared_ptr<EDIT_JOURNAL::WRITTEN_LISTENER> s_listener;


void EDIT_JOURNAL::SetWrittenListener( WRITTEN_LISTENER aListener )
{
    std::lock_guard<std::mutex> lock( s_listenerMutex );

    if( aListener )
        s_listener = std::make_shared<WRITTEN_LISTENER>( std::move( aListener ) );
    else
        s_listener.reset();
}


EDIT_JOURNAL::EDIT_JOURNAL( EDITOR aEditor ) :
        m_editor( aEditor )
{
}


EDIT_JOURNAL::~EDIT_JOURNAL()
{
    Close();
}


bool EDIT_JOURNAL::IsEnabled()
{
    wxString env;

    if( wxGetEnv( wxS( "KICAD_EDIT_JOURNAL" ), &env ) )
        return env == wxS( "1" ) || env.CmpNoCase( wxS( "true" ) ) == 0;

    if( PGM_BASE* pgm = PgmOrNull() )
    {
        if( COMMON_SETTINGS* settings = pgm->GetCommonSettings() )
            return settings->m_EditJournal.enabled;
    }

    return false;
}


wxString EDIT_JOURNAL::JournalPathForProject( const wxString& aProjectFullPath )
{
    wxFileName fn( aProjectFullPath );
    fn.SetExt( FileExtension() );
    return fn.GetFullPath();
}


std::string EDIT_JOURNAL::ReadFileContent( const wxString& aPath )
{
    wxFFile     file( aPath, wxS( "rb" ) );
    std::string content;

    if( !file.IsOpened() )
        return content;

    wxFileOffset len = file.Length();

    if( len > 0 )
    {
        content.resize( (size_t) len );
        content.resize( file.Read( content.data(), (size_t) len ) );
    }

    return content;
}


std::vector<EDIT_JOURNAL_CHANGE> EDIT_JOURNAL::Coalesce( std::vector<EDIT_JOURNAL_CHANGE> aChanges )
{
    std::vector<std::optional<EDIT_JOURNAL_CHANGE>>       merged;
    std::map<std::pair<std::string, std::string>, size_t> indexByItem;

    for( EDIT_JOURNAL_CHANGE& change : aChanges )
    {
        auto key = std::make_pair( change.sheet, change.kiid );
        auto it = indexByItem.find( key );

        if( it == indexByItem.end() )
        {
            indexByItem[key] = merged.size();
            merged.emplace_back( std::move( change ) );
            continue;
        }

        EDIT_JOURNAL_CHANGE& first = *merged[it->second];

        if( first.change == "add" && change.change == "delete" )
        {
            merged[it->second].reset();
            indexByItem.erase( it );
        }
        else if( first.change == "add" )
        {
            first.after = std::move( change.after );
        }
        else if( first.change == "delete" && change.change == "add" )
        {
            first.change = "modify";
            first.after = std::move( change.after );
        }
        else if( change.change == "delete" )
        {
            first.change = "delete";
            first.after.reset();
        }
        else
        {
            first.after = std::move( change.after );
        }
    }

    std::vector<EDIT_JOURNAL_CHANGE> result;

    for( std::optional<EDIT_JOURNAL_CHANGE>& change : merged )
    {
        if( change )
            result.push_back( std::move( *change ) );
    }

    return result;
}


bool EDIT_JOURNAL::Open( const wxString& aPath )
{
    Close();

    int rc = sqlite3_open_v2( aPath.utf8_str(), &m_db,
                              SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr );

    if( rc != SQLITE_OK )
    {
        wxLogTrace( traceEditJournal, wxS( "Cannot open journal %s: %s" ), aPath,
                    m_db ? sqlite3_errmsg( m_db ) : "out of memory" );
        sqlite3_close( m_db );
        m_db = nullptr;
        return false;
    }

    // The board and schematic editors may each hold a connection to the same journal.
    sqlite3_busy_timeout( m_db, m_busyTimeoutMs );

    if( !initSchema() || !prepareStatements() )
    {
        m_snapshots.clear();
        finalizeStatements();
        sqlite3_close( m_db );
        m_db = nullptr;
        return false;
    }

    loadSnapshotCache();

    m_path = aPath;
    m_stop = false;
    m_backlogWarned = false;
    m_firstSeq = s_nextSeq.load();
    m_failures = 0;
    m_failureReported = false;
    m_lastError.clear();
    m_writer = std::thread( &EDIT_JOURNAL::writerLoop, this );

    wxLogTrace( traceEditJournal, wxS( "Opened %s journal %s" ), editorName(), aPath );
    return true;
}


void EDIT_JOURNAL::Close()
{
    if( m_writer.joinable() )
    {
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_stop = true;
        }

        m_wake.notify_all();
        m_writer.join();
    }

    finalizeStatements();

    if( m_db )
    {
        sqlite3_wal_checkpoint_v2( m_db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr );
        sqlite3_close( m_db );
        m_db = nullptr;
        wxLogTrace( traceEditJournal, wxS( "Closed journal %s" ), m_path );
    }

    std::lock_guard<std::mutex> lock( m_mutex );
    m_queue.clear();
    m_seqToId.clear();
    m_snapshots.clear();
    m_path.clear();
}


bool EDIT_JOURNAL::initSchema()
{
    char* err = nullptr;

    // WAL keeps the journal valid up to the last committed transaction if KiCad dies.
    const char* pragmas = "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;";

    if( sqlite3_exec( m_db, pragmas, nullptr, nullptr, &err ) != SQLITE_OK
        || sqlite3_exec( m_db, SCHEMA_SQL, nullptr, nullptr, &err ) != SQLITE_OK )
    {
        wxLogTrace( traceEditJournal, wxS( "Journal schema error: %s" ), err ? err : "" );
        sqlite3_free( err );
        return false;
    }

    sqlite3_stmt* stmt = nullptr;

    if( sqlite3_prepare_v2( m_db, "INSERT OR IGNORE INTO meta(key, value) VALUES(?, ?)", -1, &stmt, nullptr )
        != SQLITE_OK )
    {
        return false;
    }

    std::string version = std::to_string( SCHEMA_VERSION );
    std::string kicad = GetBuildVersion().ToStdString();
    std::string created = std::to_string( nowSeconds() );

    std::pair<const char*, const std::string*> rows[] = { { "schema_version", &version },
                                                          { "kicad_version", &kicad },
                                                          { "created_at", &created } };

    for( const auto& [key, value] : rows )
    {
        sqlite3_bind_text( stmt, 1, key, -1, SQLITE_STATIC );
        sqlite3_bind_text( stmt, 2, value->c_str(), (int) value->size(), SQLITE_STATIC );
        sqlite3_step( stmt );
        sqlite3_reset( stmt );
    }

    sqlite3_finalize( stmt );

    // Never append to a journal written by a newer schema; upgrade older ones in place.
    int stored = 0;

    if( sqlite3_prepare_v2( m_db, "SELECT value FROM meta WHERE key = 'schema_version'", -1, &stmt, nullptr )
        == SQLITE_OK )
    {
        if( sqlite3_step( stmt ) == SQLITE_ROW )
            stored = sqlite3_column_int( stmt, 0 );

        sqlite3_finalize( stmt );
    }

    if( stored == 1 )
    {
        // Schema 2 adds snapshot encodings; schema 1 rows read as raw text.
        const char* upgrade = "BEGIN IMMEDIATE;"
                              "ALTER TABLE snapshots ADD COLUMN encoding TEXT;"
                              "ALTER TABLE snapshots ADD COLUMN base_event INTEGER;"
                              "UPDATE meta SET value = '2' WHERE key = 'schema_version';"
                              "COMMIT;";

        if( sqlite3_exec( m_db, upgrade, nullptr, nullptr, &err ) != SQLITE_OK )
        {
            wxLogTrace( traceEditJournal, wxS( "Cannot upgrade journal schema: %s" ), err ? err : "" );
            sqlite3_free( err );
            sqlite3_exec( m_db, "ROLLBACK", nullptr, nullptr, nullptr );
            return false;
        }

        stored = 2;
    }

    if( stored != SCHEMA_VERSION )
    {
        wxLogTrace( traceEditJournal, wxS( "Journal schema version %d is not %d" ), stored, SCHEMA_VERSION );
        return false;
    }

    return true;
}


void EDIT_JOURNAL::loadSnapshotCache()
{
    m_snapshots.clear();

    // The newest snapshot of each file this editor wrote is the base for the next delta.
    sqlite3_stmt* stmt = nullptr;
    const char*   sql = "SELECT s.file, MAX( s.event_id ) FROM snapshots s JOIN events e ON e.id = s.event_id "
                        "WHERE e.editor = ? GROUP BY s.file";

    if( sqlite3_prepare_v2( m_db, sql, -1, &stmt, nullptr ) != SQLITE_OK )
        return;

    sqlite3_bind_text( stmt, 1, editorName(), -1, SQLITE_STATIC );

    std::vector<std::pair<std::string, int64_t>> latest;

    while( sqlite3_step( stmt ) == SQLITE_ROW )
    {
        if( const char* file = (const char*) sqlite3_column_text( stmt, 0 ) )
            latest.emplace_back( file, sqlite3_column_int64( stmt, 1 ) );
    }

    sqlite3_finalize( stmt );

    for( const auto& [file, eventId] : latest )
    {
        SNAPSHOT_STATE state;
        state.eventId = eventId;

        // A file that does not decode simply starts a new chain with a full copy.
        if( JOURNAL_SNAPSHOT_CODEC::ReadFile( m_db, true, eventId, file, &state.content, &state.depth ) )
            m_snapshots[file] = std::move( state );
    }
}


bool EDIT_JOURNAL::prepareStatements()
{
    auto prepare = [&]( const char* aSql, sqlite3_stmt** aStmt )
    {
        return sqlite3_prepare_v2( m_db, aSql, -1, aStmt, nullptr ) == SQLITE_OK;
    };

    return prepare( "INSERT INTO events(ts, editor, kind, label, ref_event) VALUES(?, ?, ?, ?, ?)", &m_insertEvent )
           && prepare( "INSERT INTO changes(event_id, kiid, item_type, change, sheet, before, after) "
                       "VALUES(?, ?, ?, ?, ?, ?, ?)",
                       &m_insertChange )
           && prepare( "INSERT INTO snapshots(event_id, file, content, encoding, base_event) VALUES(?, ?, ?, ?, ?)",
                       &m_insertSnapshot );
}


void EDIT_JOURNAL::finalizeStatements()
{
    for( sqlite3_stmt** stmt : { &m_insertEvent, &m_insertChange, &m_insertSnapshot } )
    {
        sqlite3_finalize( *stmt );
        *stmt = nullptr;
    }
}


EDIT_JOURNAL::SEQ EDIT_JOURNAL::enqueue( std::unique_ptr<RECORD> aRecord )
{
    if( !IsOpen() )
        return 0;

    aRecord->ts = nowSeconds();
    SEQ seq = 0;

    {
        std::lock_guard<std::mutex> lock( m_mutex );
        seq = s_nextSeq++;
        aRecord->seq = seq;
        m_queue.push_back( std::move( aRecord ) );

        // The queue is unbounded by design: the UI must never wait on the journal.
        if( m_queue.size() > BACKLOG_WARNING && !m_backlogWarned )
        {
            m_backlogWarned = true;
            wxLogTrace( traceEditJournal, wxS( "Journal writer is %zu records behind" ), m_queue.size() );
        }
    }

    m_wake.notify_one();
    return seq;
}


EDIT_JOURNAL::SEQ EDIT_JOURNAL::LogCommit( const wxString& aLabel, std::vector<EDIT_JOURNAL_CHANGE> aChanges )
{
    auto record = std::make_unique<RECORD>();
    record->kind = KIND::COMMIT;
    record->label = aLabel.ToStdString( wxConvUTF8 );
    record->changes = std::move( aChanges );
    return enqueue( std::move( record ) );
}


void EDIT_JOURNAL::LogUndo( const wxString& aLabel, SEQ aRef )
{
    auto record = std::make_unique<RECORD>();
    record->kind = KIND::UNDO;
    record->label = aLabel.ToStdString( wxConvUTF8 );
    record->ref = aRef;
    enqueue( std::move( record ) );
}


void EDIT_JOURNAL::LogRedo( const wxString& aLabel, SEQ aRef )
{
    auto record = std::make_unique<RECORD>();
    record->kind = KIND::REDO;
    record->label = aLabel.ToStdString( wxConvUTF8 );
    record->ref = aRef;
    enqueue( std::move( record ) );
}


EDIT_JOURNAL::SEQ EDIT_JOURNAL::LogSnapshot( const wxString&                                  aLabel,
                                             std::vector<std::pair<std::string, std::string>> aFiles )
{
    auto record = std::make_unique<RECORD>();
    record->kind = KIND::SNAPSHOT;
    record->label = aLabel.ToStdString( wxConvUTF8 );
    record->files = std::move( aFiles );
    return enqueue( std::move( record ) );
}


bool EDIT_JOURNAL::LogUndoRedo( const wxString& aLabel, const std::vector<SEQ>& aTags, bool aIsRedo )
{
    if( !IsOpen() )
        return true;

    bool resolved = !aTags.empty();

    auto log = [&]( SEQ aSeq )
    {
        if( aSeq == NOTHING_JOURNALED )
            return;

        if( aSeq < m_firstSeq )
        {
            resolved = false;
            return;
        }

        if( aIsRedo )
            LogRedo( aLabel, aSeq );
        else
            LogUndo( aLabel, aSeq );
    };

    if( aIsRedo )
    {
        for( SEQ seq : aTags )
            log( seq );
    }
    else
    {
        for( auto it = aTags.rbegin(); it != aTags.rend(); ++it )
            log( *it );
    }

    return resolved;
}


bool EDIT_JOURNAL::Flush( int aTimeoutMs )
{
    std::unique_lock<std::mutex> lock( m_mutex );
    return m_drained.wait_for( lock, std::chrono::milliseconds( aTimeoutMs ),
                               [&]()
                               {
                                   return ( m_queue.empty() && !m_writing ) || !m_writer.joinable();
                               } );
}


size_t EDIT_JOURNAL::FailureCount() const
{
    std::lock_guard<std::mutex> lock( m_mutex );
    return m_failures;
}


wxString EDIT_JOURNAL::LastError() const
{
    std::lock_guard<std::mutex> lock( m_mutex );
    return wxString::FromUTF8( m_lastError );
}


void EDIT_JOURNAL::RunHook( std::unique_ptr<EDIT_JOURNAL>& aJournal, EDA_BASE_FRAME* aFrame,
                            const std::function<void()>& aHook )
{
    wxString problem;

    try
    {
        aHook();
    }
    catch( const IO_ERROR& e )
    {
        problem = e.What();
    }
    catch( const std::exception& e )
    {
        problem = wxString::FromUTF8( e.what() );
    }
    catch( ... )
    {
        problem = wxS( "unknown error" );
    }

    if( !problem.IsEmpty() )
    {
        wxLogTrace( traceEditJournal, wxS( "Journal hook failed: %s" ), problem );
        aJournal.reset();
    }
    else if( aJournal && !aJournal->m_failureReported && aJournal->FailureCount() > 0 )
    {
        aJournal->m_failureReported = true;
        problem = aJournal->LastError();
    }

    if( !problem.IsEmpty() && aFrame )
    {
        aFrame->ShowInfoBarWarning( wxString::Format( _( "The edit journal could not record changes (%s). "
                                                         "Replay of this session may be incomplete." ),
                                                      problem ) );
    }
}


size_t EDIT_JOURNAL::PendingCount() const
{
    std::lock_guard<std::mutex> lock( m_mutex );
    return m_queue.size() + ( m_writing ? 1 : 0 );
}


int64_t EDIT_JOURNAL::EventIdForSeq( SEQ aSeq ) const
{
    std::lock_guard<std::mutex> lock( m_mutex );
    auto                        it = m_seqToId.find( aSeq );
    return it == m_seqToId.end() ? 0 : it->second;
}


void EDIT_JOURNAL::writerLoop()
{
    std::unique_lock<std::mutex> lock( m_mutex );

    while( true )
    {
        m_wake.wait( lock,
                     [&]()
                     {
                         return m_stop || !m_queue.empty();
                     } );

        if( m_queue.empty() )
        {
            if( m_stop )
                break;

            continue;
        }

        std::unique_ptr<RECORD> record = std::move( m_queue.front() );
        m_queue.pop_front();
        m_writing = true;
        lock.unlock();

        bool ok = false;

        try
        {
            ok = write( *record );
        }
        catch( const std::exception& e )
        {
            // An exception escaping this thread would terminate KiCad.
            std::lock_guard<std::mutex> errLock( m_mutex );
            m_lastError = e.what();
        }

        if( ok )
            notifyWritten( *record );

        lock.lock();
        m_writing = false;

        if( !ok )
        {
            m_failures++;

            // While closing, do not keep the UI waiting on a journal that cannot be written.
            if( m_stop )
            {
                m_failures += m_queue.size();
                m_queue.clear();
            }
        }

        if( m_queue.size() < BACKLOG_WARNING / 2 )
            m_backlogWarned = false;

        m_drained.notify_all();
    }

    m_drained.notify_all();
}


void EDIT_JOURNAL::notifyWritten( const RECORD& aRecord )
{
    std::shared_ptr<WRITTEN_LISTENER> listener;

    {
        std::lock_guard<std::mutex> lock( s_listenerMutex );
        listener = s_listener;
    }

    if( !listener )
        return;

    WRITTEN_EVENT event;
    event.editor = m_editor;
    event.path = m_path.ToStdString( wxConvUTF8 );
    event.ts = aRecord.ts;
    event.kind = kindName( static_cast<int>( aRecord.kind ) );
    event.label = aRecord.label;

    {
        std::lock_guard<std::mutex> lock( m_mutex );
        auto                        id = m_seqToId.find( aRecord.seq );

        // A snapshot identical to the last one is not written again.
        if( id == m_seqToId.end() )
            return;

        event.id = id->second;

        if( auto ref = m_seqToId.find( aRecord.ref ); aRecord.ref && ref != m_seqToId.end() )
            event.ref = ref->second;
    }

    for( const EDIT_JOURNAL_CHANGE& change : aRecord.changes )
        event.items.push_back( { change.sheet, change.kiid, change.itemType, change.change } );

    try
    {
        ( *listener )( event );
    }
    catch( const std::exception& e )
    {
        wxLogTrace( traceEditJournal, wxS( "Journal listener failed: %s" ), e.what() );
    }
}


bool EDIT_JOURNAL::sameAsLastSnapshot( const RECORD& aRecord )
{
    // Reopening an unchanged design should not store another copy of it.
    sqlite3_stmt* last = nullptr;
    sqlite3_prepare_v2( m_db, "SELECT id, kind FROM events WHERE editor = ? ORDER BY id DESC LIMIT 1", -1, &last,
                        nullptr );
    sqlite3_bind_text( last, 1, editorName(), -1, SQLITE_STATIC );

    int64_t lastId = 0;
    bool    lastIsSnapshot = false;

    if( sqlite3_step( last ) == SQLITE_ROW )
    {
        lastId = sqlite3_column_int64( last, 0 );
        const char* kind = (const char*) sqlite3_column_text( last, 1 );
        lastIsSnapshot = kind && std::string( kind ) == "snapshot";
    }

    sqlite3_finalize( last );

    if( !lastIsSnapshot )
        return false;

    sqlite3_stmt* count = nullptr;
    int64_t       files = -1;
    sqlite3_prepare_v2( m_db, "SELECT count(*) FROM snapshots WHERE event_id = ?", -1, &count, nullptr );
    sqlite3_bind_int64( count, 1, lastId );

    if( sqlite3_step( count ) == SQLITE_ROW )
        files = sqlite3_column_int64( count, 0 );

    sqlite3_finalize( count );

    if( files != (int64_t) aRecord.files.size() )
        return false;

    // The cache holds the newest snapshot of every file, decoded.
    for( const auto& [file, content] : aRecord.files )
    {
        auto it = m_snapshots.find( file );

        if( it == m_snapshots.end() || it->second.eventId != lastId || it->second.content != content )
            return false;
    }

    return true;
}


bool EDIT_JOURNAL::write( const RECORD& aRecord )
{
    if( aRecord.kind == KIND::SNAPSHOT && sameAsLastSnapshot( aRecord ) )
        return true;

    // Compress outside the transaction, so the write lock is held only for the inserts.
    std::vector<ENCODED_FILE> encoded;

    for( const auto& [file, content] : aRecord.files )
    {
        ENCODED_FILE out;
        auto         previous = m_snapshots.find( file );

        if( previous != m_snapshots.end() && previous->second.depth < JOURNAL_SNAPSHOT_CODEC::MAX_CHAIN
            && JOURNAL_SNAPSHOT_CODEC::Compress( content, &previous->second.content, &out.data ) )
        {
            out.encoding = JOURNAL_SNAPSHOT_CODEC::ZSTD_DELTA;
            out.base = previous->second.eventId;
            out.depth = previous->second.depth + 1;
        }
        else if( JOURNAL_SNAPSHOT_CODEC::Compress( content, nullptr, &out.data ) )
        {
            out.encoding = JOURNAL_SNAPSHOT_CODEC::ZSTD;
        }
        else
        {
            out.data = content;
            out.encoding = JOURNAL_SNAPSHOT_CODEC::RAW;
        }

        encoded.push_back( std::move( out ) );
    }

    // Each attempt already waits out the busy timeout; retry a lock held elsewhere a few times
    // unless the journal is closing.
    for( int attempt = 0;; ++attempt )
    {
        int     code = SQLITE_OK;
        int64_t eventId = 0;

        if( writeOnce( aRecord, encoded, &code, &eventId ) )
        {
            // Only a committed snapshot may become the base of the next delta.
            for( size_t ii = 0; ii < encoded.size(); ++ii )
            {
                SNAPSHOT_STATE& state = m_snapshots[aRecord.files[ii].first];
                state.eventId = eventId;
                state.content = aRecord.files[ii].second;
                state.depth = encoded[ii].depth;
            }

            return true;
        }

        bool stopping = false;

        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_lastError = sqlite3_errstr( code );
            stopping = m_stop;
        }

        if( stopping || attempt >= 2 || ( code != SQLITE_BUSY && code != SQLITE_LOCKED ) )
            return false;
    }
}


bool EDIT_JOURNAL::writeOnce( const RECORD& aRecord, const std::vector<ENCODED_FILE>& aFiles, int* aErrorCode,
                              int64_t* aEventId )
{
    auto bindOptional = []( sqlite3_stmt* aStmt, int aIdx, const std::optional<std::string>& aValue )
    {
        if( aValue )
            sqlite3_bind_text64( aStmt, aIdx, aValue->c_str(), aValue->size(), SQLITE_STATIC, SQLITE_UTF8 );
        else
            sqlite3_bind_null( aStmt, aIdx );
    };

    auto fail = [&]( const char* aWhat )
    {
        *aErrorCode = sqlite3_extended_errcode( m_db ) & 0xFF;
        wxLogTrace( traceEditJournal, wxS( "Journal write failed (%s): %s" ), aWhat, sqlite3_errmsg( m_db ) );
        sqlite3_exec( m_db, "ROLLBACK", nullptr, nullptr, nullptr );
        return false;
    };

    // One transaction per event: the journal is consistent up to the last committed event.
    if( sqlite3_exec( m_db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr ) != SQLITE_OK )
        return fail( "begin" );

    int64_t refId = 0;

    if( aRecord.ref )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        auto                        it = m_seqToId.find( aRecord.ref );

        if( it != m_seqToId.end() )
            refId = it->second;
    }

    sqlite3_stmt* ev = m_insertEvent;
    sqlite3_reset( ev );
    sqlite3_clear_bindings( ev );
    sqlite3_bind_double( ev, 1, aRecord.ts );
    sqlite3_bind_text( ev, 2, editorName(), -1, SQLITE_STATIC );
    sqlite3_bind_text( ev, 3, kindName( (int) aRecord.kind ), -1, SQLITE_STATIC );
    sqlite3_bind_text( ev, 4, aRecord.label.c_str(), (int) aRecord.label.size(), SQLITE_STATIC );

    if( refId )
        sqlite3_bind_int64( ev, 5, refId );
    else
        sqlite3_bind_null( ev, 5 );

    if( sqlite3_step( ev ) != SQLITE_DONE )
        return fail( "event" );

    int64_t eventId = sqlite3_last_insert_rowid( m_db );

    for( const EDIT_JOURNAL_CHANGE& change : aRecord.changes )
    {
        sqlite3_stmt* ch = m_insertChange;
        sqlite3_reset( ch );
        sqlite3_clear_bindings( ch );
        sqlite3_bind_int64( ch, 1, eventId );
        sqlite3_bind_text( ch, 2, change.kiid.c_str(), (int) change.kiid.size(), SQLITE_STATIC );
        sqlite3_bind_text( ch, 3, change.itemType.c_str(), (int) change.itemType.size(), SQLITE_STATIC );
        sqlite3_bind_text( ch, 4, change.change.c_str(), (int) change.change.size(), SQLITE_STATIC );

        if( change.sheet.empty() )
            sqlite3_bind_null( ch, 5 );
        else
            sqlite3_bind_text( ch, 5, change.sheet.c_str(), (int) change.sheet.size(), SQLITE_STATIC );

        bindOptional( ch, 6, change.before );
        bindOptional( ch, 7, change.after );

        if( sqlite3_step( ch ) != SQLITE_DONE )
            return fail( "change" );
    }

    for( size_t ii = 0; ii < aFiles.size(); ++ii )
    {
        const std::string&  file = aRecord.files[ii].first;
        const ENCODED_FILE& data = aFiles[ii];
        sqlite3_stmt*       sn = m_insertSnapshot;
        sqlite3_reset( sn );
        sqlite3_clear_bindings( sn );
        sqlite3_bind_int64( sn, 1, eventId );
        sqlite3_bind_text( sn, 2, file.c_str(), (int) file.size(), SQLITE_STATIC );
        sqlite3_bind_blob64( sn, 3, data.data.data(), data.data.size(), SQLITE_STATIC );
        sqlite3_bind_text( sn, 4, data.encoding, -1, SQLITE_STATIC );

        if( data.base )
            sqlite3_bind_int64( sn, 5, data.base );
        else
            sqlite3_bind_null( sn, 5 );

        if( sqlite3_step( sn ) != SQLITE_DONE )
            return fail( "snapshot" );
    }

    if( sqlite3_exec( m_db, "COMMIT", nullptr, nullptr, nullptr ) != SQLITE_OK )
        return fail( "commit" );

    // Saves are natural sync points: fold the log into the journal file, so the file alone is
    // complete even if KiCad later exits without closing it.
    if( aRecord.kind == KIND::SNAPSHOT )
        sqlite3_wal_checkpoint_v2( m_db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr );

    *aEventId = eventId;

    std::lock_guard<std::mutex> lock( m_mutex );
    m_seqToId[aRecord.seq] = eventId;
    return true;
}
