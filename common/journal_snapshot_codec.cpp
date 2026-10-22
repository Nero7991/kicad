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

#include <journal_snapshot_codec.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include <sqlite3.h>
#include <zstd.h>


namespace
{
constexpr int LEVEL = 6;

/// Nothing larger is delta-compressed: the window would need too much memory.
constexpr int    MAX_WINDOW_LOG = 30;
constexpr size_t MAX_DELTA_INPUT = size_t( 1 ) << MAX_WINDOW_LOG;

/// zstd's smallest window; the ZSTD_WINDOWLOG_* macros need ZSTD_STATIC_LINKING_ONLY.
constexpr int MIN_WINDOW_LOG = 10;


int windowLogFor( size_t aBytes )
{
    int log = (int) std::ceil( std::log2( (double) std::max<size_t>( aBytes, 1 ) ) );
    return std::clamp( log, MIN_WINDOW_LOG, MAX_WINDOW_LOG );
}


struct CCTX_DELETER
{
    void operator()( ZSTD_CCtx* aCtx ) const { ZSTD_freeCCtx( aCtx ); }
};


struct DCTX_DELETER
{
    void operator()( ZSTD_DCtx* aCtx ) const { ZSTD_freeDCtx( aCtx ); }
};
} // namespace


bool JOURNAL_SNAPSHOT_CODEC::Compress( const std::string& aContent, const std::string* aPrefix, std::string* aOut )
{
    std::unique_ptr<ZSTD_CCtx, CCTX_DELETER> ctx( ZSTD_createCCtx() );

    if( !ctx )
        return false;

    ZSTD_CCtx_setParameter( ctx.get(), ZSTD_c_compressionLevel, LEVEL );

    // A delta decoded against the wrong base must fail, not return plausible text.
    ZSTD_CCtx_setParameter( ctx.get(), ZSTD_c_checksumFlag, 1 );

    if( aPrefix )
    {
        if( aPrefix->size() + aContent.size() > MAX_DELTA_INPUT )
            return false;

        // The window must reach back over the whole prefix for unchanged text to match.
        ZSTD_CCtx_setParameter( ctx.get(), ZSTD_c_windowLog, windowLogFor( aPrefix->size() + aContent.size() ) );
        ZSTD_CCtx_setParameter( ctx.get(), ZSTD_c_enableLongDistanceMatching, 1 );

        if( ZSTD_isError( ZSTD_CCtx_refPrefix( ctx.get(), aPrefix->data(), aPrefix->size() ) ) )
            return false;
    }

    aOut->resize( ZSTD_compressBound( aContent.size() ) );
    size_t size = ZSTD_compress2( ctx.get(), aOut->data(), aOut->size(), aContent.data(), aContent.size() );

    if( ZSTD_isError( size ) )
        return false;

    aOut->resize( size );
    return true;
}


bool JOURNAL_SNAPSHOT_CODEC::Decompress( const void* aData, size_t aSize, const std::string* aPrefix,
                                         std::string* aOut )
{
    unsigned long long expected = ZSTD_getFrameContentSize( aData, aSize );

    if( expected == ZSTD_CONTENTSIZE_ERROR || expected == ZSTD_CONTENTSIZE_UNKNOWN || expected > MAX_DELTA_INPUT )
        return false;

    std::unique_ptr<ZSTD_DCtx, DCTX_DELETER> ctx( ZSTD_createDCtx() );

    if( !ctx )
        return false;

    ZSTD_DCtx_setParameter( ctx.get(), ZSTD_d_windowLogMax, MAX_WINDOW_LOG );

    if( aPrefix && ZSTD_isError( ZSTD_DCtx_refPrefix( ctx.get(), aPrefix->data(), aPrefix->size() ) ) )
        return false;

    aOut->resize( (size_t) expected );
    size_t size = ZSTD_decompressDCtx( ctx.get(), aOut->data(), aOut->size(), aData, aSize );

    if( ZSTD_isError( size ) || size != expected )
        return false;

    return true;
}


