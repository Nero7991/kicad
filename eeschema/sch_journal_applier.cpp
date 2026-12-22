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

#include <cstdlib>
#include <map>
#include <set>

#include <wx/dir.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/log.h>
#include <wx/utils.h>

#include <eeschema_helpers.h>
#include <ki_exception.h>
#include <lib_symbol.h>
#include <pgm_base.h>
#include <project.h>
#include <richio.h>
#include <sch_edit_journal.h>
#include <sch_group.h>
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


/// The "(lib_symbols ...)" block of a schematic file, or an empty string.
std::string libSymbolsBlock( const std::string& aContent )
{
    size_t start = aContent.find( "(lib_symbols" );

    if( start == std::string::npos )
        return {};

    int  depth = 0;
    bool quoted = false;

    for( size_t ii = start; ii < aContent.size(); ++ii )
    {
        char c = aContent[ii];

        if( quoted )
        {
            if( c == '\\' )
                ++ii;
            else if( c == '"' )
                quoted = false;
        }
        else if( c == '"' )
        {
            quoted = true;
        }
        else if( c == '(' )
        {
            ++depth;
        }
        else if( c == ')' && --depth == 0 )
        {
            return aContent.substr( start, ii + 1 - start );
        }
    }

    return {};
}


/// Sheets outside the project folder are keyed "../x.kicad_sch"; the replayed project sits this
/// many folders deep in its generation folder so such sheets still land inside the work dir.
constexpr int PROJECT_DEPTH = 4;


/// @return true if aPath is aDir or lies below it.
bool isInside( const wxString& aPath, const wxString& aDir )
{
    wxString dir = aDir;

    if( !dir.EndsWith( wxFileName::GetPathSeparator() ) )
        dir += wxFileName::GetPathSeparator();

    return aPath == aDir || aPath.StartsWith( dir );
}


/// A fresh private directory (mode 0700 where supported), or empty on failure.
wxString makePrivateTempDir()
{
#ifdef _WIN32
    for( int attempt = 0; attempt < 100; ++attempt )
    {
        wxFileName dir( wxFileName::GetTempDir(), wxEmptyString );
        dir.AppendDir( wxString::Format( wxS( "kicad_replay_%lu_%08x" ), wxGetProcessId(),
                                         (unsigned) std::rand() ^ (unsigned) wxGetUTCTimeMillis().GetLo() ) );

        if( !wxFileName::DirExists( dir.GetPath() ) && wxFileName::Mkdir( dir.GetPath() ) )
            return dir.GetPath();
    }

    return wxEmptyString;
#else
    wxFileName  base( wxFileName::GetTempDir(), wxS( "kicad_replay_XXXXXX" ) );
    std::string tmpl = base.GetFullPath().ToStdString( wxConvUTF8 );

    if( !mkdtemp( tmpl.data() ) )
        return wxEmptyString;

    return wxString::FromUTF8( tmpl );
#endif
}
} // namespace


SCH_JOURNAL_APPLIER::SCH_JOURNAL_APPLIER() :
        m_workDir( makePrivateTempDir() )
{
}


SCH_JOURNAL_APPLIER::~SCH_JOURNAL_APPLIER()
{
    releaseState();

    if( !m_workDir.IsEmpty() )
        wxFileName::Rmdir( m_workDir, wxPATH_RMDIR_RECURSIVE );
}


void SCH_JOURNAL_APPLIER::releaseState()
{
    for( auto& [file, screen] : m_detachedScreens )
        delete screen;

    m_detachedScreens.clear();
    m_schematic.reset();

    SETTINGS_MANAGER& mgr = Pgm().GetSettingsManager();

    // Only unload our own project, and only if it is still loaded.
    if( m_project && mgr.GetProject( m_project->GetProjectFullName() ) == m_project && m_project != &mgr.Prj() )
        mgr.UnloadProject( m_project, false );

    m_project = nullptr;

    if( !m_generationDir.IsEmpty() )
        wxFileName::Rmdir( m_generationDir, wxPATH_RMDIR_RECURSIVE );

    m_generationDir.clear();
}


