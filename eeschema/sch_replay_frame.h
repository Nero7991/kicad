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

#include <journal_replay_frame.h>
#include <sch_journal_applier.h>

class ACTION_MENU;
class SCH_DRAW_PANEL;
class SCH_EDIT_FRAME;
class SCH_ITEM;


/**
 * File > Replay Edit History... in the schematic editor.  Shows the sheet each event changed,
 * so the view follows the edits through the hierarchy.
 */
class SCH_REPLAY_FRAME : public JOURNAL_REPLAY_FRAME
{
public:
    explicit SCH_REPLAY_FRAME( SCH_EDIT_FRAME* aEditor );

    static void AddMenuItem( ACTION_MENU* aFileMenu, SCH_EDIT_FRAME* aEditor );
    static void Show( SCH_EDIT_FRAME* aEditor );

protected:
    JOURNAL_APPLIER* applier() override { return &m_applier; }
    void             clearCanvas() override;
    void             displayState( const std::vector<KIID>& aHighlight, bool aZoomToFit ) override;
    void             clearHighlight() override;

    std::unique_ptr<JOURNAL_FRAME_SOURCE> createOffscreenSource( int aWidth, int aHeight ) override;
    void                                  releaseModel() override { m_applier.Release(); }

private:
    SCH_JOURNAL_APPLIER    m_applier;
    SCH_DRAW_PANEL*        m_schCanvas = nullptr;
    std::string            m_sheetKey; ///< screen currently shown; empty for the root
    std::vector<SCH_ITEM*> m_brightened;
};
