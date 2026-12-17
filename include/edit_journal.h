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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <wx/string.h>

struct sqlite3;
struct sqlite3_stmt;
class EDA_BASE_FRAME;

extern const wxChar* const traceEditJournal;


/**
 * One item-level change inside a journaled commit.  Strings are UTF-8 S-expressions produced by
 * the editor's own file formatter, so they can be parsed back by KiCad.
 */
struct EDIT_JOURNAL_CHANGE
{
    std::string                kiid;
    std::string                itemType; ///< item class name, e.g. "PCB_TRACK"
    std::string                change;   ///< "add" | "modify" | "delete"
    std::string                sheet;    ///< schematic screen file, relative to the project
    std::optional<std::string> before;   ///< absent on add
    std::optional<std::string> after;    ///< absent on delete
};


/**
 * Append-only, per-project log of committed edits (see docs/features).
 *
 * All public methods are called from the UI thread and only queue work.  A private writer
 * thread owns the SQLite connection, so editing never waits on disk I/O.  Callers must
 * serialize items before handing them over; the journal never touches KiCad items.
 */
class EDIT_JOURNAL
{
public:
    enum class EDITOR
    {
        PCB,
        SCH
    };

    /// Sequence numbers identify queued events.  They let undo and redo events refer to the
    /// commit they reverse before the database has assigned its id.  They are unique for the
    /// whole process, so a tag left on an undo command by an earlier journal instance can never
    /// name an event of a later one.
    using SEQ = uint64_t;

    /// Tag for an undo command whose commit had nothing to journal (e.g. a zone refill).
    static constexpr SEQ NOTHING_JOURNALED = 0;

    static constexpr int SCHEMA_VERSION = 2; ///< 2: snapshot encodings (see JOURNAL_SNAPSHOT_CODEC)

    /// Warn (trace) once the writer falls this far behind.
    static constexpr size_t BACKLOG_WARNING = 1000;

    explicit EDIT_JOURNAL( EDITOR aEditor );
    ~EDIT_JOURNAL();

    EDIT_JOURNAL( const EDIT_JOURNAL& ) = delete;
    EDIT_JOURNAL& operator=( const EDIT_JOURNAL& ) = delete;

    /**
     * True when journaling is switched on, either by the common preference
     * edit_journal.enabled or the KICAD_EDIT_JOURNAL=1 environment variable.
     */
    static bool IsEnabled();

    /// @return the journal path for a project file (foo.kicad_pro -> foo.kicad_journal).
    static wxString JournalPathForProject( const wxString& aProjectFullPath );

    static wxString FileExtension() { return wxS( "kicad_journal" ); }

    /// Read a whole file for a snapshot.  @return empty on failure.
    static std::string ReadFileContent( const wxString& aPath );

    /**
     * Merge changes to the same item (same sheet and KIID) within one commit, keeping the
     * first before-state and the last after-state.  An add followed by a delete cancels out.
     */
    static std::vector<EDIT_JOURNAL_CHANGE> Coalesce( std::vector<EDIT_JOURNAL_CHANGE> aChanges );

    /**
     * Open (creating if needed) the journal database.  Closes any journal already open.
     * @return false if the database could not be opened or initialized.
     */
    bool Open( const wxString& aPath );

    /// Drain the queue, stop the writer and close the database.
    void Close();

    /// How long one write waits for a lock held by another connection (default 5 s).  Applies
    /// from the next Open().
    void SetBusyTimeout( int aMilliseconds ) { m_busyTimeoutMs = aMilliseconds; }

    bool            IsOpen() const { return m_db != nullptr; }
    const wxString& GetPath() const { return m_path; }
    EDITOR          GetEditor() const { return m_editor; }

    SEQ  LogCommit( const wxString& aLabel, std::vector<EDIT_JOURNAL_CHANGE> aChanges );
    void LogUndo( const wxString& aLabel, SEQ aRef );
    void LogRedo( const wxString& aLabel, SEQ aRef );

    /**
     * Record the full content of project files, as an anchor for replay.
     * @param aFiles pairs of (path relative to the project, file content).
     */
    SEQ LogSnapshot( const wxString& aLabel, std::vector<std::pair<std::string, std::string>> aFiles );

    /**
     * Log the undo (in reverse) or redo (in order) of an undo command tagged with aTags.
     * @return false when the tags cannot be resolved in this journal: the command is untagged
     *         (made before the journal was opened, or outside the commit system) or was tagged
     *         by an earlier journal.  The caller should then log a snapshot so replay stays
     *         anchored to the real design.
     */
    bool LogUndoRedo( const wxString& aLabel, const std::vector<SEQ>& aTags, bool aIsRedo );

