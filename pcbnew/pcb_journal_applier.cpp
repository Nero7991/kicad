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

#include <pcb_journal_applier.h>

#include <regex>
#include <set>
#include <unordered_set>

#include <wx/log.h>

#include <board.h>
#include <board_connected_item.h>
#include <component_classes/component_class.h>
#include <connectivity/connectivity_data.h>
#include <component_classes/component_class_manager.h>
#include <footprint.h>
#include <netinfo.h>
#include <eda_group.h>
#include <pcb_edit_journal.h>
#include <pcb_group.h>
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr.h>
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr_parser.h>
#include <richio.h>
#include <zone.h>
#include <zone_filler.h>


PCB_JOURNAL_APPLIER::PCB_JOURNAL_APPLIER() :
        m_board( std::make_unique<BOARD>() )
{
}


PCB_JOURNAL_APPLIER::~PCB_JOURNAL_APPLIER() = default;


std::unique_ptr<BOARD> PCB_JOURNAL_APPLIER::ParseBoard( const std::string& aContent )
{
    try
    {
        STRING_LINE_READER        reader( aContent, wxS( "journal" ) );
        PCB_IO_KICAD_SEXPR_PARSER parser( &reader, nullptr, nullptr );
        BOARD_ITEM*               item = parser.Parse();

        if( item && item->Type() == PCB_T )
            return std::unique_ptr<BOARD>( static_cast<BOARD*>( item ) );

        delete item;
    }
    catch( const IO_ERROR& e )
    {
        wxLogTrace( traceEditJournal, wxS( "Replay: board parse failed: %s" ), e.What() );
    }

    return nullptr;
}


std::unique_ptr<BOARD> PCB_JOURNAL_APPLIER::ParseItems( const std::vector<const std::string*>& aStates )
{
    std::string content =
            "(kicad_pcb (version " + std::to_string( SEXPR_BOARD_FILE_VERSION ) + ") (generator \"pcbnew\")\n";

    for( const std::string* state : aStates )
    {
        content += *state;
        content += '\n';
    }

    content += ")\n";

    return ParseBoard( content );
}


bool PCB_JOURNAL_APPLIER::LoadState( const JOURNAL_FILES& aFiles )
{
    for( const auto& [file, content] : aFiles )
    {
        if( file.size() > 10 && file.compare( file.size() - 10, 10, ".kicad_pcb" ) == 0 )
        {
            std::unique_ptr<BOARD> board = ParseBoard( content );

            if( !board )
                return false;

            m_board = std::move( board );
            m_boardKey = file;
            m_board->BuildConnectivity();
            return true;
        }
    }

    // No board in the snapshot: start from an empty design.
    m_board = std::make_unique<BOARD>();
    return aFiles.empty();
}


JOURNAL_FILES PCB_JOURNAL_APPLIER::SaveState()
{
    return { { m_boardKey.empty() ? std::string( "replay.kicad_pcb" ) : m_boardKey,
               PCB_EDIT_JOURNAL::FormatBoard( m_board.get() ) } };
}


void PCB_JOURNAL_APPLIER::removeItem( BOARD_ITEM* aItem )
{
    if( EDA_GROUP* group = aItem->GetParentGroup() )
        group->RemoveItem( aItem );

    if( PCB_GROUP* group = dynamic_cast<PCB_GROUP*>( aItem ) )
        group->RemoveAll();

    m_board->Remove( aItem );
    delete aItem;
}


void PCB_JOURNAL_APPLIER::adoptItem( BOARD_ITEM* aItem )
{
    // Nets are referenced by name; bind them to the target board's net list.
    auto bindNet = [&]( BOARD_ITEM* aChild )
    {
        if( BOARD_CONNECTED_ITEM* connected = dynamic_cast<BOARD_CONNECTED_ITEM*>( aChild ) )
        {
            wxString      name = connected->GetNetname();
            NETINFO_ITEM* net = name.IsEmpty() ? NETINFO_LIST::OrphanedItem() : m_board->FindNet( name );

            if( !net )
            {
                net = new NETINFO_ITEM( m_board.get(), name );
                m_board->Add( net, ADD_MODE::INSERT, true );
            }

            connected->SetNet( net );
        }
    };

    bindNet( aItem );
    aItem->RunOnChildren( bindNet, RECURSE_MODE::RECURSE );

    m_board->Add( aItem, ADD_MODE::APPEND, true );
}


