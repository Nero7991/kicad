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

#include <string>
#include <vector>

#include <edit_journal.h>

class BOARD;
class BOARD_ITEM;
class PCB_BASE_FRAME;
class PICKED_ITEMS_LIST;


/**
 * Board editor side of the edit journal: the hooks called from the commit, undo/redo and file
 * code, plus the item serialization shared with replay.  Only the board editor
 * (FRAME_PCB_EDITOR) is journaled; every hook is a no-op for other frames or when the journal
 * is disabled.
 */
namespace PCB_EDIT_JOURNAL
{
/// End of BOARD_COMMIT::Push, after the undo entry has been stored.
void OnCommitPushed( PCB_BASE_FRAME* aFrame, const PICKED_ITEMS_LIST& aUndoList, const wxString& aLabel,
                     int aCommitFlags );

/**
 * An undo command was reverted (aIsRedo false) or reapplied (aIsRedo true).  Call after the
 * board was changed: if the command cannot be resolved in the journal, a snapshot is logged.
 */
void OnUndoRedo( PCB_BASE_FRAME* aFrame, PICKED_ITEMS_LIST* aCommand, bool aIsRedo );

/// The board was changed outside the commit system (dialogs, plugins, net renames): snapshot.
void OnDesignChanged( PCB_BASE_FRAME* aFrame, const wxString& aLabel );

/// A board was opened: open the project's journal and snapshot the files.
void OnBoardLoaded( PCB_BASE_FRAME* aFrame );

/// The board was saved to aFileName: snapshot the files.
void OnBoardSaved( PCB_BASE_FRAME* aFrame, const wxString& aFileName );

/// The board editor is closing.
void OnFrameClosed( PCB_BASE_FRAME* aFrame );

/// The board editor is about to open another board: close its replay windows.
void OnProjectChanging( PCB_BASE_FRAME* aFrame );

/// @return the open journal, or nullptr.
EDIT_JOURNAL* GetJournal();

/**
 * Format one top-level board item with the board file formatter.  Zone fills are stripped.
 * @return an empty string for items the journal does not record.
 */
std::string FormatItem( const BOARD_ITEM* aItem );

/// Convert the pickers of an undo command into journal changes, one per top-level item.
std::vector<EDIT_JOURNAL_CHANGE> BuildChanges( const PICKED_ITEMS_LIST& aList );

/// Format the whole board as a .kicad_pcb file.
std::string FormatBoard( BOARD* aBoard );

/**
 * Snapshot content keyed by path relative to the project: the in-memory board formatted as
 * aBoardFile, plus the project file read from disk.
 */
std::vector<std::pair<std::string, std::string>> SnapshotFiles( BOARD* aBoard, const wxString& aBoardFile );
} // namespace PCB_EDIT_JOURNAL
