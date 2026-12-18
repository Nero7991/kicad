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

/**
 * Schematic wiring commands (edit journal fork) through a headless kicad-cli api-server.
 */

#include "api_e2e_utils.h"

#include <map>
#include <string>

#include <boost/test/unit_test.hpp>
#include <qa_utils/file_utils.h>

#include <wx/ffile.h>
#include <wx/filefn.h>
#include <wx/filename.h>

#include <api/schematic/schematic_types.pb.h>
#include <api/schematic/schematic_wiring_commands.pb.h>


namespace
{
using namespace kiapi::schematic::commands;

/// Reference designator to symbol KIID for every symbol in the open schematic.
std::map<std::string, std::string> symbolIds( API_TEST_CLIENT&                               aClient,
                                              const kiapi::common::types::DocumentSpecifier& aDoc )
{
    kiapi::common::commands::GetItems request;
    *request.mutable_header()->mutable_document() = aDoc;
    request.add_types( kiapi::common::types::KOT_SCH_SYMBOL );

    kiapi::common::ApiResponse reply;
    BOOST_REQUIRE( aClient.SendCommand( request, &reply ) );
    BOOST_REQUIRE_EQUAL( reply.status().status(), kiapi::common::AS_OK );

    kiapi::common::commands::GetItemsResponse items;
    BOOST_REQUIRE( reply.message().UnpackTo( &items ) );

    std::map<std::string, std::string> ids;

    for( const google::protobuf::Any& any : items.items() )
    {
        kiapi::schematic::types::SchematicSymbolInstance symbol;

        if( any.UnpackTo( &symbol ) )
            ids[symbol.reference_field().text().text()] = symbol.id().value();
    }

    return ids;
}


SymbolPinsResponse symbolPins( API_TEST_CLIENT& aClient, const kiapi::common::types::DocumentSpecifier& aDoc,
                               const std::string& aSymbolId )
{
    GetSymbolPins request;
    *request.mutable_header()->mutable_document() = aDoc;
    request.mutable_symbol()->set_value( aSymbolId );

    kiapi::common::ApiResponse reply;
    BOOST_REQUIRE( aClient.SendCommand( request, &reply ) );
    BOOST_REQUIRE_MESSAGE( reply.status().status() == kiapi::common::AS_OK, reply.status().error_message() );

    SymbolPinsResponse pins;
    BOOST_REQUIRE( reply.message().UnpackTo( &pins ) );
    return pins;
}
} // namespace


BOOST_AUTO_TEST_SUITE( ApiSchWiringE2E )


