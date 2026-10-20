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

#include <sch_journal_applier.h>

#include <atomic>
#include <map>
#include <set>

#include <wx/dir.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/log.h>
#include <wx/utils.h>

#include <eeschema_helpers.h>
#include <lib_symbol.h>
#include <pgm_base.h>
#include <project.h>
#include <richio.h>
#include <sch_edit_journal.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr.h>
#include <sch_screen.h>
#include <sch_sheet.h>
#include <sch_sheet_path.h>
#include <sch_symbol.h>
#include <schematic.h>
#include <settings/settings_manager.h>
#include <wildcards_and_files_ext.h>


namespace
{
bool endsWith( const std::string& aText, const std::string& aSuffix )
{
    return aText.size() >= aSuffix.size()
           && aText.compare( aText.size() - aSuffix.size(), aSuffix.size(), aSuffix ) == 0;
}
} // namespace


SCH_JOURNAL_APPLIER::SCH_JOURNAL_APPLIER()
{
    static std::atomic<int> counter{ 0 };

    wxFileName dir( wxFileName::GetTempDir(), wxEmptyString );
    dir.AppendDir( wxString::Format( wxS( "kicad_replay_%lu_%d" ), wxGetProcessId(), counter++ ) );
    m_workDir = dir.GetPath();
    wxFileName::Mkdir( m_workDir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );
}


SCH_JOURNAL_APPLIER::~SCH_JOURNAL_APPLIER()
{
    m_schematic.reset();

    if( m_project )
        Pgm().GetSettingsManager().UnloadProject( m_project, false );

    wxFileName::Rmdir( m_workDir, wxPATH_RMDIR_RECURSIVE );
}


