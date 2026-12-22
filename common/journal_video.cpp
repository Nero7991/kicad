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

#include <journal_video.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

#include <cairo.h>
#include <wx/datetime.h>
#include <wx/dir.h>
#include <wx/filename.h>
#include <wx/log.h>

#include <journal_replayer.h>


JOURNAL_VIDEO_WRITER::~JOURNAL_VIDEO_WRITER()
{
    Close();
}


#ifndef _WIN32
namespace
{
/// Start ffmpeg with aArgs, without a shell.  @return its pid, or -1.  aStdin receives the
/// write end of a pipe to its standard input when not null.
pid_t spawnFfmpeg( const std::vector<std::string>& aArgs, int* aStdin )
{
    std::vector<char*> argv;

    for( const std::string& arg : aArgs )
        argv.push_back( const_cast<char*>( arg.c_str() ) );

    argv.push_back( nullptr );

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init( &actions );

    int fds[2] = { -1, -1 };

    if( aStdin )
    {
        if( pipe( fds ) != 0 )
        {
            posix_spawn_file_actions_destroy( &actions );
            return -1;
        }

        // Neither end may leak into other processes KiCad starts.
        fcntl( fds[0], F_SETFD, FD_CLOEXEC );
        fcntl( fds[1], F_SETFD, FD_CLOEXEC );
        posix_spawn_file_actions_adddup2( &actions, fds[0], STDIN_FILENO );
    }
    else
    {
        posix_spawn_file_actions_addopen( &actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0 );
    }

    posix_spawn_file_actions_addopen( &actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0 );

    if( !aStdin )
        posix_spawn_file_actions_addopen( &actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0 );

    const char* path = getenv( "PATH" );
    std::string program =
            JOURNAL_VIDEO_WRITER::FindFfmpeg( path ? path : "", JOURNAL_VIDEO_WRITER::FfmpegFallbackDirs() );
    pid_t pid = -1;
    int   rc = program.empty() ? ENOENT : posix_spawn( &pid, program.c_str(), &actions, nullptr, argv.data(), environ );

    posix_spawn_file_actions_destroy( &actions );

    if( aStdin )
    {
        close( fds[0] );

        if( rc != 0 )
            close( fds[1] );
        else
            *aStdin = fds[1];
    }

    return rc == 0 ? pid : -1;
}


bool waitOk( pid_t aPid )
{
    int status = 0;

    while( waitpid( aPid, &status, 0 ) < 0 )
    {
        if( errno != EINTR )
            return false;
    }

    return WIFEXITED( status ) && WEXITSTATUS( status ) == 0;
}
} // namespace
#endif


std::vector<std::string> JOURNAL_VIDEO_WRITER::FfmpegFallbackDirs()
{
#ifdef _WIN32
    return {};
#else
    // Homebrew (Apple silicon, then Intel and Linux), MacPorts.
    return { "/opt/homebrew/bin", "/usr/local/bin", "/opt/local/bin" };
#endif
}


std::string JOURNAL_VIDEO_WRITER::FindFfmpeg( const std::string& aPathEnv, const std::vector<std::string>& aExtraDirs )
{
#ifdef _WIN32
    return "ffmpeg";
#else
    std::vector<std::string> dirs;
    size_t                   start = 0;

    while( start <= aPathEnv.size() )
    {
        size_t end = aPathEnv.find( ':', start );

        if( end == std::string::npos )
            end = aPathEnv.size();

        // An empty PATH entry means the current directory; never run ffmpeg from there.
        if( end > start && aPathEnv[start] == '/' )
            dirs.push_back( aPathEnv.substr( start, end - start ) );

        start = end + 1;
    }

    dirs.insert( dirs.end(), aExtraDirs.begin(), aExtraDirs.end() );

    for( const std::string& dir : dirs )
    {
        std::string candidate = dir + "/ffmpeg";
        struct stat info;

        if( stat( candidate.c_str(), &info ) == 0 && S_ISREG( info.st_mode ) && access( candidate.c_str(), X_OK ) == 0 )
            return candidate;
    }

    return {};
#endif
}


