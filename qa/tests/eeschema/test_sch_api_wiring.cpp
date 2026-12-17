/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */


#include <memory>

#include <boost/test/unit_test.hpp>

#include <api/api_handler_sch_wiring.h>
#include <api/api_utils.h>
#include <api/common/envelope.pb.h>
#include <api/headless_sch_context.h>
#include <schematic_utils/schematic_file_util.h>
#include <settings/settings_manager.h>

#include <connection_graph.h>
#include <locale_io.h>
#include <sch_connection.h>
#include <sch_label.h>
#include <sch_line.h>
#include <sch_pin.h>
#include <sch_screen.h>
#include <sch_symbol.h>
#include <schematic.h>

using kiapi::common::ApiRequest;
using kiapi::common::ApiStatusCode;
using kiapi::common::types::DocumentSpecifier;


namespace
{
struct SCH_WIRING_FIXTURE
{
    SCH_WIRING_FIXTURE()
    {
        KI_TEST::LoadSchematic( m_settingsManager, wxS( "api_kitchen_sink" ), m_schematic );
        m_slot = m_schematic.get();
        m_context = std::make_shared<HEADLESS_SCH_CONTEXT>( &m_slot, &m_settingsManager.Prj() );
        m_handler = std::make_unique<API_HANDLER_SCH_WIRING>( m_context );
    }

    DocumentSpecifier document() const
    {
        DocumentSpecifier doc;
        doc.set_type( kiapi::common::types::DOCTYPE_SCHEMATIC );
        kiapi::common::PackProject( *doc.mutable_project(), m_schematic->Project() );
        return doc;
    }

    template <typename REQUEST, typename REPLY>
    API_RESULT send( const REQUEST& aRequest, REPLY* aReply )
    {
        ApiRequest envelope;
        envelope.mutable_header()->set_client_name( "qa" );
        envelope.mutable_message()->PackFrom( aRequest );

        API_RESULT result = m_handler->Handle( envelope );

        if( result.has_value() )
            BOOST_REQUIRE( result->message().UnpackTo( aReply ) );

        return result;
    }

    /// Symbols with lib id aLibId on the root sheet.
    std::vector<SCH_SYMBOL*> symbols( const wxString& aLibId ) const
    {
        std::vector<SCH_SYMBOL*> found;

        for( SCH_ITEM* item : m_schematic->RootScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            SCH_SYMBOL* symbol = static_cast<SCH_SYMBOL*>( item );

            if( wxString( symbol->GetLibId().Format().wx_str() ) == aLibId )
                found.push_back( symbol );
        }

        return found;
    }

    SCH_PIN* pin( SCH_SYMBOL* aSymbol, const wxString& aNumber ) const
    {
        SCH_SHEET_PATH root = m_schematic->Hierarchy().at( 0 );

        for( SCH_PIN* p : aSymbol->GetPins( &root ) )
        {
            if( p->GetNumber() == aNumber )
                return p;
        }

        return nullptr;
    }

    static PinReference ref( SCH_SYMBOL* aSymbol, const std::string& aPin )
    {
        PinReference r;
        r.mutable_symbol()->set_value( aSymbol->m_Uuid.AsStdString() );
        r.set_pin( aPin );
        return r;
    }

    /// The net of a pin as GetSymbolPins reports it.
    std::string netOfPin( SCH_SYMBOL* aSymbol, const std::string& aPin )
    {
        GetSymbolPins request;
        *request.mutable_header()->mutable_document() = document();
        request.mutable_symbol()->set_value( aSymbol->m_Uuid.AsStdString() );

        SymbolPinsResponse reply;
        BOOST_REQUIRE( send( request, &reply ).has_value() );

        for( const SymbolPin& p : reply.pins() )
        {
            if( p.number() == aPin )
                return p.net();
        }

        return {};
    }

    LOCALE_IO                               m_locale;
    SETTINGS_MANAGER                        m_settingsManager;
    std::unique_ptr<SCHEMATIC>              m_schematic;
    SCHEMATIC*                              m_slot = nullptr;
    std::shared_ptr<HEADLESS_SCH_CONTEXT>   m_context;
    std::unique_ptr<API_HANDLER_SCH_WIRING> m_handler;
};


API_HANDLER_SCH_WIRING::PIN_AT pinAt( const VECTOR2I& aPosition, const VECTOR2I& aExit )
{
    API_HANDLER_SCH_WIRING::PIN_AT at;
    at.position = aPosition;
    at.exit = aExit;
    return at;
}


bool axisAligned( const std::vector<VECTOR2I>& aPath )
{
    for( size_t ii = 1; ii < aPath.size(); ++ii )
    {
        if( aPath[ii].x != aPath[ii - 1].x && aPath[ii].y != aPath[ii - 1].y )
            return false;
    }

    return true;
}
} // namespace


