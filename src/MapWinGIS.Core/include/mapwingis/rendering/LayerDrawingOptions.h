// SPDX-License-Identifier: MPL-2.0

/**
 * @file LayerDrawingOptions.h
 * @brief Declares backend-neutral colors and symbol dimensions for map layers.
 *
 * Transparency values use the MapWinGIS convention: 0 is opaque and 255 is
 * fully transparent. A MapLayer owns one stable options snapshot.
 */
#pragma once

#include <compare>
#include <cstdint>

namespace mwg
{
    /// One sRGB color without alpha.
    struct RgbColor
    {
        std::uint8_t red = 0;
        std::uint8_t green = 0;
        std::uint8_t blue = 0;

        friend constexpr auto operator<=>(const RgbColor&, const RgbColor&) noexcept =
            default;
    };

    /// Drawing options shared by the Core render scene and presentation clients.
    struct LayerDrawingOptions
    {
        RgbColor fillColor{61, 122, 169};
        std::uint8_t fillTransparency = 0;
        bool fillVisible = true;

        RgbColor outlineColor{24, 58, 82};
        std::uint8_t outlineTransparency = 0;
        int outlineWidth = 1;
        bool outlineVisible = true;

        int lineWidth = 1;
        bool lineVisible = true;

        int pointDiameter = 6;
        int pointOutlineWidth = 1;
        bool pointVisible = true;

        friend constexpr auto operator<=>(
            const LayerDrawingOptions&,
            const LayerDrawingOptions&) noexcept = default;
    };
}
