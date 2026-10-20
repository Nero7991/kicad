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

#include <wx/string.h>

#include <journal_replayer.h>

class PROJECT;
class SCHEMATIC;
class SCH_SCREEN;


/**
 * Replays schematic journal events onto a private SCHEMATIC.
 *
 * Snapshots and keyframes are written to a private temporary project directory and loaded with
 * the normal schematic loader, so hierarchies resolve exactly as they do on disk.  Item states
 * are parsed with the clipboard loader (SCH_IO_KICAD_SEXPR::LoadContent) and placed directly on
 * the screen named by the change, bypassing SCH_COMMIT.
 */
class SCH_JOURNAL_APPLIER : public JOURNAL_APPLIER
{
public:
    SCH_JOURNAL_APPLIER();
    ~SCH_JOURNAL_APPLIER() override;

    bool          LoadState( const JOURNAL_FILES& aFiles ) override;
    JOURNAL_FILES SaveState() override;
    bool          Apply( const std::vector<JOURNAL_ITEM_STATE>& aStates ) override;

    SCHEMATIC* GetSchematic() const { return m_schematic.get(); }

    /// @return the screen stored under aKey (file path relative to the project), or nullptr.
    SCH_SCREEN* FindScreen( const std::string& aKey ) const;

    /// Directory holding the replayed project files.
    const wxString& GetWorkDir() const { return m_workDir; }

private:
    bool writeFiles( const JOURNAL_FILES& aFiles, wxString* aRootFile );

private:
    wxString                   m_workDir;
    PROJECT*                   m_project = nullptr;
    std::unique_ptr<SCHEMATIC> m_schematic;
    std::string                m_projectFileKey;
    std::string                m_projectFileContent;
};