bool SCH_JOURNAL_APPLIER::writeFiles( const JOURNAL_FILES& aFiles, const wxString& aProjectDir,
                                      std::string* aProjectKey, std::string* aProjectContent, wxString* aRootFile )
{
    wxString    firstSheet;
    std::string projectStem;

    for( const auto& [key, content] : aFiles )
    {
        wxString   name = wxString::FromUTF8( key );
        wxFileName fn( name, wxPATH_UNIX );

        // A sheet stored by absolute path cannot be reproduced without touching that path.
        if( fn.IsAbsolute( wxPATH_UNIX ) || fn.IsAbsolute( wxPATH_NATIVE ) || name.Contains( wxS( ":" ) ) )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: skipping sheet outside the project: %s" ), name );
            continue;
        }

        fn = wxFileName( aProjectDir + wxFileName::GetPathSeparator() + name, wxPATH_NATIVE );
        fn.Normalize( wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE );

        if( !isInside( fn.GetFullPath(), m_workDir ) )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: skipping sheet outside the project: %s" ), name );
            continue;
        }

        wxFileName::Mkdir( fn.GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

        wxFFile file( fn.GetFullPath(), wxS( "wb" ) );

        if( !file.IsOpened() || !file.Write( content.data(), content.size() ) )
            return false;

        bool topLevel = key.find( '/' ) == std::string::npos;

        // Only the project file at the root counts; sub-sheet folders may hold their own.
        if( topLevel && endsWith( key, "." + FILEEXT::ProjectFileExtension ) )
        {
            *aProjectKey = key;
            *aProjectContent = content;
            projectStem = key.substr( 0, key.size() - FILEEXT::ProjectFileExtension.size() - 1 );
        }
        else if( firstSheet.IsEmpty() && topLevel && endsWith( key, "." + FILEEXT::KiCadSchematicFileExtension ) )
        {
            firstSheet = fn.GetFullPath();
        }
    }

    // The loader needs a project file; an empty one gives default settings.
    if( aProjectKey->empty() )
    {
        if( firstSheet.IsEmpty() )
            return false;

        wxFileName root( firstSheet );
        *aProjectKey = root.GetName().ToStdString( wxConvUTF8 ) + "." + FILEEXT::ProjectFileExtension;
        *aProjectContent = "{}\n";
        projectStem = root.GetName().ToStdString( wxConvUTF8 );

        wxFFile file( aProjectDir + wxFileName::GetPathSeparator() + wxString::FromUTF8( *aProjectKey ), wxS( "wb" ) );

        if( !file.IsOpened() || !file.Write( aProjectContent->data(), aProjectContent->size() ) )
            return false;
    }

    wxFileName root( aProjectDir, wxString::FromUTF8( projectStem ), FILEEXT::KiCadSchematicFileExtension );

    *aRootFile = root.FileExists() ? root.GetFullPath() : firstSheet;
    return !aRootFile->IsEmpty();
}


