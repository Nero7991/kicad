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

class PICKED_ITEMS_LIST;
class SCHEMATIC;
class SCH_COMMIT;
class SCH_EDIT_FRAME;
class SCH_ITEM;
class SCH_SCREEN;


/**
 * Schematic editor side of the edit journal.  Only SCH_EDIT_FRAME is journaled; the symbol
 * editor is out of scope.  Changes are keyed by item KIID plus the screen (sheet file) that
 * holds the item, since a screen shared by several sheet instances holds each item once.
 */
namespace SCH_EDIT_JOURNAL
{
/**
 * In SCH_COMMIT::pushSchEdit, right after the undo command was stored and before connectivity
 * cleanup runs.
 * @param aStoredUndo false when the commit produced no undo command.
 */
void OnCommitPushed( SCH_EDIT_FRAME* aFrame, const wxString& aLabel, bool aStoredUndo );

/**
 * An undo command is about to be reverted (aIsRedo false) or reapplied (aIsRedo true).
 * Follow with OnEditFinished() once the schematic was changed.
 */
void OnUndoRedo( SCH_EDIT_FRAME* aFrame, PICKED_ITEMS_LIST* aCommand, bool aIsRedo );

/**
 * Connectivity cleanup (wire merging, junctions) changed the schematic outside the undo
 * command, after a commit or an undo/redo.  Journaled as its own event.
 */
void OnConnectivityCleanup( SCH_EDIT_FRAME* aFrame, const SCH_COMMIT& aCleanup );

/**
 * A commit or undo/redo is complete.  Logs a snapshot if replay cannot follow it from item
 * changes alone (sheets created, deleted or relinked; an undo the journal cannot resolve).
 */
void OnEditFinished( SCH_EDIT_FRAME* aFrame );

/// The schematic was changed outside the commit system (sheet file rename, hierarchy pane,
/// page settings, schematic setup): snapshot.
void OnDesignChanged( SCH_EDIT_FRAME* aFrame, const wxString& aLabel );

void OnSchematicLoaded( SCH_EDIT_FRAME* aFrame );

void OnSchematicSaved( SCH_EDIT_FRAME* aFrame );

void OnFrameClosed( SCH_EDIT_FRAME* aFrame );

/// The editor is about to load another project: close its replay windows first (a replay
/// holds a private project in the settings manager, which loading a project may unload).
void OnProjectChanging( SCH_EDIT_FRAME* aFrame );

EDIT_JOURNAL* GetJournal();

/**
 * Format one schematic item with the schematic file formatter.
 * @param aScreen the screen holding the item (for symbol library lookups).
 * @return an empty string for items the journal does not record.
 */
std::string FormatItem( SCH_ITEM* aItem, SCH_SCREEN* aScreen, SCHEMATIC& aSchematic, bool aOwnLibSymbol = false );

/// @param aOwnLibSymbol write a symbol's library definition from its own copy rather than the
///                      screen's (for pre-edit images: the screen may already hold a new one).

std::vector<EDIT_JOURNAL_CHANGE> BuildChanges( const PICKED_ITEMS_LIST& aList, SCHEMATIC& aSchematic );

/// @return aScreen's file name relative to the project directory, '/' separated.
std::string ScreenKey( const SCH_SCREEN* aScreen, const SCHEMATIC& aSchematic );

/// Format every screen of the hierarchy once, keyed like ScreenKey.
std::vector<std::pair<std::string, std::string>> FormatScreens( SCHEMATIC& aSchematic );

/// FormatScreens() plus the project file read from disk.
std::vector<std::pair<std::string, std::string>> SnapshotFiles( SCHEMATIC& aSchematic );
} // namespace SCH_EDIT_JOURNAL