bool SCH_JOURNAL_APPLIER::writeFiles( const JOURNAL_FILES& aFiles, wxString* aRootFile )
{
    wxString    firstSheet;
    std::string projectStem;

    for( const auto& [key, content] : aFiles )
    {
        wxFileName fn( m_workDir + wxFileName::GetPathSeparator() + wxString::FromUTF8( key ), wxPATH_NATIVE );
        fn.Normalize( wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE );

        // Snapshot keys are relative to the project; keep everything inside the work dir.
        if( !fn.GetFullPath().StartsWith( m_workDir ) )
            continue;

        wxFileName::Mkdir( fn.GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

        wxFFile file( fn.GetFullPath(), wxS( "wb" ) );

        if( !file.IsOpened() || !file.Write( content.data(), content.size() ) )
            return false;

        bool topLevel = key.find( '/' ) == std::string::npos;

        // Only the project file at the root counts; sub-sheet folders may hold their own.
        if( topLevel && endsWith( key, "." + FILEEXT::ProjectFileExtension ) )
        {
            m_projectFileKey = key;
            m_projectFileContent = content;
            projectStem = key.substr( 0, key.size() - FILEEXT::ProjectFileExtension.size() - 1 );
        }
        else if( firstSheet.IsEmpty() && endsWith( key, "." + FILEEXT::KiCadSchematicFileExtension ) )
        {
            firstSheet = fn.GetFullPath();
        }
    }

    // The loader needs a project file; an empty one gives default settings.
    if( m_projectFileKey.empty() )
    {
        wxFileName root( firstSheet );
        m_projectFileKey = root.GetName().ToStdString( wxConvUTF8 ) + "." + FILEEXT::ProjectFileExtension;
        m_projectFileContent = "{}\n";
        projectStem = root.GetName().ToStdString( wxConvUTF8 );

        wxFFile file( m_workDir + wxFileName::GetPathSeparator() + wxString::FromUTF8( m_projectFileKey ),
                      wxS( "wb" ) );
        file.Write( m_projectFileContent.data(), m_projectFileContent.size() );
    }

    wxFileName root( m_workDir, wxString::FromUTF8( projectStem ), FILEEXT::KiCadSchematicFileExtension );

    *aRootFile = root.FileExists() ? root.GetFullPath() : firstSheet;
    return !aRootFile->IsEmpty();
}


bool SCH_JOURNAL_APPLIER::LoadState( const JOURNAL_FILES& aFiles )
{
    wxString rootFile;

    if( aFiles.empty() || !writeFiles( aFiles, &rootFile ) )
        return false;

    m_schematic.reset();

    SCHEMATIC* schematic =
            EESCHEMA_HELPERS::LoadSchematic( rootFile, SCH_IO_MGR::SCH_KICAD, false, false, m_project, false );

    if( !schematic )
    {
        wxLogTrace( traceEditJournal, wxS( "Replay: cannot load schematic %s" ), rootFile );
        return false;
    }

    m_schematic.reset( schematic );
    m_project = &schematic->Project();
    return true;
}


JOURNAL_FILES SCH_JOURNAL_APPLIER::SaveState()
{
    if( !m_schematic )
        return {};

    JOURNAL_FILES files = SCH_EDIT_JOURNAL::FormatScreens( *m_schematic );

    if( !m_projectFileKey.empty() )
        files.emplace_back( m_projectFileKey, m_projectFileContent );

    return files;
}


SCH_SCREEN* SCH_JOURNAL_APPLIER::FindScreen( const std::string& aKey ) const
{
    if( !m_schematic )
        return nullptr;

    SCH_SCREENS screens( m_schematic->Root() );

    for( SCH_SCREEN* screen = screens.GetFirst(); screen; screen = screens.GetNext() )
    {
        if( SCH_EDIT_JOURNAL::ScreenKey( screen, *m_schematic ) == aKey )
            return screen;
    }

    return nullptr;
}


bool SCH_JOURNAL_APPLIER::Apply( const std::vector<JOURNAL_ITEM_STATE>& aStates )
{
    if( !m_schematic )
        return aStates.empty();

    bool                               ok = true;
    bool                               sheetsChanged = false;
    std::map<KIID, SCH_SCREEN*>        keptSheetScreens;
    std::map<std::string, SCH_SCREEN*> screenCache;

    auto screenFor = [&]( const std::string& aKey ) -> SCH_SCREEN*
    {
        auto it = screenCache.find( aKey );

        if( it != screenCache.end() )
            return it->second;

        return screenCache[aKey] = FindScreen( aKey );
    };

    for( const JOURNAL_ITEM_STATE& state : aStates )
    {
        SCH_SCREEN* screen = screenFor( state.sheet );

        if( !screen )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: no screen '%s' for %s" ), state.sheet, state.kiid );
            ok = false;
            continue;
        }

        KIID      id( wxString::FromUTF8( state.kiid ) );
        SCH_ITEM* existing = nullptr;

        for( SCH_ITEM* item : screen->Items() )
        {
            if( item->m_Uuid == id )
            {
                existing = item;
                break;
            }
        }

        if( existing )
        {
            if( existing->Type() == SCH_SHEET_T )
            {
                // A replaced sheet keeps its sub-screen; the sheet item only names the file.
                SCH_SCREEN* sub = static_cast<SCH_SHEET*>( existing )->GetScreen();

                if( sub )
                {
                    sub->IncRefCount();
                    keptSheetScreens[id] = sub;
                }

                sheetsChanged = true;
            }

            screen->Remove( existing );
            delete existing;
        }

        if( !state.state || state.state->empty() )
            continue;

        SCH_SHEET   scratchSheet;
        SCH_SCREEN* scratchScreen = new SCH_SCREEN( m_schematic.get() );
        scratchSheet.SetScreen( scratchScreen );

        try
        {
            STRING_LINE_READER reader( *state.state, wxS( "journal" ) );
            SCH_IO_KICAD_SEXPR io;
            io.LoadContent( reader, &scratchSheet );
        }
        catch( const IO_ERROR& e )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: cannot parse %s: %s" ), state.kiid, e.What() );
            ok = false;
            continue;
        }

        std::vector<SCH_ITEM*> parsed;

        for( SCH_ITEM* item : scratchScreen->Items() )
            parsed.push_back( item );

        for( SCH_ITEM* item : parsed )
        {
            if( item->Type() == SCH_SYMBOL_T )
            {
                SCH_SYMBOL* symbol = static_cast<SCH_SYMBOL*>( item );
                const auto& libSymbols = scratchScreen->GetLibSymbols();
                auto        lib = libSymbols.find( symbol->GetSchSymbolLibraryName() );

                if( lib != libSymbols.end() )
                    symbol->SetLibSymbol( new LIB_SYMBOL( *lib->second ) );
            }
        }

        // Keep the items; the scratch sheet frees the screen and its library symbols.
        scratchScreen->Clear( false );

        for( SCH_ITEM* item : parsed )
        {
            if( item->Type() == SCH_SHEET_T )
            {
                SCH_SHEET* sheet = static_cast<SCH_SHEET*>( item );
                auto       kept = keptSheetScreens.find( item->m_Uuid );

                if( kept != keptSheetScreens.end() )
                {
                    sheet->SetScreen( kept->second );
                    kept->second->DecRefCount();
                    keptSheetScreens.erase( kept );
                }
                else
                {
                    wxFileName fn( sheet->GetFileName() );

                    if( fn.IsRelative() )
                        fn.MakeAbsolute( m_workDir );

                    SCH_SCREEN* sub = nullptr;
                    SCH_SCREENS all( m_schematic->Root() );

                    for( SCH_SCREEN* s = all.GetFirst(); s; s = all.GetNext() )
                    {
                        if( wxFileName( s->GetFileName() ) == fn )
                            sub = s;
                    }

                    if( !sub )
                    {
                        sub = new SCH_SCREEN( m_schematic.get() );
                        sub->SetFileName( fn.GetFullPath() );
                    }

                    sheet->SetScreen( sub );
                }

                sheetsChanged = true;
            }

            screen->Append( item );
        }
    }

    // Sheets deleted for good release the extra reference taken above.
    for( auto& [id, sub] : keptSheetScreens )
    {
        sub->DecRefCount();

        if( sub->GetRefCount() == 0 )
            delete sub;
    }

    if( sheetsChanged )
        m_schematic->RefreshHierarchy();

    return ok;
}
