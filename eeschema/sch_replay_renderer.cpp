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

#include <sch_replay_renderer.h>

#include <core/kicad_algo.h>
#include <eeschema_settings.h>
#include <gal/cairo/cairo_print.h>
#include <gal/gal_display_options.h>
#include <pgm_base.h>
#include <sch_edit_journal.h>
#include <sch_journal_applier.h>
#include <sch_painter.h>
#include <sch_screen.h>
#include <sch_sheet.h>
#include <sch_sheet_path.h>
#include <sch_view.h>
#include <schematic.h>
#include <settings/color_settings.h>
#include <settings/settings_manager.h>
#include <view/view.h>
#include <zoom_defines.h>


SCH_REPLAY_RENDERER::SCH_REPLAY_RENDERER( SCH_JOURNAL_APPLIER& aApplier, const std::string& aSheetKey, int aWidth,
                                          int aHeight ) :
        m_applier( aApplier ),
        m_sheetKey( aSheetKey ),
        m_width( aWidth ),
        m_height( aHeight )
{
}


SCH_SCREEN* SCH_REPLAY_RENDERER::screen() const
{
    SCHEMATIC* schematic = m_applier.GetSchematic();

    if( !schematic )
        return nullptr;

    if( m_sheetKey.empty() || m_sheetKey == "/" )
        return schematic->RootScreen();

    return m_applier.FindScreen( m_sheetKey );
}


BOX2I SCH_REPLAY_RENDERER::ScreenExtents( SCH_SCREEN* aScreen )
{
    BOX2I box;
    bool  first = true;

    for( SCH_ITEM* item : aScreen->Items() )
    {
        if( item->Type() == SCH_MARKER_T )
            continue;

        if( first )
            box = item->GetBoundingBox();
        else
            box.Merge( item->GetBoundingBox() );

        first = false;
    }

    return box;
}


BOX2I SCH_REPLAY_RENDERER::Extents()
{
    SCH_SCREEN* s = screen();
    return s ? ScreenExtents( s ) : BOX2I();
}


wxString SCH_REPLAY_RENDERER::SheetName()
{
    SCHEMATIC*  schematic = m_applier.GetSchematic();
    SCH_SCREEN* s = screen();
    wxString    file = wxString::FromUTF8( m_sheetKey );

    if( !schematic || !s )
        return file;

    file = wxString::FromUTF8( SCH_EDIT_JOURNAL::ScreenKey( s, *schematic ) );

    // A sheet file used several times goes by its first name in the hierarchy.
    for( const SCH_SHEET_PATH& path : schematic->Hierarchy() )
    {
        if( path.LastScreen() != s )
            continue;

        wxString name = path.Last()->GetName();

        if( s == schematic->RootScreen() )
            name = _( "Root" );

        if( !name.IsEmpty() )
            return wxString::Format( wxS( "%s (%s)" ), name, file );
    }

    return file;
}


wxImage SCH_REPLAY_RENDERER::Render( const BOX2I& aFraming, const std::vector<KIID>& aHighlight )
{
    SCHEMATIC* schematic = m_applier.GetSchematic();

    if( !schematic )
        return wxImage();

    // The sheet may not exist at this event (added later, or deleted): show it empty.
    SCH_SCREEN  empty( schematic );
    SCH_SCREEN* s = screen();

    return RenderScreen( *schematic, s ? s : &empty, aFraming, m_width, m_height, nullptr, aHighlight );
}


wxImage SCH_REPLAY_RENDERER::RenderScreen( SCHEMATIC& aSchematic, SCH_SCREEN* aScreen, const BOX2I& aFraming,
                                           int aWidth, int aHeight, COLOR_SETTINGS* aColors,
                                           const std::vector<KIID>& aHighlight )
{
    if( aFraming.GetWidth() <= 0 || aFraming.GetHeight() <= 0 )
        return wxImage();

    wxImage image( aWidth, aHeight, false );
    image.SetAlpha();

    double ppi = std::min( aWidth / schIUScale.IUTomm( aFraming.GetWidth() ),
                           aHeight / schIUScale.IUTomm( aFraming.GetHeight() ) )
                 * 25.4;

    VECTOR2D pageSizeIn( aWidth / ppi, aHeight / ppi );

    if( !aColors )
    {
        EESCHEMA_SETTINGS* cfg = GetAppSettings<EESCHEMA_SETTINGS>( "eeschema" );
        aColors = ::GetColorSettings( cfg ? cfg->m_ColorTheme : DEFAULT_THEME );
    }

    std::vector<SCH_ITEM*> brightened;

    for( SCH_ITEM* item : aScreen->Items() )
    {
        if( alg::contains( aHighlight, item->m_Uuid ) )
        {
            item->SetBrightened();
            brightened.push_back( item );
        }
    }

    {
        KIGFX::GAL_DISPLAY_OPTIONS options;
        options.antialiasing_mode = KIGFX::GAL_ANTIALIASING_MODE::AA_HIGHQUALITY;

        std::unique_ptr<KIGFX::CAIRO_PRINT_GAL> gal = KIGFX::CAIRO_PRINT_GAL::Create( options, &image, ppi );
        KIGFX::SCH_PAINTER                      painter( gal.get() );
        KIGFX::VIEW                             view;

        painter.SetSchematic( &aSchematic );
        view.SetGAL( gal.get() );
        view.SetPainter( &painter );
        view.SetScaleLimits( ZOOM_MAX_LIMIT_EESCHEMA, ZOOM_MIN_LIMIT_EESCHEMA );
        view.SetScale( 1.0 );

        gal->SetWorldUnitLength( SCH_WORLD_UNIT );
        gal->SetSheetSize( pageSizeIn );
        gal->SetNativePaperSize( pageSizeIn, gal->GetPrintCtx()->HasNativeLandscapeRotation() );

        SCH_RENDER_SETTINGS* settings = painter.GetSettings();
        settings->LoadColors( aColors );
        settings->m_ShowPinsElectricalType = false;

        for( int ii = 0; ii < KIGFX::VIEW::VIEW_MAX_LAYERS; ++ii )
        {
            view.SetLayerVisible( ii, true );
            view.SetLayerTarget( ii, KIGFX::TARGET_NONCACHED );
        }

        view.SetLayerVisible( LAYER_DRAWINGSHEET, false );
        view.SetLayerVisible( LAYER_SELECTION_SHADOWS, false );

        for( SCH_ITEM* item : aScreen->Items() )
        {
            if( item->Type() != SCH_MARKER_T )
                view.Add( item );
        }

        view.SetCenter( aFraming.Centre() );
        view.UseDrawPriority( true );

        gal->SetClearColor( settings->GetBackgroundColor().WithAlpha( 1.0 ) );
        gal->ClearScreen();

        {
            KIGFX::GAL_DRAWING_CONTEXT ctx( gal.get() );
            view.Redraw();
        }

        view.Clear();
    }

    for( SCH_ITEM* item : brightened )
        item->ClearBrightened();

    image.ClearAlpha();
    return image;
}