BOOST_FIXTURE_TEST_SUITE( SchApiWiring, SCH_WIRING_FIXTURE )


BOOST_AUTO_TEST_CASE( RoutePaths )
{
    const VECTOR2I right( 1, 0 ), left( -1, 0 ), up( 0, -1 ), down( 0, 1 );
    const int      stub = 100;

    // Facing each other on one line: one straight wire.
    std::vector<VECTOR2I> path =
            API_HANDLER_SCH_WIRING::RoutePath( pinAt( { 0, 0 }, right ), pinAt( { 1000, 0 }, left ), stub );
    BOOST_CHECK( path == std::vector<VECTOR2I>( { { 0, 0 }, { 1000, 0 } } ) );

    // On one line but facing away: stubs, then around.
    path = API_HANDLER_SCH_WIRING::RoutePath( pinAt( { 0, 0 }, left ), pinAt( { 1000, 0 }, right ), stub );
    BOOST_CHECK( path.front() == VECTOR2I( 0, 0 ) );
    BOOST_CHECK( path.back() == VECTOR2I( 1000, 0 ) );
    BOOST_CHECK( path[1] == VECTOR2I( -100, 0 ) );
    BOOST_CHECK( path[path.size() - 2] == VECTOR2I( 1100, 0 ) );
    BOOST_CHECK( axisAligned( path ) );

    // A right-facing pin to a pin facing up, above and to the right: stub, then an L.
    path = API_HANDLER_SCH_WIRING::RoutePath( pinAt( { 0, 0 }, right ), pinAt( { 1000, -1000 }, down ), stub );
    BOOST_CHECK( path == std::vector<VECTOR2I>( { { 0, 0 }, { 1000, 0 }, { 1000, -1000 } } ) );

    // Both pins facing right, offset: no point is repeated and every segment is straight.
    path = API_HANDLER_SCH_WIRING::RoutePath( pinAt( { 0, 0 }, right ), pinAt( { 500, 700 }, right ), stub );
    BOOST_CHECK( path.front() == VECTOR2I( 0, 0 ) );
    BOOST_CHECK( path.back() == VECTOR2I( 500, 700 ) );
    BOOST_CHECK( axisAligned( path ) );

    for( size_t ii = 1; ii < path.size(); ++ii )
        BOOST_CHECK( path[ii] != path[ii - 1] );

    // Vertical pins facing each other.
    path = API_HANDLER_SCH_WIRING::RoutePath( pinAt( { 0, 0 }, down ), pinAt( { 0, 800 }, up ), stub );
    BOOST_CHECK( path == std::vector<VECTOR2I>( { { 0, 0 }, { 0, 800 } } ) );
}


BOOST_AUTO_TEST_CASE( SymbolPins )
{
    std::vector<SCH_SYMBOL*> resistors = symbols( wxS( "Device:R" ) );
    BOOST_REQUIRE( !resistors.empty() );
    SCH_SYMBOL* r = resistors.front();

    GetSymbolPins request;
    *request.mutable_header()->mutable_document() = document();
    request.mutable_symbol()->set_value( r->m_Uuid.AsStdString() );

    SymbolPinsResponse reply;
    BOOST_REQUIRE( send( request, &reply ).has_value() );
    BOOST_CHECK_EQUAL( reply.pins_size(), 2 );
    BOOST_CHECK_EQUAL( reply.sheet(), "/" );
    BOOST_CHECK( !reply.reference().empty() );

    for( const SymbolPin& out : reply.pins() )
    {
        SCH_PIN* p = pin( r, wxString::FromUTF8( out.number() ) );
        BOOST_REQUIRE( p );
        BOOST_CHECK( kiapi::common::UnpackVector2( out.position(), schIUScale ) == p->GetPosition() );
        BOOST_CHECK( out.direction() != PED_UNKNOWN );
        BOOST_CHECK_EQUAL( out.electrical_type(), "passive" );

        // The exit points away from the pin's root, which is on the body.
        VECTOR2I         away = p->GetPosition() - p->GetPinRoot();
        PinExitDirection expected = away.x < 0 ? PED_LEFT : away.x > 0 ? PED_RIGHT : away.y < 0 ? PED_UP : PED_DOWN;
        BOOST_CHECK_EQUAL( out.direction(), expected );
    }

    // Unknown symbol, and a document of another type.
    request.mutable_symbol()->set_value( KIID().AsStdString() );
    API_RESULT result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_BAD_REQUEST );

    request.mutable_header()->mutable_document()->set_type( kiapi::common::types::DOCTYPE_PCB );
    result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), ApiStatusCode::AS_UNHANDLED );
}


