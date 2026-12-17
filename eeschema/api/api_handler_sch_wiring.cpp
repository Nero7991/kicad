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
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */


#include <api/api_handler_sch_wiring.h>

#include <deque>

#include <fmt/format.h>
#include <trace_helpers.h>
#include <wx/log.h>

#include <advanced_config.h>
#include <api/api_utils.h>
#include <api/sch_context.h>
#include <pin_type.h>
#include <sch_commit.h>
#include <sch_connection.h>
#include <sch_junction.h>
#include <sch_label.h>
#include <sch_line.h>
#include <sch_pin.h>
#include <sch_screen.h>
#include <sch_symbol.h>
#include <schematic.h>

using kiapi::common::PackVector2;
using kiapi::common::UnpackDistance;
using kiapi::common::types::DocumentSpecifier;


namespace
{
ApiResponseStatus error( ApiStatusCode aCode, const std::string& aMessage )
{
    ApiResponseStatus e;
    e.set_status( aCode );
    e.set_error_message( aMessage );
    return e;
}


VECTOR2I unitOf( const VECTOR2I& aVector )
{
    // Pins are axis aligned; keep the dominant axis.
    if( std::abs( aVector.x ) >= std::abs( aVector.y ) )
        return VECTOR2I( aVector.x > 0 ? 1 : ( aVector.x < 0 ? -1 : 0 ), 0 );

    return VECTOR2I( 0, aVector.y > 0 ? 1 : -1 );
}


PinExitDirection directionOf( const VECTOR2I& aExit )
{
    if( aExit.x < 0 )
        return PED_LEFT;

    if( aExit.x > 0 )
        return PED_RIGHT;

    if( aExit.y < 0 )
        return PED_UP;

    if( aExit.y > 0 )
        return PED_DOWN;

    return PED_UNKNOWN;
}


SPIN_STYLE spinFor( const VECTOR2I& aExit )
{
    // The label's text continues in the direction the wire left the pin.
    if( aExit.x < 0 )
        return SPIN_STYLE::LEFT;

    if( aExit.y < 0 )
        return SPIN_STYLE::UP;

    if( aExit.y > 0 )
        return SPIN_STYLE::BOTTOM;

    return SPIN_STYLE::RIGHT;
}


int stubLength( const kiapi::common::types::Distance& aDistance )
{
    int stub = UnpackDistance( aDistance, schIUScale );
    return stub > 0 ? stub : schIUScale.MilsToIU( 100 );
}


std::string netOf( const SCH_PIN* aPin, const SCH_SHEET_PATH& aPath )
{
    // Engine aware: reads the published connectivity model when it is in use.
    std::optional<wxString> name = aPin->GetConnectionName( &aPath );
    return name ? name->ToStdString( wxConvUTF8 ) : std::string();
}
/**
 * Bring connectivity up to date before nets are read.  With the connectivity engine the model
 * is rebuilt, as GetSchematicNetlist does; not while the editor is busy, since an interactive
 * tool must not see it change.  @return false when nets cannot be reported now.
 */
bool refreshConnectivity( SCH_CONTEXT& aContext )
{
    if( !ADVANCED_CFG::GetCfg().m_ConnectivityEngine )
        return true;

    if( !aContext.CanAcceptApiCommands() )
        return false;

    try
    {
        aContext.GetSchematic()->RebuildConnectivity();
        return true;
    }
    catch( const std::exception& e )
    {
        wxLogTrace( traceApi, wxS( "Wiring: connectivity rebuild failed: %s" ), wxString::FromUTF8( e.what() ) );
        return false;
    }
}
} // namespace


API_HANDLER_SCH_WIRING::API_HANDLER_SCH_WIRING( std::shared_ptr<SCH_CONTEXT> aContext ) :
        m_context( std::move( aContext ) )
{
    registerHandler<GetSymbolPins, SymbolPinsResponse>( &API_HANDLER_SCH_WIRING::handleGetSymbolPins );
    registerHandler<ConnectPins, WiringResponse>( &API_HANDLER_SCH_WIRING::handleConnectPins );
    registerHandler<ConnectPinToNet, WiringResponse>( &API_HANDLER_SCH_WIRING::handleConnectPinToNet );
}


