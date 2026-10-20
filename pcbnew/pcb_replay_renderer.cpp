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

#include <pcb_replay_renderer.h>

#include <board.h>
#include <gal/cairo/cairo_print.h>
#include <gal/gal_display_options.h>
#include <lset.h>
#include <pcb_draw_panel_gal.h>
#include <pcb_journal_applier.h>
#include <pcb_painter.h>
#include <pcb_view.h>
#include <pcbnew_settings.h>
#include <pgm_base.h>
#include <settings/color_settings.h>
#include <settings/settings_manager.h>
#include <view/view.h>


PCB_REPLAY_RENDERER::PCB_REPLAY_RENDERER( PCB_JOURNAL_APPLIER& aApplier, int aWidth, int aHeight ) :
        m_applier( aApplier ),
        m_width( aWidth ),
        m_height( aHeight )
{
}


BOX2I PCB_REPLAY_RENDERER::BoardExtents( BOARD* aBoard )
{
    BOX2I box = aBoard->GetBoardEdgesBoundingBox();

    if( box.GetWidth() <= 0 || box.GetHeight() <= 0 )
        box = aBoard->ComputeBoundingBox( false, false );

    return box;
}


BOX2I PCB_REPLAY_RENDERER::Extents()
{
    return BoardExtents( m_applier.GetBoard() );
}


wxImage PCB_REPLAY_RENDERER::Render( const BOX2I& aFraming, const std::vector<KIID>& aHighlight )
{
    if( m_refillZones )
        m_applier.RefillZones();

    return RenderBoard( m_applier.GetBoard(), aFraming, m_width, m_height, m_colors, aHighlight );
}


wxImage PCB_REPLAY_RENDERER::RenderBoard( BOARD* aBoard, const BOX2I& aFraming, int aWidth, int aHeight,
                                          COLOR_SETTINGS* aColors, const std::vector<KIID>& aHighlight )
{
    wxImage image( aWidth, aHeight, false );
    image.SetAlpha();

    if( aFraming.GetWidth() <= 0 || aFraming.GetHeight() <= 0 )
        return wxImage();

    // Pixels per inch that fit the framing box into the image.
    const double nmPerInch = 25.4e6;
    double       ppi =
            std::min( aWidth / ( aFraming.GetWidth() / nmPerInch ), aHeight / ( aFraming.GetHeight() / nmPerInch ) );
    VECTOR2D pageSizeIn( aWidth / ppi, aHeight / ppi );

    if( !aColors )
    {
        PCBNEW_SETTINGS* cfg = GetAppSettings<PCBNEW_SETTINGS>( "pcbnew" );
        aColors = ::GetColorSettings( cfg ? cfg->m_ColorTheme : DEFAULT_THEME );
    }

    std::vector<BOARD_ITEM*> brightened;

    for( const KIID& id : aHighlight )
    {
        if( BOARD_ITEM* item = aBoard->ResolveItem( id, true ) )
        {
            item->SetBrightened();
            brightened.push_back( item );
        }
    }

    {
        KIGFX::GAL_DISPLAY_OPTIONS options;
        options.antialiasing_mode = KIGFX::GAL_ANTIALIASING_MODE::AA_HIGHQUALITY;

        std::unique_ptr<KIGFX::CAIRO_PRINT_GAL> gal = KIGFX::CAIRO_PRINT_GAL::Create( options, &image, ppi );
        KIGFX::PCB_PAINTER                      painter( gal.get(), FRAME_PCB_EDITOR );
        KIGFX::PCB_VIEW                         view;

        view.SetGAL( gal.get() );
        view.SetPainter( &painter );
        view.SetScaleLimits( 10e9, 0.0001 );
        view.SetScale( 1.0 );

        // 1 nm in inches, as for printing
        gal->SetWorldUnitLength( 0.001 / pcbIUScale.IU_PER_MM / 0.0254 );
        gal->SetSheetSize( pageSizeIn );
        gal->SetNativePaperSize( pageSizeIn, gal->GetPrintCtx()->HasNativeLandscapeRotation() );

        KIGFX::PCB_RENDER_SETTINGS* settings = painter.GetSettings();
        settings->LoadColors( aColors );

        PCB_DRAW_PANEL_GAL::SetDefaultLayerOrder( &view );

        for( int ii = 0; ii < KIGFX::VIEW::VIEW_MAX_LAYERS; ++ii )
        {
            view.SetLayerVisible( ii, false );
            view.SetLayerTarget( ii, KIGFX::TARGET_NONCACHED );
        }

        // Same layer set the board editor shows by default, without UI-only layers
        for( PCB_LAYER_ID layer : aBoard->GetEnabledLayers() )
        {
            view.SetLayerVisible( PCBNEW_LAYER_ID_START + layer, true );
            view.SetLayerVisible( LAYER_ZONE_START + layer, true );
            view.SetLayerVisible( LAYER_PAD_COPPER_START + layer, true );
            view.SetLayerVisible( LAYER_VIA_COPPER_START + layer, true );
        }

        for( int layer :
             { LAYER_FP_TEXT, LAYER_FP_VALUES, LAYER_FP_REFERENCES, LAYER_FOOTPRINTS_FR, LAYER_FOOTPRINTS_BK,
               LAYER_TRACKS, LAYER_VIAS, LAYER_VIA_THROUGH, LAYER_VIA_MICROVIA, LAYER_VIA_BLIND, LAYER_VIA_BURIED,
               LAYER_ZONES, LAYER_FILLED_SHAPES, LAYER_PADS, LAYER_PAD_PLATEDHOLES, LAYER_NON_PLATEDHOLES,
               LAYER_VIA_HOLES, LAYER_PAD_HOLEWALLS, LAYER_VIA_HOLEWALLS } )
        {
            view.SetLayerVisible( layer, true );
        }

        for( BOARD_ITEM* item : aBoard->GetItemSet() )
        {
            if( item->Type() != PCB_MARKER_T )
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

    for( BOARD_ITEM* item : brightened )
        item->ClearBrightened();

    // The surface is opaque; video encoders take RGB only.
    image.ClearAlpha();
    return image;
}