bool JOURNAL_SNAPSHOT_CODEC::HasEncodingColumns( sqlite3* aDb )
{
    sqlite3_stmt* stmt = nullptr;
    bool          found = false;

    if( sqlite3_prepare_v2( aDb, "PRAGMA table_info(snapshots)", -1, &stmt, nullptr ) != SQLITE_OK )
        return false;

    while( sqlite3_step( stmt ) == SQLITE_ROW )
    {
        const char* name = (const char*) sqlite3_column_text( stmt, 1 );
        found |= name && std::string( name ) == "encoding";
    }

    sqlite3_finalize( stmt );
    return found;
}


bool JOURNAL_SNAPSHOT_CODEC::ReadFile( sqlite3* aDb, bool aHasEncoding, int64_t aEventId, const std::string& aFile,
                                       std::string* aContent, int* aDepth, MEMO* aMemo )
{
    struct ROW
    {
        std::string data;
        std::string encoding;
    };

    const char* sql = aHasEncoding ? "SELECT content, encoding, base_event FROM snapshots "
                                     "WHERE event_id = ? AND file = ? LIMIT 1"
                                   : "SELECT content FROM snapshots WHERE event_id = ? AND file = ? LIMIT 1";

    sqlite3_stmt* stmt = nullptr;

    if( sqlite3_prepare_v2( aDb, sql, -1, &stmt, nullptr ) != SQLITE_OK )
        return false;

    // Walk back to a full copy (or a version decoded before), newest first.
    std::vector<ROW> chain;
    std::string      start;
    bool             haveStart = false;
    bool             walkedToFull = false;
    int64_t          id = aEventId;

    while( true )
    {
        if( aMemo )
        {
            auto it = aMemo->find( aFile );

            if( it != aMemo->end() && it->second.first == id )
            {
                start = it->second.second;
                haveStart = true;
                break;
            }
        }

        sqlite3_reset( stmt );
        sqlite3_bind_int64( stmt, 1, id );
        sqlite3_bind_text( stmt, 2, aFile.c_str(), (int) aFile.size(), SQLITE_TRANSIENT );

        if( sqlite3_step( stmt ) != SQLITE_ROW )
            break;

        ROW         row;
        const char* data = (const char*) sqlite3_column_blob( stmt, 0 );
        row.data.assign( data ? data : "", (size_t) sqlite3_column_bytes( stmt, 0 ) );

        const char* encoding = aHasEncoding ? (const char*) sqlite3_column_text( stmt, 1 ) : nullptr;
        row.encoding = encoding ? encoding : RAW;

        int64_t base = aHasEncoding ? sqlite3_column_int64( stmt, 2 ) : 0;
        bool    delta = row.encoding == ZSTD_DELTA;

        chain.push_back( std::move( row ) );

        if( !delta )
        {
            walkedToFull = true;
            break;
        }

        // A base is always an earlier event; anything else is a corrupt row.
        if( base <= 0 || base >= id )
            break;

        id = base;
    }

    sqlite3_finalize( stmt );

    if( !haveStart && !walkedToFull )
        return false;

    std::string content;
    size_t      deltas = chain.size();

    if( haveStart )
    {
        content = std::move( start );
    }
    else
    {
        // The oldest row is the full copy.
        ROW& full = chain.back();

        if( full.encoding == ZSTD )
        {
            if( !Decompress( full.data.data(), full.data.size(), nullptr, &content ) )
                return false;
        }
        else if( full.encoding == RAW )
        {
            content = std::move( full.data );
        }
        else
        {
            return false;
        }

        deltas = chain.size() - 1;
    }

    for( size_t ii = deltas; ii-- > 0; )
    {
        std::string next;

        if( !Decompress( chain[ii].data.data(), chain[ii].data.size(), &content, &next ) )
            return false;

        content = std::move( next );
    }

    if( aDepth && walkedToFull )
        *aDepth = (int) deltas;

    if( aMemo )
        ( *aMemo )[aFile] = { aEventId, content };

    *aContent = std::move( content );
    return true;
}