HANDLER_RESULT<bool> API_HANDLER_SCH_WIRING::checkDocument( const DocumentSpecifier& aDocument ) const
{
    if( aDocument.type() != kiapi::common::types::DOCTYPE_SCHEMATIC )
        return tl::unexpected( error( ApiStatusCode::AS_UNHANDLED, "" ) );

    if( !m_context || !m_context->GetSchematic() )
        return tl::unexpected( error( ApiStatusCode::AS_BAD_REQUEST, "no schematic is open" ) );

    const PROJECT& prj = m_context->Prj();

    if( aDocument.project().name() != prj.GetProjectName().ToStdString( wxConvUTF8 )
        || aDocument.project().path() != prj.GetProjectPath().ToStdString( wxConvUTF8 ) )
    {
        return tl::unexpected(
                error( ApiStatusCode::AS_BAD_REQUEST,
                       fmt::format( "the requested project {} is not open", aDocument.project().name() ) ) );
    }

    return true;
}


HANDLER_RESULT<bool> API_HANDLER_SCH_WIRING::checkNotBusy() const
{
    if( !m_context->CanAcceptApiCommands() )
    {
        return tl::unexpected(
                error( ApiStatusCode::AS_BUSY, "the editor is busy; finish the active tool or dialog first" ) );
    }

    return true;
}


HANDLER_RESULT<API_HANDLER_SCH_WIRING::PIN_AT> API_HANDLER_SCH_WIRING::findPin( const PinReference& aRef ) const
{
    SCHEMATIC* schematic = m_context->GetSchematic();
    PIN_AT     found;
    KIID       id( aRef.symbol().value() );
    SCH_ITEM*  item = schematic->ResolveItem( id, &found.path, true );

    if( !item || item->Type() != SCH_SYMBOL_T )
    {
        return tl::unexpected(
                error( ApiStatusCode::AS_BAD_REQUEST, fmt::format( "no symbol with id {}", aRef.symbol().value() ) ) );
    }

    found.symbol = static_cast<SCH_SYMBOL*>( item );
    wxString number = wxString::FromUTF8( aRef.pin() );

    for( SCH_PIN* pin : found.symbol->GetPins( &found.path ) )
    {
        if( pin->GetNumber() == number )
        {
            found.pin = pin;
            break;
        }
    }

    if( !found.pin )
    {
        return tl::unexpected(
                error( ApiStatusCode::AS_BAD_REQUEST,
                       fmt::format( "{} has no pin {} in this unit",
                                    found.symbol->GetRef( &found.path ).ToStdString( wxConvUTF8 ), aRef.pin() ) ) );
    }

    found.position = found.pin->GetPosition();
    found.exit = unitOf( found.position - found.pin->GetPinRoot() );

    if( found.exit == VECTOR2I( 0, 0 ) )
    {
        // A zero-length pin: its orientation names the side its body is on.
        switch( found.pin->PinDrawOrient( found.symbol->GetTransform() ) )
        {
        case PIN_ORIENTATION::PIN_RIGHT: found.exit = VECTOR2I( -1, 0 ); break;
        case PIN_ORIENTATION::PIN_LEFT: found.exit = VECTOR2I( 1, 0 ); break;
        case PIN_ORIENTATION::PIN_UP: found.exit = VECTOR2I( 0, 1 ); break;
        default: found.exit = VECTOR2I( 0, -1 ); break;
        }
    }

    return found;
}