    /// Block until every queued record has been written, or aTimeoutMs elapses.
    /// @return true if the queue drained.
    bool Flush( int aTimeoutMs = 10000 );

    /// Events dropped because they could not be written (disk full, locked, read-only...).
    size_t   FailureCount() const;
    wxString LastError() const;

    /**
     * Run an editor hook.  Hooks run inside commit, undo and file code, so nothing may escape
     * them: if aHook throws, aJournal is closed (recording stops for the session).  Either way,
     * the first failure of a journal, including write failures reported by the writer thread,
     * is shown on aFrame's info bar.
     */
    static void RunHook( std::unique_ptr<EDIT_JOURNAL>& aJournal, EDA_BASE_FRAME* aFrame,
                         const std::function<void()>& aHook );

    size_t PendingCount() const;

    /// @return the database id of a session event, once written; 0 if unknown.
    int64_t EventIdForSeq( SEQ aSeq ) const;

    /// An event as written, for listeners.  Item content is left out.
    struct WRITTEN_EVENT
    {
        struct ITEM
        {
            std::string sheet;
            std::string kiid;
            std::string itemType;
            std::string change;
        };

        EDITOR            editor = EDITOR::PCB;
        std::string       path; ///< the journal file, UTF-8
        int64_t           id = 0;
        int64_t           ref = 0; ///< undo and redo: the commit's event id; 0 if unknown
        double            ts = 0.0;
        std::string       kind; ///< "commit" | "undo" | "redo" | "snapshot"
        std::string       label;
        std::vector<ITEM> items;
    };

    using WRITTEN_LISTENER = std::function<void( const WRITTEN_EVENT& )>;

    /**
     * Set the process-wide listener told of every event once it is written, by any journal.
     * It runs on a writer thread, so it must be thread safe and quick.  Pass nullptr to remove
     * it.  A Flush() returns only after the listener has seen the flushed events.
     */
    static void SetWrittenListener( WRITTEN_LISTENER aListener );

private:
    enum class KIND
    {
        COMMIT,
        UNDO,
        REDO,
        SNAPSHOT
    };

    struct RECORD
    {
        KIND                                             kind = KIND::COMMIT;
        SEQ                                              seq = 0;
        SEQ                                              ref = 0;
        double                                           ts = 0.0;
        std::string                                      label;
        std::vector<EDIT_JOURNAL_CHANGE>                 changes;
        std::vector<std::pair<std::string, std::string>> files;
    };

    SEQ  enqueue( std::unique_ptr<RECORD> aRecord );
    void writerLoop();
    void notifyWritten( const RECORD& aRecord );
    bool write( const RECORD& aRecord );
    struct ENCODED_FILE
    {
        std::string data;
        const char* encoding = nullptr;
        int64_t     base = 0;  ///< event holding the previous version, for deltas
        int         depth = 0; ///< deltas back to the last full copy
    };

    bool writeOnce( const RECORD& aRecord, const std::vector<ENCODED_FILE>& aFiles, int* aErrorCode,
                    int64_t* aEventId );
    void loadSnapshotCache();
    bool sameAsLastSnapshot( const RECORD& aRecord );
    bool initSchema();
    bool prepareStatements();
    void finalizeStatements();

    const char* editorName() const { return m_editor == EDITOR::PCB ? "pcb" : "sch"; }

private:
    EDITOR   m_editor;
    wxString m_path;
    sqlite3* m_db = nullptr;

    sqlite3_stmt* m_insertEvent = nullptr;
    sqlite3_stmt* m_insertChange = nullptr;
    sqlite3_stmt* m_insertSnapshot = nullptr;

    mutable std::mutex                  m_mutex;
    std::condition_variable             m_wake;
    std::condition_variable             m_drained;
    std::deque<std::unique_ptr<RECORD>> m_queue;
    bool                                m_stop = false;
    bool                                m_writing = false;
    bool                                m_backlogWarned = false;
    SEQ                                 m_firstSeq = 0; ///< first sequence number of this Open()
    int                                 m_busyTimeoutMs = 5000;
    size_t                              m_failures = 0;
    bool                                m_failureReported = false;
    std::string                         m_lastError;
    std::unordered_map<SEQ, int64_t>    m_seqToId;
    std::thread                         m_writer;

    /// Newest snapshot of each file, decoded; the base of the next delta.  Writer thread only
    /// (and Open(), before it starts).
    struct SNAPSHOT_STATE
    {
        int64_t     eventId = 0;
        std::string content;
        int         depth = 0;
    };

    std::map<std::string, SNAPSHOT_STATE> m_snapshots;

    static std::atomic<SEQ> s_nextSeq;
};
