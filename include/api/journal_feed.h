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

#include <string>

/**
 * The edit journal change feed: an nng pub0 socket on which every written journal event is
 * published as a serialized kiapi.common.commands.JournalFeedEvent.  It runs while at least one
 * journal API handler holds it.
 *
 * The state is per module: each editor kiface links its own copy of common, so the board and
 * schematic editors each run a feed, named after the editor.
 */
class JOURNAL_FEED
{
public:
    /// Start the feed if needed and count one holder.  aName goes in the socket name; the first
    /// holder's name is used.
    static void Acquire( const std::string& aName );

    /// Drop one holder; the last one stops the feed.
    static void Release();

    /// @return the feed's url, or empty when it is not running (or could not start).
    static std::string Url();

    /// The feed's url: api-feed-<pid>-<aName>.sock next to the standard API socket.
    static std::string DefaultUrl( const std::string& aName );
};