std::vector<VECTOR2I> API_HANDLER_SCH_WIRING::RoutePath( const PIN_AT& aFrom, const PIN_AT& aTo, int aStub )
{
    VECTOR2I a = aFrom.position;
    VECTOR2I b = aTo.position;

    // Facing each other on one line: a single straight wire.
    if( aFrom.exit == -aTo.exit && ( a.x == b.x || a.y == b.y ) )
    {
        VECTOR2I gap = b - a;

        if( ( gap.x * aFrom.exit.x + gap.y * aFrom.exit.y ) > 0 && ( aFrom.exit.x == 0 ) == ( gap.x == 0 ) )
            return { a, b };
    }

    VECTOR2I a1 = a + aFrom.exit * aStub;
    VECTOR2I b1 = b + aTo.exit * aStub;

    // Leave the far stub straight: arrive along the axis it lies on.
    VECTOR2I elbow = aTo.exit.y != 0 ? VECTOR2I( b1.x, a1.y ) : VECTOR2I( a1.x, b1.y );

    std::vector<VECTOR2I> raw = { a, a1, elbow, b1, b };
    std::vector<VECTOR2I> path;

    for( const VECTOR2I& point : raw )
    {
        if( !path.empty() && path.back() == point )
            continue;

        // Drop a point that only continues the previous segment in the same direction.
        if( path.size() >= 2 )
        {
            VECTOR2I prev = path[path.size() - 2];
            VECTOR2I mid = path.back();
            VECTOR2I d1 = mid - prev;
            VECTOR2I d2 = point - mid;
            bool     collinear = ( d1.x == 0 && d2.x == 0 ) || ( d1.y == 0 && d2.y == 0 );
            bool     sameWay = ( d1.x * d2.x + d1.y * d2.y ) > 0;

            if( collinear && sameWay )
                path.back() = point;
            else
                path.push_back( point );

            continue;
        }

        path.push_back( point );
    }

    return path;
}


HANDLER_RESULT<WiringResponse> API_HANDLER_SCH_WIRING::commitWiring( const PIN_AT&                   aPin,
                                                                     const std::vector<VECTOR2I>&    aPath,
                                                                     std::unique_ptr<SCH_LABEL_BASE> aLabel,
                                                                     const wxString&                 aMessage )
{
    SCH_SCREEN* screen = aPin.path.LastScreen();

    if( !screen )
        return tl::unexpected( error( ApiStatusCode::AS_INTERNAL_ERROR, "the symbol's sheet has no screen" ) );

    std::vector<std::unique_ptr<SCH_ITEM>> created;
    std::deque<EDA_ITEM*>                  wires;

    for( size_t ii = 1; ii < aPath.size(); ++ii )
    {
        auto wire = std::make_unique<SCH_LINE>( aPath[ii - 1], LAYER_WIRE );
        wire->SetEndPoint( aPath[ii] );
        wires.push_back( wire.get() );
        created.push_back( std::move( wire ) );
    }

    // Junctions are found against the screen, so place the wires there for the query only.
    for( EDA_ITEM* wire : wires )
        screen->Append( static_cast<SCH_ITEM*>( wire ), false );

    std::vector<VECTOR2I> junctions = screen->GetNeededJunctions( wires );

    for( EDA_ITEM* wire : wires )
        screen->Remove( static_cast<SCH_ITEM*>( wire ) );

    for( const VECTOR2I& point : junctions )
        created.push_back( std::make_unique<SCH_JUNCTION>( point ) );

    if( aLabel )
        created.push_back( std::move( aLabel ) );

    WiringResponse reply;

    for( const VECTOR2I& point : aPath )
        PackVector2( *reply.add_path(), point, schIUScale );

    SCH_COMMIT commit( m_context->GetToolManager() );

    for( std::unique_ptr<SCH_ITEM>& item : created )
    {
        reply.add_created()->set_value( item->m_Uuid.AsStdString() );
        commit.Add( item.release(), screen );
    }

    commit.Push( aMessage );

    if( refreshConnectivity( *m_context ) )
        reply.set_net( netOf( aPin.pin, aPin.path ) );

    return reply;
}