bool PCB_JOURNAL_APPLIER::Apply( const std::vector<JOURNAL_ITEM_STATE>& aStates )
{
    bool ok = true;

    // Parse first: an item whose new state cannot be parsed stays as it is.
    std::vector<const std::string*>     toParse;
    std::map<std::string, std::string*> stateOf; // kiid -> new state

    for( const JOURNAL_ITEM_STATE& state : aStates )
    {
        if( state.state && !state.state->empty() )
            toParse.push_back( &*state.state );
    }

    std::vector<std::unique_ptr<BOARD>> scratchBoards;
    std::set<std::string>               unparsed;

    if( !toParse.empty() )
    {
        if( std::unique_ptr<BOARD> scratch = ParseItems( toParse ) )
        {
            scratchBoards.push_back( std::move( scratch ) );
        }
        else
        {
            // One bad state must not take the rest of the event with it.
            for( const JOURNAL_ITEM_STATE& state : aStates )
            {
                if( !state.state || state.state->empty() )
                    continue;

                if( std::unique_ptr<BOARD> single = ParseItems( { &*state.state } ) )
                    scratchBoards.push_back( std::move( single ) );
                else
                    unparsed.insert( state.kiid );
            }

            ok = false;
        }
    }

    std::map<KIID, EDA_GROUP*> groupOf;
    std::set<EDA_GROUP*>       deletedGroups;
    CONNECTIVITY_DATA*         connectivity = m_board->GetConnectivity().get();

    for( const JOURNAL_ITEM_STATE& state : aStates )
    {
        if( unparsed.count( state.kiid ) )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: cannot parse the state of %s; keeping it" ), state.kiid );
            continue;
        }

        if( state.state && !state.state->empty() )
            stateOf[state.kiid] = const_cast<std::string*>( &*state.state );

        KIID        id( wxString::FromUTF8( state.kiid ) );
        BOARD_ITEM* existing = m_board->ResolveItem( id, true );

        if( existing && existing->GetParent() != m_board.get() )
        {
            wxLogTrace( traceEditJournal, wxS( "Replay: %s is not a top-level item" ), state.kiid );
            existing = nullptr;
            ok = false;
        }

        if( existing )
        {
            // A modified item keeps its group; the group's own state only lists members.
            if( EDA_GROUP* group = existing->GetParentGroup() )
                groupOf[id] = group;

            if( PCB_GROUP* group = dynamic_cast<PCB_GROUP*>( existing ) )
                deletedGroups.insert( group );

            // Keep connectivity free of pointers to deleted items (ratsnest, padstack layers).
            if( connectivity )
                connectivity->Remove( existing );

            removeItem( existing );
        }
    }

    std::erase_if( groupOf,
                   [&]( const auto& aEntry )
                   {
                       return deletedGroups.count( aEntry.second ) > 0;
                   } );

    std::vector<BOARD_ITEM*> parsed;
    std::vector<PCB_GROUP*>  newGroups;

    for( std::unique_ptr<BOARD>& scratch : scratchBoards )
    {
        std::vector<BOARD_ITEM*> items;

        for( BOARD_ITEM* item : scratch->GetItemSet() )
        {
            if( item->GetParent() == scratch.get() && item->Type() != PCB_NETINFO_T )
                items.push_back( item );
        }

        for( BOARD_ITEM* item : items )
        {
            if( EDA_GROUP* group = item->GetParentGroup() )
                group->RemoveItem( item );

            // A footprint's component class belongs to the board that parsed it; carry the
            // names over and resolve them against the target before the scratch board goes.
            std::unordered_set<wxString> componentClasses;

            if( item->Type() == PCB_FOOTPRINT_T )
            {
                FOOTPRINT* footprint = static_cast<FOOTPRINT*>( item );

                if( const COMPONENT_CLASS* cls = footprint->GetStaticComponentClass() )
                {
                    for( const COMPONENT_CLASS* constituent : cls->GetConstituentClasses() )
                        componentClasses.insert( constituent->GetName() );
                }
            }

            scratch->Remove( item );
            adoptItem( item );

            if( item->Type() == PCB_FOOTPRINT_T )
            {
                FOOTPRINT* footprint = static_cast<FOOTPRINT*>( item );
                footprint->ResolveComponentClassNames( m_board.get(), componentClasses );
                footprint->InvalidateComponentClassCache();
            }

            if( connectivity )
                connectivity->Add( item );

            // Groups and generators (tuning patterns) both list their members.
            if( PCB_GROUP* group = dynamic_cast<PCB_GROUP*>( item ) )
                newGroups.push_back( group );

            parsed.push_back( item );
        }
    }

    for( BOARD_ITEM* item : parsed )
    {
        auto it = groupOf.find( item->m_Uuid );

        if( it != groupOf.end() && !item->GetParentGroup() )
            it->second->AddItem( item );
    }

    for( PCB_GROUP* group : newGroups )
    {
        auto it = stateOf.find( group->m_Uuid.AsStdString() );

        if( it == stateOf.end() )
            continue;

        for( const KIID& memberId : JournalGroupMembers( *it->second ) )
        {
            BOARD_ITEM* member = m_board->ResolveItem( memberId, true );

            if( member && member != group && member->GetParent() == m_board.get() )
            {
                if( EDA_GROUP* old = member->GetParentGroup() )
                    old->RemoveItem( member );

                group->AddItem( member );
            }
        }
    }

    return ok;
}


void PCB_JOURNAL_APPLIER::RefillZones()
{
    std::vector<ZONE*> unfilled;

    for( ZONE* zone : m_board->Zones() )
    {
        if( !zone->IsFilled() && !zone->GetIsRuleArea() )
            unfilled.push_back( zone );
    }

    if( unfilled.empty() )
        return;

    m_board->BuildConnectivity();

    ZONE_FILLER filler( m_board.get(), nullptr );
    filler.Fill( unfilled );
}