BOOST_FIXTURE_TEST_CASE( WiringOnHeadlessServer, API_SERVER_E2E_FIXTURE )
{
    BOOST_REQUIRE_MESSAGE( Start(), LastError() );

    KI_TEST::SCOPED_TEMP_DIR tempDir( "kicad_api_sch_wiring" );

    const wxString sourceDir = wxString::FromUTF8( KI_TEST::GetTestDataRootDir() ) + wxS( "cli/basic_test/" );

    for( const wxString& name : { wxS( "basic_test.kicad_pro" ), wxS( "basic_test.kicad_sch" ) } )
    {
        wxFileName destination( tempDir.PathStr(), name );
        BOOST_REQUIRE( wxCopyFile( sourceDir + name, destination.GetFullPath(), true ) );
    }

    wxFileName schFile( tempDir.PathStr(), wxS( "basic_test.kicad_sch" ) );

    kiapi::common::types::DocumentSpecifier schematic;
    BOOST_REQUIRE_MESSAGE(
            Client().OpenDocument( schFile.GetFullPath(), kiapi::common::types::DOCTYPE_SCHEMATIC, &schematic ),
            "OpenDocument(schematic) failed: " + Client().LastError() );

    std::map<std::string, std::string> ids = symbolIds( Client(), schematic );
    BOOST_REQUIRE( ids.count( "J1" ) );
    BOOST_REQUIRE( ids.count( "J2" ) );

    SymbolPinsResponse j1 = symbolPins( Client(), schematic, ids["J1"] );
    BOOST_CHECK_EQUAL( j1.reference(), "J1" );
    BOOST_REQUIRE_EQUAL( j1.pins_size(), 1 );
    BOOST_CHECK_NE( j1.pins( 0 ).direction(), PED_UNKNOWN );

    kiapi::common::ApiResponse reply;

    ConnectPinToNet toNet;
    *toNet.mutable_header()->mutable_document() = schematic;
    toNet.mutable_pin()->mutable_symbol()->set_value( ids["J1"] );
    toNet.mutable_pin()->set_pin( j1.pins( 0 ).number() );
    toNet.set_net( "HEADLESS_NET" );
    toNet.set_kind( NLK_LOCAL );

    BOOST_REQUIRE( Client().SendCommand( toNet, &reply ) );
    BOOST_REQUIRE_MESSAGE( reply.status().status() == kiapi::common::AS_OK, reply.status().error_message() );

    WiringResponse wired;
    BOOST_REQUIRE( reply.message().UnpackTo( &wired ) );
    BOOST_CHECK_GE( wired.created_size(), 2 );
    BOOST_CHECK_NE( wired.net().find( "HEADLESS_NET" ), std::string::npos );

    BOOST_CHECK_NE( symbolPins( Client(), schematic, ids["J1"] ).pins( 0 ).net().find( "HEADLESS_NET" ),
                    std::string::npos );

    SymbolPinsResponse j2 = symbolPins( Client(), schematic, ids["J2"] );
    BOOST_REQUIRE_EQUAL( j2.pins_size(), 1 );

    ConnectPins pins;
    *pins.mutable_header()->mutable_document() = schematic;
    pins.mutable_from()->mutable_symbol()->set_value( ids["J1"] );
    pins.mutable_from()->set_pin( j1.pins( 0 ).number() );
    pins.mutable_to()->mutable_symbol()->set_value( ids["J2"] );
    pins.mutable_to()->set_pin( j2.pins( 0 ).number() );

    BOOST_REQUIRE( Client().SendCommand( pins, &reply ) );
    BOOST_REQUIRE_MESSAGE( reply.status().status() == kiapi::common::AS_OK, reply.status().error_message() );
    BOOST_REQUIRE( reply.message().UnpackTo( &wired ) );
    BOOST_CHECK_GE( wired.created_size(), 1 );
    BOOST_CHECK_GE( wired.path_size(), 2 );

    // Both pins now share a net, which still carries the label from the first command
    const std::string j2Net = symbolPins( Client(), schematic, ids["J2"] ).pins( 0 ).net();
    BOOST_CHECK_EQUAL( j2Net, symbolPins( Client(), schematic, ids["J1"] ).pins( 0 ).net() );
    BOOST_CHECK_NE( j2Net.find( "HEADLESS_NET" ), std::string::npos );

    // A symbol that does not exist is an error, not a crash
    GetSymbolPins missing;
    *missing.mutable_header()->mutable_document() = schematic;
    missing.mutable_symbol()->set_value( "00000000-0000-0000-0000-000000000001" );
    BOOST_REQUIRE( Client().SendCommand( missing, &reply ) );
    BOOST_CHECK_NE( reply.status().status(), kiapi::common::AS_OK );

    BOOST_REQUIRE( Client().SaveDocument( schematic ) );
    BOOST_REQUIRE( Client().CloseAllDocuments() );

    // The saved file holds the new label
    wxFFile  saved( schFile.GetFullPath(), wxS( "r" ) );
    wxString contents;
    BOOST_REQUIRE( saved.ReadAll( &contents ) );
    BOOST_CHECK( contents.Contains( wxS( "(label \"HEADLESS_NET\"" ) ) );
}


BOOST_AUTO_TEST_SUITE_END()