HANDLER_RESULT<SymbolPinsResponse>
API_HANDLER_SCH_WIRING::handleGetSymbolPins( const HANDLER_CONTEXT<GetSymbolPins>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.header().document() ); !valid )
        return tl::unexpected( valid.error() );

    SCHEMATIC*     schematic = m_context->GetSchematic();
    SCH_SHEET_PATH path;
    SCH_ITEM*      item = schematic->ResolveItem( KIID( aCtx.Request.symbol().value() ), &path, true );

    if( !item || item->Type() != SCH_SYMBOL_T )
    {
        return tl::unexpected( error( ApiStatusCode::AS_BAD_REQUEST,
                                      fmt::format( "no symbol with id {}", aCtx.Request.symbol().value() ) ) );
    }

    SCH_SYMBOL*        symbol = static_cast<SCH_SYMBOL*>( item );
    SymbolPinsResponse reply;

    reply.mutable_symbol()->set_value( symbol->m_Uuid.AsStdString() );
    reply.set_reference( symbol->GetRef( &path ).ToStdString( wxConvUTF8 ) );
    reply.set_sheet( path.PathHumanReadable().ToStdString( wxConvUTF8 ) );

    bool netsKnown = refreshConnectivity( *m_context );

    for( SCH_PIN* pin : symbol->GetPins( &path ) )
    {
        PinReference ref;
        ref.mutable_symbol()->set_value( symbol->m_Uuid.AsStdString() );
        ref.set_pin( pin->GetNumber().ToStdString( wxConvUTF8 ) );

        HANDLER_RESULT<PIN_AT> at = findPin( ref );

        if( !at )
            continue;

        SymbolPin* out = reply.add_pins();
        out->set_number( ref.pin() );
        out->set_name( pin->GetName().ToStdString( wxConvUTF8 ) );
        PackVector2( *out->mutable_position(), at->position, schIUScale );
        out->set_direction( directionOf( at->exit ) );
        out->set_electrical_type( GetCanonicalElectricalTypeName( pin->GetType() ).ToStdString( wxConvUTF8 ) );
        if( netsKnown )
            out->set_net( netOf( pin, path ) );
    }

    return reply;
}


HANDLER_RESULT<WiringResponse> API_HANDLER_SCH_WIRING::handleConnectPins( const HANDLER_CONTEXT<ConnectPins>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.header().document() ); !valid )
        return tl::unexpected( valid.error() );

    if( HANDLER_RESULT<bool> ready = checkNotBusy(); !ready )
        return tl::unexpected( ready.error() );

    HANDLER_RESULT<PIN_AT> from = findPin( aCtx.Request.from() );

    if( !from )
        return tl::unexpected( from.error() );

    HANDLER_RESULT<PIN_AT> to = findPin( aCtx.Request.to() );

    if( !to )
        return tl::unexpected( to.error() );

    if( from->path.LastScreen() != to->path.LastScreen() )
    {
        return tl::unexpected( error( ApiStatusCode::AS_BAD_REQUEST,
                                      "the pins are on different sheets; use ConnectPinToNet with a global "
                                      "label, or a hierarchical connection" ) );
    }

    if( from->position == to->position )
        return tl::unexpected( error( ApiStatusCode::AS_BAD_REQUEST, "the pins are already at the same point" ) );

    std::vector<VECTOR2I> path = RoutePath( *from, *to, stubLength( aCtx.Request.stub_length() ) );
    return commitWiring( *from, path, nullptr, _( "Connect Pins via API" ) );
}


HANDLER_RESULT<WiringResponse>
API_HANDLER_SCH_WIRING::handleConnectPinToNet( const HANDLER_CONTEXT<ConnectPinToNet>& aCtx )
{
    if( HANDLER_RESULT<bool> valid = checkDocument( aCtx.Request.header().document() ); !valid )
        return tl::unexpected( valid.error() );

    if( HANDLER_RESULT<bool> ready = checkNotBusy(); !ready )
        return tl::unexpected( ready.error() );

    wxString net = wxString::FromUTF8( aCtx.Request.net() ).Trim().Trim( false );

    if( net.IsEmpty() )
        return tl::unexpected( error( ApiStatusCode::AS_BAD_REQUEST, "a net name is required" ) );

    HANDLER_RESULT<PIN_AT> pin = findPin( aCtx.Request.pin() );

    if( !pin )
        return tl::unexpected( pin.error() );

    VECTOR2I end = pin->position + pin->exit * stubLength( aCtx.Request.stub_length() );

    std::unique_ptr<SCH_LABEL_BASE> label;

    if( aCtx.Request.kind() == NLK_GLOBAL )
        label = std::make_unique<SCH_GLOBALLABEL>( end, net );
    else
        label = std::make_unique<SCH_LABEL>( end, net );

    label->SetSpinStyle( spinFor( pin->exit ) );

    return commitWiring( *pin, { pin->position, end }, std::move( label ), _( "Connect Pin to Net via API" ) );
}