BOOST_AUTO_TEST_CASE( ConnectTwoPins )
{
    std::vector<SCH_SYMBOL*> resistors = symbols( wxS( "Device:R" ) );
    BOOST_REQUIRE_GE( resistors.size(), 2u );
    SCH_SYMBOL* a = resistors[0];
    SCH_SYMBOL* b = resistors[1];

    ConnectPins request;
    *request.mutable_header()->mutable_document() = document();
    *request.mutable_from() = ref( a, "1" );
    *request.mutable_to() = ref( b, "2" );

    WiringResponse reply;
    BOOST_REQUIRE( send( request, &reply ).has_value() );

    std::vector<VECTOR2I> path;

    for( const auto& point : reply.path() )
        path.push_back( kiapi::common::UnpackVector2( point, schIUScale ) );

    BOOST_REQUIRE_GE( path.size(), 2u );
    BOOST_CHECK( path.front() == pin( a, wxS( "1" ) )->GetPosition() );
    BOOST_CHECK( path.back() == pin( b, wxS( "2" ) )->GetPosition() );
    BOOST_CHECK( axisAligned( path ) );

    // Every created item is on the sheet.
    BOOST_REQUIRE_GE( reply.created_size(), (int) path.size() - 1 );

    for( const auto& id : reply.created() )
        BOOST_CHECK( m_schematic->ResolveItem( KIID( id.value() ), nullptr, true ) );

    // The two pins share a net, as the API reports it.
    BOOST_CHECK( !reply.net().empty() );
    BOOST_CHECK_EQUAL( netOfPin( a, "1" ), reply.net() );
    BOOST_CHECK_EQUAL( netOfPin( b, "2" ), reply.net() );

    // Errors: a pin the symbol does not have; the same pin twice.
    *request.mutable_to() = ref( b, "99" );
    API_RESULT result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK( result.error().error_message().find( "no pin 99" ) != std::string::npos );

    *request.mutable_to() = ref( a, "1" );
    result = send( request, &reply );
    BOOST_REQUIRE( !result.has_value() );
}


BOOST_AUTO_TEST_CASE( ConnectPinToNamedNet )
{
    std::vector<SCH_SYMBOL*> resistors = symbols( wxS( "Device:R" ) );
    BOOST_REQUIRE_GE( resistors.size(), 2u );

    for( SCH_SYMBOL* r : { resistors[0], resistors[1] } )
    {
        ConnectPinToNet request;
        *request.mutable_header()->mutable_document() = document();
        *request.mutable_pin() = ref( r, "2" );
        request.set_net( "AGENT_NET" );
        request.set_kind( NLK_LOCAL );

        WiringResponse reply;
        BOOST_REQUIRE( send( request, &reply ).has_value() );
        BOOST_REQUIRE_EQUAL( reply.path_size(), 2 );

        // The last created item is the label, at the end of the stub, facing away from the pin.
        SCH_ITEM* item =
                m_schematic->ResolveItem( KIID( reply.created( reply.created_size() - 1 ).value() ), nullptr, true );
        BOOST_REQUIRE( item && item->Type() == SCH_LABEL_T );
        SCH_LABEL* label = static_cast<SCH_LABEL*>( item );
        BOOST_CHECK( label->GetText() == wxS( "AGENT_NET" ) );
        BOOST_CHECK( label->GetPosition() == kiapi::common::UnpackVector2( reply.path( 1 ), schIUScale ) );

        VECTOR2I start = pin( r, wxS( "2" ) )->GetPosition();
        BOOST_CHECK( kiapi::common::UnpackVector2( reply.path( 0 ), schIUScale ) == start );
        BOOST_CHECK_EQUAL( ( label->GetPosition() - start ).EuclideanNorm(), schIUScale.MilsToIU( 100 ) );
    }

    // Both pins are now on AGENT_NET.
    BOOST_CHECK_EQUAL( netOfPin( resistors[0], "2" ), netOfPin( resistors[1], "2" ) );
    BOOST_CHECK( netOfPin( resistors[0], "2" ).find( "AGENT_NET" ) != std::string::npos );

    // A net name is required.
    ConnectPinToNet empty;
    *empty.mutable_header()->mutable_document() = document();
    *empty.mutable_pin() = ref( resistors[0], "1" );
    WiringResponse reply;
    BOOST_CHECK( !send( empty, &reply ).has_value() );
}


BOOST_AUTO_TEST_SUITE_END()
