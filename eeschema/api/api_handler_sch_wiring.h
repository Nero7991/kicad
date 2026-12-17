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


#pragma once

#include <memory>

#include <api/api_handler.h>
#include <api/schematic/schematic_wiring_commands.pb.h>
#include <math/vector2d.h>
#include <sch_sheet_path.h>

class SCH_CONTEXT;
class SCH_LABEL_BASE;
class SCH_PIN;
class SCH_SYMBOL;

using namespace kiapi::schematic::commands;


/**
 * Wiring commands for agents: list a symbol's pins with their connection points, connect two
 * pins with a wire, or connect a pin to a net through a short wire and a label.  Each edit is
 * one SCH_COMMIT, so it can be undone and is journaled.
 */
class API_HANDLER_SCH_WIRING : public API_HANDLER
{
public:
    explicit API_HANDLER_SCH_WIRING( std::shared_ptr<SCH_CONTEXT> aContext );

    /// A pin with its connection point and the unit vector pointing away from its symbol.
    struct PIN_AT
    {
        SCH_SYMBOL*    symbol = nullptr;
        SCH_PIN*       pin = nullptr;
        SCH_SHEET_PATH path;
        VECTOR2I       position;
        VECTOR2I       exit;
    };

    /**
     * The wire path from aFrom to aTo: straight when the pins face each other on one line,
     * otherwise a stub out of each pin joined by at most two segments.
     */
    static std::vector<VECTOR2I> RoutePath( const PIN_AT& aFrom, const PIN_AT& aTo, int aStub );

private:
    HANDLER_RESULT<SymbolPinsResponse> handleGetSymbolPins( const HANDLER_CONTEXT<GetSymbolPins>& aCtx );

    HANDLER_RESULT<WiringResponse> handleConnectPins( const HANDLER_CONTEXT<ConnectPins>& aCtx );

    HANDLER_RESULT<WiringResponse> handleConnectPinToNet( const HANDLER_CONTEXT<ConnectPinToNet>& aCtx );

    /// AS_UNHANDLED for another document type, AS_BAD_REQUEST for another project.
    HANDLER_RESULT<bool> checkDocument( const kiapi::common::types::DocumentSpecifier& aDocument ) const;

    HANDLER_RESULT<bool> checkNotBusy() const;

    HANDLER_RESULT<PIN_AT> findPin( const PinReference& aRef ) const;

    /**
     * Add wires along aPath, any junctions they need, and aLabel (may be null) to aPin's sheet
     * in one commit.
     */
    HANDLER_RESULT<WiringResponse> commitWiring( const PIN_AT& aPin, const std::vector<VECTOR2I>& aPath,
                                                 std::unique_ptr<SCH_LABEL_BASE> aLabel, const wxString& aMessage );

    std::shared_ptr<SCH_CONTEXT> m_context;
};
