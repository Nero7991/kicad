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

#include <map>
#include <set>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <wx/string.h>

#include <edit_journal.h>
#include <journal_snapshot_codec.h>
#include <kiid.h>

class JOURNAL_REPLAYER;
struct sqlite3;


/// Project files by path relative to the project, as stored in snapshots.
using JOURNAL_FILES = std::vector<std::pair<std::string, std::string>>;


struct JOURNAL_EVENT
{
    int64_t     id = 0;
    double      ts = 0.0;
    std::string kind; ///< "commit" | "undo" | "redo" | "snapshot"
    std::string label;
    int64_t     ref = 0; ///< for undo/redo: the commit event id
};


/// The state one item must take: absent means the item must not exist.
struct JOURNAL_ITEM_STATE
{
    std::string                sheet;
    std::string                kiid;
    std::optional<std::string> state;
};


/// The member KIIDs listed in a group's (or generator's) formatted state, "(members ...)".
std::vector<KIID> JournalGroupMembers( const std::string& aState );

/**
 * Where replay output for a file keyed aKey (relative to the project) goes inside aOutputDir.
 * @return false if the key would land outside aOutputDir (absolute paths, "..").
 */
bool JournalOutputPath( const wxString& aOutputDir, const std::string& aKey, wxString* aPath );

/// True if the two paths name the same file or folder once normalized.
bool JournalSamePath( const wxString& aPathA, const wxString& aPathB );

/// Write aContent to aPath through a temporary file, so a failed write never truncates it.
bool JournalWriteFile( const wxString& aPath, const std::string& aContent );


/**
 * Editor-specific model that the replayer drives.  Implementations own a private copy of the
 * design and edit it directly, never through COMMIT, so replay is never journaled.
 */
class JOURNAL_APPLIER
{
public:
    virtual ~JOURNAL_APPLIER() = default;

    /// Replace the whole model with the content of a snapshot or keyframe.
    virtual bool LoadState( const JOURNAL_FILES& aFiles ) = 0;

    /// Serialize the whole model (used for in-memory keyframes).
    virtual JOURNAL_FILES SaveState() = 0;

    /// Put each item into the given state: replace, add or remove it by KIID.
    virtual bool Apply( const std::vector<JOURNAL_ITEM_STATE>& aStates ) = 0;

    /// Drop anything remembered from the journal; called when the journal or applier changes.
    virtual void ForgetHistory() {}

protected:
    friend class JOURNAL_REPLAYER;

    /// During Apply() from a replayer: that replayer and the index of the event being applied,
    /// for looking up what an event's own record lacks.  Null otherwise.
    JOURNAL_REPLAYER* m_history = nullptr;
    int               m_historyIndex = -1;
};


/**
 * Reads an edit journal and rebuilds the design at any of its events for one editor.
 *
 * Position i means "the design as it was right after event i".  Undo and redo events are
 * resolved to the commit they reference, so they need no stored state of their own.  Seeking
 * restores the nearest snapshot or keyframe at or before the target and applies forward.
 */
class JOURNAL_REPLAYER
{
public:
    static constexpr int KEYFRAME_INTERVAL = 250;

    explicit JOURNAL_REPLAYER( EDIT_JOURNAL::EDITOR aEditor );
    ~JOURNAL_REPLAYER();

    bool Open( const wxString& aPath, wxString* aError = nullptr );
    void Close();

    /// The applier is not owned.  Setting one resets the position.
    void SetApplier( JOURNAL_APPLIER* aApplier );

    const std::vector<JOURNAL_EVENT>& GetEvents() const { return m_events; }

    /// @return -1 before the first event has been applied.
    int GetPosition() const { return m_position; }

    /// Rebuild the design as it was right after event aIndex.
    bool SeekTo( int aIndex );

    /// The item states event aIndex produces, with undo/redo resolved.
    std::vector<JOURNAL_ITEM_STATE> StatesForEvent( int aIndex );

    /// One row of the changes table, as recorded.
    struct CHANGE
    {
        std::string                sheet;
        std::string                kiid;
        std::string                change; ///< "add" | "modify" | "delete"
        std::optional<std::string> before;
        std::optional<std::string> after;
    };

    /**
     * The changes recorded for event aIndex.  For an undo or redo these are the changes of the
     * commit it refers to (an undo reverts them).  Empty for snapshots.
     */
    std::vector<CHANGE> RecordedChanges( int aIndex );

    /// True if a database read failed since the journal was opened.
    bool HadReadError() const { return m_readError; }

    /// @return the snapshot files stored with event aIndex (empty if not a snapshot).
    JOURNAL_FILES SnapshotFiles( int aIndex );

    /// @return the event index for a database id, or -1.
    int IndexOfEventId( int64_t aId ) const;

    /// One line per event for listings: id, local time, kind, label and the referenced commit.
    static wxString DescribeEvent( const JOURNAL_EVENT& aEvent );

    void ClearKeyframes()
    {
        m_keyframes.clear();
        m_keyframeBytes = 0;
    }

    size_t KeyframeCount() const { return m_keyframes.size(); }

    /// Upper bound for the design copies kept as keyframes (default 256 MB).
    void SetKeyframeBudget( size_t aBytes ) { m_keyframeBudget = aBytes; }

private:
    std::vector<CHANGE> loadChanges( int64_t aEventId );
    bool                applyEvent( int aIndex );
    bool                isAnchor( int aIndex );
    void                storeKeyframe( int aIndex, JOURNAL_FILES aState );

private:
    EDIT_JOURNAL::EDITOR             m_editor;
    sqlite3*                         m_db = nullptr;
    JOURNAL_APPLIER*                 m_applier = nullptr;
    std::vector<JOURNAL_EVENT>       m_events;
    std::unordered_map<int64_t, int> m_indexById;
    std::map<int, JOURNAL_FILES>     m_keyframes;
    size_t                           m_keyframeBytes = 0;
    size_t                           m_keyframeBudget = 256 * 1024 * 1024;
    std::set<int>                    m_emptySnapshots;
    bool                             m_readError = false;
    bool                             m_hasEncoding = false;
    JOURNAL_SNAPSHOT_CODEC::MEMO     m_snapshotMemo; ///< last decoded snapshot of each file
    int                              m_position = -1;
    int                              m_lastAnchor = -1;
};