bool JOURNAL_VIDEO_WRITER::FfmpegAvailable()
{
#ifdef _WIN32
    return std::system( "ffmpeg -version > NUL 2>&1" ) == 0;
#else
    pid_t pid = spawnFfmpeg( { "ffmpeg", "-version" }, nullptr );
    return pid > 0 && waitOk( pid );
#endif
}


bool JOURNAL_VIDEO_WRITER::Open( const wxString& aPath, int aWidth, int aHeight, int aFps, wxString* aMessage )
{
    Close();

    m_width = aWidth;
    m_height = aHeight;
    m_frames = 0;
    m_pngDir.clear();

    if( aWidth <= 0 || aHeight <= 0 || aFps <= 0 )
        return false;

    if( FfmpegAvailable() )
    {
        // yuv420p, which every player accepts, needs even dimensions; callers round the size.
#ifdef _WIN32
        // No shell metacharacters can reach cmd.exe: refuse names that would need escaping.
        if( aPath.find_first_of( wxS( "\"%^&|<>" ) ) != wxString::npos )
        {
            if( aMessage )
                *aMessage = wxS( "The video file name contains characters that cannot be passed to ffmpeg." );

            return false;
        }

        wxString cmd = wxString::Format( wxS( "ffmpeg -y -loglevel error -f rawvideo -pix_fmt rgb24 -s %dx%d -r %d "
                                              "-i - -c:v libx264 -pix_fmt yuv420p -movflags +faststart \"%s\"" ),
                                         aWidth, aHeight, aFps, aPath );
        m_pipe = _popen( cmd.utf8_str(), "wb" );

        if( m_pipe )
#else
        // "file:" keeps a name starting with '-' or holding ':' from being read as an option or
        // protocol.
        std::vector<std::string> args = { "ffmpeg",
                                          "-y",
                                          "-loglevel",
                                          "error",
                                          "-f",
                                          "rawvideo",
                                          "-pix_fmt",
                                          "rgb24",
                                          "-s",
                                          std::to_string( aWidth ) + "x" + std::to_string( aHeight ),
                                          "-r",
                                          std::to_string( aFps ),
                                          "-i",
                                          "-",
                                          "-c:v",
                                          "libx264",
                                          "-pix_fmt",
                                          "yuv420p",
                                          "-movflags",
                                          "+faststart",
                                          "file:" + aPath.ToStdString( wxConvUTF8 ) };

        // Writing to an ffmpeg that has exited must fail the export, not kill KiCad.
        m_oldSigpipe = signal( SIGPIPE, SIG_IGN );
        m_pid = spawnFfmpeg( args, &m_fd );

        if( m_pid > 0 )
#endif
        {
            if( aMessage )
                *aMessage = wxString::Format( wxS( "Writing %s" ), aPath );

            return true;
        }

#ifndef _WIN32
        signal( SIGPIPE, m_oldSigpipe );
#endif
    }

    // No ffmpeg: write numbered frames next to the requested file.
    wxFileName dir( aPath );
    dir.SetFullName( wxEmptyString );
    dir.AppendDir( wxFileName( aPath ).GetName() + wxS( "_frames" ) );
    m_pngDir = dir.GetPath();

    // Never mix frames into an older export.
    if( wxFileName::DirExists( m_pngDir ) && wxDir( m_pngDir ).HasFiles() )
    {
        if( aMessage )
            *aMessage = wxString::Format( wxS( "ffmpeg was not found and %s already holds files." ), m_pngDir );

        m_pngDir.clear();
        return false;
    }

    if( !wxFileName::Mkdir( m_pngDir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
    {
        m_pngDir.clear();
        return false;
    }

    if( !wxImage::FindHandler( wxBITMAP_TYPE_PNG ) )
        wxImage::AddHandler( new wxPNGHandler );

    if( aMessage )
    {
        *aMessage = wxString::Format( wxS( "ffmpeg was not found on the PATH or in /opt/homebrew/bin, "
                                           "/usr/local/bin or /opt/local/bin; writing a PNG "
                                           "sequence to %s instead (encode it with: ffmpeg -r %d "
                                           "-i frame_%%06d.png out.mp4)" ),
                                      m_pngDir, aFps );
    }

    return true;
}


bool JOURNAL_VIDEO_WRITER::AddFrame( const wxImage& aImage )
{
    wxCHECK( aImage.GetWidth() == m_width && aImage.GetHeight() == m_height, false );

    size_t bytes = (size_t) m_width * m_height * 3;

#ifdef _WIN32
    if( m_pipe )
    {
        if( fwrite( aImage.GetData(), 1, bytes, m_pipe ) != bytes )
            return false;
    }
#else
    if( m_fd >= 0 )
    {
        const unsigned char* data = aImage.GetData();

        while( bytes > 0 )
        {
            ssize_t written = write( m_fd, data, bytes );

            if( written < 0 && errno == EINTR )
                continue;

            // EPIPE: ffmpeg exited (bad output path, missing encoder, disk full).
            if( written <= 0 )
                return false;

            data += written;
            bytes -= (size_t) written;
        }
    }
#endif
    else if( !m_pngDir.IsEmpty() )
    {
        wxFileName fn( m_pngDir, wxString::Format( wxS( "frame_%06d.png" ), m_frames ) );

        if( !aImage.SaveFile( fn.GetFullPath(), wxBITMAP_TYPE_PNG ) )
            return false;
    }
    else
    {
        return false;
    }

    m_frames++;
    return true;
}


bool JOURNAL_VIDEO_WRITER::Close()
{
    bool ok = true;

#ifdef _WIN32
    if( m_pipe )
        ok = _pclose( m_pipe ) == 0;

    m_pipe = nullptr;
#else
    if( m_fd >= 0 )
        close( m_fd );

    m_fd = -1;

    if( m_pid > 0 )
    {
        ok = waitOk( m_pid );
        signal( SIGPIPE, m_oldSigpipe );
    }

    m_pid = -1;
#endif

    return ok;
}


void DrawJournalOverlay( wxImage& aImage, const wxString& aText )
{
    int w = aImage.GetWidth();
    int h = aImage.GetHeight();

    cairo_surface_t* surface = cairo_image_surface_create( CAIRO_FORMAT_RGB24, w, h );
    unsigned char*   data = cairo_image_surface_get_data( surface );
    int              stride = cairo_image_surface_get_stride( surface );
    unsigned char*   rgb = aImage.GetData();

    cairo_surface_flush( surface );

    for( int y = 0; y < h; ++y )
    {
        uint32_t* row = reinterpret_cast<uint32_t*>( data + y * stride );

        for( int x = 0; x < w; ++x, rgb += 3 )
            row[x] = ( uint32_t( rgb[0] ) << 16 ) | ( uint32_t( rgb[1] ) << 8 ) | rgb[2];
    }

    cairo_surface_mark_dirty( surface );

    cairo_t* cr = cairo_create( surface );
    double   fontSize = std::max( 12.0, h / 40.0 );
    double   pad = fontSize * 0.6;
    double   barHeight = fontSize + 2 * pad;

    cairo_set_source_rgba( cr, 0, 0, 0, 0.6 );
    cairo_rectangle( cr, 0, h - barHeight, w, barHeight );
    cairo_fill( cr );

    cairo_select_font_face( cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL );
    cairo_set_font_size( cr, fontSize );
    cairo_set_source_rgb( cr, 1, 1, 1 );
    cairo_move_to( cr, pad, h - pad - fontSize * 0.15 );
    cairo_show_text( cr, aText.utf8_str() );
    cairo_destroy( cr );

    cairo_surface_flush( surface );
    rgb = aImage.GetData();

    for( int y = 0; y < h; ++y )
    {
        const uint32_t* row = reinterpret_cast<const uint32_t*>( data + y * stride );

        for( int x = 0; x < w; ++x, rgb += 3 )
        {
            rgb[0] = ( row[x] >> 16 ) & 0xFF;
            rgb[1] = ( row[x] >> 8 ) & 0xFF;
            rgb[2] = row[x] & 0xFF;
        }
    }

    cairo_surface_destroy( surface );
}


std::vector<int> JournalShownEvents( const JOURNAL_REPLAYER& aReplayer, int aFrom, int aTo, bool aSkipUndone )
{
    const std::vector<JOURNAL_EVENT>& events = aReplayer.GetEvents();
    std::vector<int>                  shown;
    std::map<int64_t, int>            applied; // commit id: index of the event that last applied it

    for( int ii = aFrom; ii <= aTo; ++ii )
    {
        const JOURNAL_EVENT& event = events[ii];

        shown.push_back( ii );

        if( event.kind == "commit" )
        {
            applied[event.id] = ii;
        }
        else if( event.kind == "redo" )
        {
            applied[event.ref] = ii;
        }
        else if( event.kind == "undo" && aSkipUndone )
        {
            auto it = applied.find( event.ref );

            if( it != applied.end() )
                shown.erase( std::lower_bound( shown.begin(), shown.end(), it->second ), shown.end() );
        }
    }

    return shown;
}


std::vector<std::string> JournalFollowedSheets( JOURNAL_REPLAYER& aReplayer, const std::vector<int>& aEvents )
{
    std::vector<std::string> sheets;
    std::string              current;

    for( int ii : aEvents )
    {
        std::map<std::string, int> counts;

        for( const JOURNAL_REPLAYER::CHANGE& change : aReplayer.RecordedChanges( ii ) )
        {
            if( !change.sheet.empty() )
                counts[change.sheet]++;
        }

        if( !counts.empty() && !counts.count( current ) )
        {
            auto most = std::max_element( counts.begin(), counts.end(),
                                          []( const auto& a, const auto& b )
                                          {
                                              return a.second < b.second;
                                          } );

            if( current.empty() )
                std::fill( sheets.begin(), sheets.end(), most->first );

            current = most->first;
        }

        sheets.push_back( current );
    }

    return sheets;
}


bool ExportJournalVideo( JOURNAL_REPLAYER& aReplayer, JOURNAL_FRAME_SOURCE& aSource,
                         const JOURNAL_VIDEO_OPTIONS& aOptions, const std::function<bool( int, int )>& aProgress,
                         wxString* aMessage )
{
    const std::vector<JOURNAL_EVENT>& events = aReplayer.GetEvents();

    if( events.empty() )
    {
        if( aMessage )
            *aMessage = wxS( "The journal has no events for this editor." );

        return false;
    }

    int last = (int) events.size() - 1;
    int from = std::clamp( aOptions.fromIndex, 0, last );
    int to = aOptions.toIndex < 0 ? last : std::clamp( aOptions.toIndex, from, last );

    const std::vector<int> shown = JournalShownEvents( aReplayer, from, to, aOptions.skipUndone );
    const int              total = (int) shown.size();

    // Which sheet each event shows; one unnamed sheet unless following.
    std::vector<std::string> sheets( total );

    if( aOptions.follow )
        sheets = JournalFollowedSheets( aReplayer, shown );

    // Pass 1: a fixed camera per sheet, covering it at every event that shows it.
    std::map<std::string, BOX2I> framings;

    for( int pos = 0; pos < total; ++pos )
    {
        aSource.BeforeSeek();
        aReplayer.SeekTo( shown[pos] );

        if( aOptions.follow )
            aSource.SetSheet( sheets[pos] );

        BOX2I box = aSource.Extents();

        if( box.GetWidth() > 0 && box.GetHeight() > 0 )
        {
            auto [it, added] = framings.try_emplace( sheets[pos], box );

            if( !added )
                it->second.Merge( box );
        }

        if( aProgress && !aProgress( pos, 2 * total ) )
            return false;
    }

    if( framings.empty() )
    {
        if( aMessage )
            *aMessage = wxS( "Nothing to draw in the selected range." );

        return false;
    }

    // 5% margin
    for( auto& [sheet, box] : framings )
        box.Inflate( std::max( box.GetWidth(), box.GetHeight() ) / 20 );

    // A sheet that is empty whenever it is shown still needs a camera.
    for( const std::string& sheet : sheets )
        framings.try_emplace( sheet, framings.begin()->second );

    JOURNAL_VIDEO_WRITER writer;
    wxString             note;

    if( !writer.Open( aOptions.path, aOptions.width, aOptions.height, aOptions.fps, &note ) )
    {
        if( aMessage )
            *aMessage = wxString::Format( wxS( "Cannot write %s" ), aOptions.path );

        return false;
    }

    // Pass 2: render each event once and hold it for its share of time.
    double carried = 0.0;
    double visit = 0.0; // seconds the current sheet has been on screen
    bool   ok = true;

    for( int pos = 0; pos < total && ok; ++pos )
    {
        const int  ii = shown[pos];
        const bool isLast = pos == total - 1;

        aSource.BeforeSeek();
        aReplayer.SeekTo( ii );

        double seconds = 1.0 / std::max( 0.01, aOptions.eventsPerSecond );

        if( aOptions.realTime )
        {
            seconds = !isLast ? std::clamp( events[shown[pos + 1]].ts - events[ii].ts, 0.0, aOptions.maxGap ) : 1.0;
        }

        if( aOptions.follow )
        {
            const std::string& sheet = sheets[pos];
            bool               leaving = isLast || sheets[pos + 1] != sheet;

            aSource.SetSheet( sheet );
            visit += seconds;

            // Hold a short visit, so the video does not flash from sheet to sheet.
            if( leaving )
            {
                seconds += std::max( 0.0, aOptions.minVisit - visit );
                visit = 0.0;
            }
        }

        carried += seconds * aOptions.fps;
        int frames = (int) std::floor( carried );

        // Faster than one event per frame: skip events until a frame is due (the last always
        // gets one).
        if( frames == 0 && !isLast )
            continue;

        frames = std::max( 1, frames );
        carried = std::max( 0.0, carried - frames );

        std::vector<KIID> changed;

        for( const JOURNAL_ITEM_STATE& state : aReplayer.StatesForEvent( ii ) )
            changed.emplace_back( wxString::FromUTF8( state.kiid ) );

        wxImage frame = aSource.Render( framings.at( sheets[pos] ), changed );

        if( !frame.IsOk() )
        {
            note = wxString::Format( wxS( "event %lld could not be drawn" ), (long long) events[ii].id );
            ok = false;
            break;
        }

        if( aOptions.overlay )
        {
            const JOURNAL_EVENT& event = events[ii];
            wxString             label = wxString::FromUTF8( event.label );

            if( event.kind == "undo" || event.kind == "redo" )
                label = wxString::Format( wxS( "%s: %s" ), event.kind == "undo" ? wxS( "Undo" ) : wxS( "Redo" ),
                                          label );

            wxString sheetName = aSource.SheetName();

            if( !sheetName.IsEmpty() )
                label << wxS( "    " ) << sheetName;

            wxString text = wxString::Format( wxS( "%s    %s    %d / %d" ),
                                              wxDateTime( (time_t) event.ts ).FormatISOCombined( ' ' ), label, ii + 1,
                                              (int) events.size() );

            DrawJournalOverlay( frame, text );
        }

        for( int f = 0; f < frames && ok; ++f )
            ok = writer.AddFrame( frame );

        if( aProgress && !aProgress( total + pos, 2 * total ) )
        {
            writer.Close();
            return false;
        }
    }

    ok = writer.Close() && ok;

    if( aMessage )
    {
        *aMessage = ok ? wxString::Format( wxS( "%s (%d frames)" ), note, writer.GetFrameCount() )
                       : wxString::Format( wxS( "Video export failed: %s" ), note );
    }

    return ok;
}
