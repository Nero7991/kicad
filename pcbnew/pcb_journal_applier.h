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

#include <memory>
#include <string>
#include <vector>

#include <journal_replayer.h>

class BOARD;
class BOARD_ITEM;


/**
 * Replays board journal events onto a private BOARD.  Items are parsed with the board file
 * parser and placed directly in the board, bypassing BOARD_COMMIT.
 */
class PCB_JOURNAL_APPLIER : public JOURNAL_APPLIER
{
public:
    PCB_JOURNAL_APPLIER();
    ~PCB_JOURNAL_APPLIER() override;

    bool          LoadState( const JOURNAL_FILES& aFiles ) override;
    JOURNAL_FILES SaveState() override;
    bool          Apply( const std::vector<JOURNAL_ITEM_STATE>& aStates ) override;

    BOARD* GetBoard() const { return m_board.get(); }

    /// File name of the board inside snapshots (e.g. "project.kicad_pcb").
    const std::string& GetBoardFileKey() const { return m_boardKey; }

    /// Fill every zone that has no fill (journal states strip fills).  Slow on large boards.
    void RefillZones();

    /// Parse a complete board file.  @return nullptr on parse error.
    static std::unique_ptr<BOARD> ParseBoard( const std::string& aContent );

    /**
     * Parse board-level item S-expressions as produced by PCB_EDIT_JOURNAL::FormatItem.
     * The items keep their KIIDs and are owned by the returned scratch board.
     */
    static std::unique_ptr<BOARD> ParseItems( const std::vector<const std::string*>& aStates );

private:
    void removeItem( BOARD_ITEM* aItem );
    void adoptItem( BOARD_ITEM* aItem );

private:
    std::unique_ptr<BOARD> m_board;
    std::string            m_boardKey;
};
