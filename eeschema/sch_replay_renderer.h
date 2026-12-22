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

#include <journal_video.h>

class COLOR_SETTINGS;
class SCHEMATIC;
class SCH_JOURNAL_APPLIER;
class SCH_SCREEN;


/**
 * Draws one sheet of a replayed schematic offscreen with the Cairo GAL (no window, so it runs
 * in kicad-cli).
 */
class SCH_REPLAY_RENDERER : public JOURNAL_FRAME_SOURCE
{
public:
    /// @param aSheetKey screen file relative to the project, or "/" for the root sheet.
    SCH_REPLAY_RENDERER( SCH_JOURNAL_APPLIER& aApplier, const std::string& aSheetKey, int aWidth, int aHeight );

    BOX2I   Extents() override;
    wxImage Render( const BOX2I& aFraming, const std::vector<KIID>& aHighlight ) override;

    void     SetSheet( const std::string& aKey ) override { m_sheetKey = aKey; }
    wxString SheetName() override;

    static BOX2I ScreenExtents( SCH_SCREEN* aScreen );

    static wxImage RenderScreen( SCHEMATIC& aSchematic, SCH_SCREEN* aScreen, const BOX2I& aFraming, int aWidth,
                                 int aHeight, COLOR_SETTINGS* aColors, const std::vector<KIID>& aHighlight );

private:
    SCH_SCREEN* screen() const;

private:
    SCH_JOURNAL_APPLIER& m_applier;
    std::string          m_sheetKey;
    int                  m_width;
    int                  m_height;
};
