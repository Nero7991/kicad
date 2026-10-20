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

#include <journal_replay_frame.h>
#include <layer_ids.h>
#include <lset.h>
#include <pcb_journal_applier.h>

class ACTION_MENU;
class PCB_DRAW_PANEL_GAL;
class PCB_EDIT_FRAME;


/// File > Replay Edit History... in the board editor.
class PCB_REPLAY_FRAME : public JOURNAL_REPLAY_FRAME
{
public:
    explicit PCB_REPLAY_FRAME( PCB_EDIT_FRAME* aEditor );

    /// Add the menu entry to aFileMenu and bind it on aEditor (safe to call on menu rebuilds).
    static void AddMenuItem( ACTION_MENU* aFileMenu, PCB_EDIT_FRAME* aEditor );

    /// Open the replay window for aEditor's project, or explain why it cannot.
    static void Show( PCB_EDIT_FRAME* aEditor );

protected:
    JOURNAL_APPLIER* applier() override { return &m_applier; }
    void             clearCanvas() override;
    void             displayState( const std::vector<KIID>& aHighlight, bool aZoomToFit ) override;
    void             clearHighlight() override;

    std::unique_ptr<JOURNAL_FRAME_SOURCE> createOffscreenSource( int aWidth, int aHeight ) override;

private:
    PCB_JOURNAL_APPLIER      m_applier;
    PCB_DRAW_PANEL_GAL*      m_pcbCanvas = nullptr;
    std::vector<BOARD_ITEM*> m_brightened;
    LSET                     m_visibleLayers;
    GAL_SET                  m_visibleElements;
};
