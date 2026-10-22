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

#include <cstdint>
#include <map>
#include <string>
#include <utility>

struct sqlite3;


/**
 * Storage of journal snapshots.
 *
 * A snapshot file is stored either as zstd data ("zstd"), or as zstd data compressed with the
 * previous snapshot of the same file as a prefix ("zstd-delta", base_event naming that
 * snapshot).  A save after a few edits then costs about the size of what changed.  Every
 * MAX_CHAIN deltas a full copy is stored, so rebuilding a file never decodes a long chain.
 * Schema 1 journals hold the file text as is ("raw", or no encoding column at all).
 */
namespace JOURNAL_SNAPSHOT_CODEC
{
static constexpr int MAX_CHAIN = 50;

static constexpr const char* RAW = "raw";
static constexpr const char* ZSTD = "zstd";
static constexpr const char* ZSTD_DELTA = "zstd-delta";

/// Compress aContent, using aPrefix (the previous version) as a dictionary when not null.
bool Compress( const std::string& aContent, const std::string* aPrefix, std::string* aOut );

/// Reverse Compress().  aPrefix must be the same prefix that compressed the data.
bool Decompress( const void* aData, size_t aSize, const std::string* aPrefix, std::string* aOut );

/// True if the snapshots table has the schema 2 encoding columns.
bool HasEncodingColumns( sqlite3* aDb );

/// Last decoded content per file, to shorten chains on repeated reads.
using MEMO = std::map<std::string, std::pair<int64_t, std::string>>;

/**
 * Read aFile of snapshot aEventId, resolving deltas.
 * @param aDepth receives the number of deltas back to the last full copy (when not null and
 *               the chain was walked to its start).
 * @return false if a row is missing or does not decode.
 */
bool ReadFile( sqlite3* aDb, bool aHasEncoding, int64_t aEventId, const std::string& aFile, std::string* aContent,
               int* aDepth = nullptr, MEMO* aMemo = nullptr );
} // namespace JOURNAL_SNAPSHOT_CODEC