bool SCH_JOURNAL_APPLIER::LoadState( const JOURNAL_FILES& aFiles )
{
    if( aFiles.empty() || m_workDir.IsEmpty() )
        return false;

    // Each load gets its own folder and project, so a failed load leaves the current state
    // intact, stale sheet files never leak into a later state, and project settings (text
    // variables, net classes) are reread.
    wxFileName genDir( m_workDir, wxEmptyString );
    genDir.AppendDir( wxString::Format( wxS( "g%d" ), m_generation++ ) );

    for( int ii = 0; ii < PROJECT_DEPTH; ++ii )
        genDir.AppendDir( wxS( "p" ) );

    wxString projectDir = genDir.GetPath();
    wxString generationDir = projectDir.BeforeLast( wxFileName::GetPathSeparator() );

    for( int ii = 1; ii < PROJECT_DEPTH; ++ii )
        generationDir = generationDir.BeforeLast( wxFileName::GetPathSeparator() );

    auto discard = [&]()
    {
        wxFileName::Rmdir( generationDir, wxPATH_RMDIR_RECURSIVE );
        return false;
    };

    if( !wxFileName::Mkdir( projectDir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
        return false;

    std::string projectKey;
    std::string projectContent;
    wxString    rootFile;

    if( !writeFiles( aFiles, projectDir, &projectKey, &projectContent, &rootFile ) )
        return discard();

    SETTINGS_MANAGER& mgr = Pgm().GetSettingsManager();
    wxString          projectPath = projectDir + wxFileName::GetPathSeparator() + wxString::FromUTF8( projectKey );

    // LoadProject() reports minimal project files as failures but loads them anyway.
    mgr.LoadProject( projectPath, false );
    PROJECT* project = mgr.GetProject( projectPath );

    // Never let the loader fall back to the user's project: it would hand back (and later
    // free) the open schematic, and unloading it would close the user's project.
    if( !project || project == &mgr.Prj() || !isInside( project->GetProjectFullName(), m_workDir ) )
    {
        if( project && project != &mgr.Prj() )
            mgr.UnloadProject( project, false );

        return discard();
    }

    SCHEMATIC* schematic = nullptr;

    try
    {
        schematic = EESCHEMA_HELPERS::LoadSchematic( rootFile, SCH_IO_MGR::SCH_KICAD, false, false, project, false );
    }
    catch( const std::exception& e )
    {
        wxLogTrace( traceEditJournal, wxS( "Replay: cannot load schematic: %s" ), e.what() );
    }
    catch( const IO_ERROR& e )
    {
        wxLogTrace( traceEditJournal, wxS( "Replay: cannot load schematic: %s" ), e.What() );
    }

    // project is never the active one, so the loader cannot have handed back the open
    // schematic; check anyway that what came back belongs to the replay.
    if( !schematic || &schematic->Project() != project )
    {
        wxLogTrace( traceEditJournal, wxS( "Replay: cannot load schematic %s" ), rootFile );
        mgr.UnloadProject( project, false );
        return discard();
    }

    releaseState();

    m_schematic.reset( schematic );
    m_project = project;
    m_generationDir = generationDir;
    m_projectFileKey = projectKey;
    m_projectFileContent = projectContent;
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

    bool                                                   ok = true;
    bool                                                   sheetsChanged = false;
    std::map<KIID, SCH_SCREEN*>                            keptSheetScreens;
    std::map<std::string, SCH_SCREEN*>                     screenCache;
    std::map<KIID, EDA_GROUP*>                             groupOf;
    std::set<EDA_GROUP*>                                   deletedGroups;
    std::vector<std::pair<SCH_GROUP*, const std::string*>> newGroups;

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

        // Parse first: an item whose new state cannot be parsed stays as it is.
        SCH_SHEET              scratchSheet;
        SCH_SCREEN*            scratchScreen = new SCH_SCREEN( m_schematic.get() );
        std::vector<SCH_ITEM*> parsed;

        scratchSheet.SetScreen( scratchScreen );

        if( state.state && !state.state->empty() )
        {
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
            catch( const std::exception& e )
            {
                wxLogTrace( traceEditJournal, wxS( "Replay: cannot parse %s: %s" ), state.kiid, e.what() );
                ok = false;
                continue;
            }

            for( SCH_ITEM* item : scratchScreen->Items() )
                parsed.push_back( item );

            for( SCH_ITEM* item : parsed )
            {
                // Each state is parsed alone, so group links are rebuilt below from the
                // groups' member lists.
                if( EDA_GROUP* group = item->GetParentGroup() )
                    group->RemoveItem( item );

                if( SCH_GROUP* group = dynamic_cast<SCH_GROUP*>( item ) )
                    group->RemoveAll();

                if( item->Type() == SCH_SYMBOL_T )
                {
                    SCH_SYMBOL* symbol = static_cast<SCH_SYMBOL*>( item );
                    const auto& libSymbols = scratchScreen->GetLibSymbols();
                    auto        lib = libSymbols.find( symbol->GetSchSymbolLibraryName() );

                    const LIB_SYMBOL* definition = nullptr;

                    if( lib != libSymbols.end() )
                        definition = lib->second;
                    else
                        definition = findDefinition( symbol->GetSchSymbolLibraryName(), state.sheet, screen );

                    if( definition )
                        symbol->SetLibSymbol( new LIB_SYMBOL( *definition ) );
                    else
                        wxLogTrace( traceEditJournal, wxS( "Replay: no library symbol for %s" ), state.kiid );
                }
            }

            // Keep the items; the scratch sheet frees the screen and its library symbols.
            scratchScreen->Clear( false );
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

            // Unlink group membership both ways before freeing anything.
            if( EDA_GROUP* group = existing->GetParentGroup() )
            {
                groupOf[id] = group;
                group->RemoveItem( existing );
            }

            if( SCH_GROUP* group = dynamic_cast<SCH_GROUP*>( existing ) )
            {
                deletedGroups.insert( group );
                group->RemoveAll();
            }

            screen->Remove( existing );
            delete existing;
        }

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
                    sheet->SetScreen( screenForSheetFile( sheet->GetFileName(), screen ) );
                }

                sheetsChanged = true;
            }

            if( SCH_GROUP* group = dynamic_cast<SCH_GROUP*>( item ) )
                newGroups.emplace_back( group, &*state.state );

            screen->Append( item );
        }
    }

    std::erase_if( groupOf,
                   [&]( const auto& aEntry )
                   {
                       return deletedGroups.count( aEntry.second ) > 0;
                   } );

    // A modified item stays in its group; the group's own state only lists members.
    for( const auto& [id, group] : groupOf )
    {
        for( const JOURNAL_ITEM_STATE& state : aStates )
        {
            if( KIID( wxString::FromUTF8( state.kiid ) ) != id )
                continue;

            if( SCH_SCREEN* screen = screenFor( state.sheet ) )
            {
                for( SCH_ITEM* item : screen->Items() )
                {
                    if( item->m_Uuid == id && !item->GetParentGroup() )
                        group->AddItem( item );
                }
            }
        }
    }

    for( const auto& [group, groupState] : newGroups )
    {
        SCH_SCREEN* screen = nullptr;

        for( const JOURNAL_ITEM_STATE& state : aStates )
        {
            if( state.state && &*state.state == groupState )
                screen = screenFor( state.sheet );
        }

        if( !screen )
            continue;

        for( const KIID& memberId : JournalGroupMembers( *groupState ) )
        {
            for( SCH_ITEM* item : screen->Items() )
            {
                if( item->m_Uuid == memberId && item != group )
                {
                    if( EDA_GROUP* old = item->GetParentGroup() )
                        old->RemoveItem( item );

                    group->AddItem( item );
                }
            }
        }
    }

    // Sheets deleted here keep their sub-screen aside, so undoing the delete restores it.
    for( auto& [id, sub] : keptSheetScreens )
    {
        sub->DecRefCount();

        if( sub->GetRefCount() == 0 )
        {
            wxString file = wxFileName( sub->GetFileName() ).GetFullPath();
            auto     old = m_detachedScreens.find( file );

            if( old != m_detachedScreens.end() && old->second != sub )
                delete old->second;

            m_detachedScreens[file] = sub;
        }
    }

    if( sheetsChanged )
        m_schematic->RefreshHierarchy();

    return ok;
}


