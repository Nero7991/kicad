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
#include <memory>
#include <string>

#include <wx/string.h>

#include <journal_replayer.h>

class LIB_SYMBOL;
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

    /// Free the replayed schematic and unload its private project now.
    void Release() { releaseState(); }

    void ForgetHistory() override { m_snapshotDefinitions.clear(); }

private:
    bool writeFiles( const JOURNAL_FILES& aFiles, const wxString& aProjectDir, std::string* aProjectKey,
                     std::string* aProjectContent, wxString* aRootFile );

    /// Free the current schematic, its project and its folder.
    void releaseState();

    /// The screen a new sheet item in aParent refers to: an existing one, one set aside when
    /// its sheet was deleted, or a new empty screen.
    SCH_SCREEN* screenForSheetFile( const wxString& aFileName, SCH_SCREEN* aParent );

    /// Library symbols by sheet key, then name.
    using SHEET_DEFINITIONS = std::map<std::string, std::map<wxString, std::unique_ptr<LIB_SYMBOL>>>;

    /**
     * The library symbol aName for a symbol on aScreen whose record lacks it.  Journals written
     * before 2026-12-22 recorded symbols on sub-sheets without their definition.  Taken from the
     * screen, else from the next snapshot that has it.  @return nullptr if there is none.
     */
    const LIB_SYMBOL* findDefinition( const wxString& aName, const std::string& aSheet, SCH_SCREEN* aScreen );

    const SHEET_DEFINITIONS& snapshotDefinitions( int aIndex );

private:
    wxString                   m_workDir;       ///< private temp dir, removed on destruction
    wxString                   m_generationDir; ///< folder of the currently loaded state
    int                        m_generation = 0;
    PROJECT*                   m_project = nullptr;
    std::unique_ptr<SCHEMATIC> m_schematic;
    std::string                m_projectFileKey;
    std::string                m_projectFileContent;

    /// Sub-screens of deleted sheets, by absolute file name.
    std::map<wxString, SCH_SCREEN*> m_detachedScreens;

    /// Definitions already read from snapshots, by event index.
    std::map<int, SHEET_DEFINITIONS> m_snapshotDefinitions;
};