const LIB_SYMBOL* SCH_JOURNAL_APPLIER::findDefinition( const wxString& aName, const std::string& aSheet,
                                                       SCH_SCREEN* aScreen )
{
    auto onScreen = aScreen->GetLibSymbols().find( aName );

    if( onScreen != aScreen->GetLibSymbols().end() && onScreen->second )
        return onScreen->second;

    if( !m_history )
        return nullptr;

    // The next snapshot that has it: of this sheet, else of any sheet.
    const std::vector<JOURNAL_EVENT>& events = m_history->GetEvents();

    for( int ii = m_historyIndex + 1; ii < (int) events.size(); ++ii )
    {
        if( events[ii].kind != "snapshot" )
            continue;

        const SHEET_DEFINITIONS& sheets = snapshotDefinitions( ii );
        const LIB_SYMBOL*        found = nullptr;

        for( const auto& [sheet, definitions] : sheets )
        {
            auto it = definitions.find( aName );

            if( it == definitions.end() )
                continue;

            if( sheet == aSheet )
                return it->second.get();

            if( !found )
                found = it->second.get();
        }

        if( found )
            return found;
    }

    return nullptr;
}


const SCH_JOURNAL_APPLIER::SHEET_DEFINITIONS& SCH_JOURNAL_APPLIER::snapshotDefinitions( int aIndex )
{
    auto known = m_snapshotDefinitions.find( aIndex );

    if( known != m_snapshotDefinitions.end() )
        return known->second;

    SHEET_DEFINITIONS& sheets = m_snapshotDefinitions[aIndex];

    for( const auto& [key, content] : m_history->SnapshotFiles( aIndex ) )
    {
        if( !endsWith( key, "." + FILEEXT::KiCadSchematicFileExtension ) )
            continue;

        std::string block = libSymbolsBlock( content );

        if( block.empty() )
            continue;

        SCH_SHEET   sheet;
        SCH_SCREEN* screen = new SCH_SCREEN( m_schematic.get() );
        sheet.SetScreen( screen );

        try
        {
            STRING_LINE_READER reader( block, wxS( "journal" ) );
            SCH_IO_KICAD_SEXPR io;
            io.LoadContent( reader, &sheet );
        }
        catch( const IO_ERROR& e )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: cannot parse library symbols of %s: %s" ), key, e.What() );
            continue;
        }

        for( const auto& [name, symbol] : screen->GetLibSymbols() )
        {
            if( symbol )
                sheets[key][name] = std::make_unique<LIB_SYMBOL>( *symbol );
        }
    }

    return sheets;
}


SCH_SCREEN* SCH_JOURNAL_APPLIER::screenForSheetFile( const wxString& aFileName, SCH_SCREEN* aParent )
{
    // Sheet file names are relative to the file of the sheet that holds them.
    wxFileName fn( aFileName );

    if( fn.IsRelative() )
        fn.MakeAbsolute( wxFileName( aParent->GetFileName() ).GetPath() );

    fn.Normalize( wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE );

    SCH_SCREENS all( m_schematic->Root() );

    for( SCH_SCREEN* s = all.GetFirst(); s; s = all.GetNext() )
    {
        if( wxFileName( s->GetFileName() ) == fn )
            return s;
    }

    auto detached = m_detachedScreens.find( fn.GetFullPath() );

    if( detached != m_detachedScreens.end() )
    {
        SCH_SCREEN* screen = detached->second;
        m_detachedScreens.erase( detached );
        return screen;
    }

    SCH_SCREEN* screen = new SCH_SCREEN( m_schematic.get() );
    screen->SetFileName( fn.GetFullPath() );
    return screen;
}
