// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorRenderBackend.h
 * @brief Defines the internal backend contract for vector scene drawing.
 *
 * Backends consume owned Core map render scenes and draw them through a Core
 * viewport into a Windows device context, without accessing maps, datasets,
 * or COM interfaces and without keeping view state of their own.
 */
#pragma once

#include <Windows.h>

#include <cstdint>
#include <optional>

#include "mapwingis/map/Viewport.h"
#include "mapwingis/rendering/MapRenderScene.h"

namespace mwg::activex
{
    enum class VectorRenderBackendKind : int
    {
        OpenGL,
        Gdi
    };

    enum class VectorRenderBackendPreference : int
    {
        Automatic,
        OpenGL,
        Gdi
    };

    enum class VectorRenderMode : int
    {
        /// Draw polygon fills and outlines plus polylines and points.
        Fill,
        /// Draw source polygon boundaries, polylines, and points without
        /// polygon fills.
        Outline
    };

    /// Backend-internal point symbol styling. The diameter and outline width
    /// are measured in device pixels and do not change with map scale.
    struct PointSymbolStyle
    {
        bool visible = true;
        int diameter = 6;
        COLORREF fillColor = RGB(61, 122, 169);
        COLORREF outlineColor = RGB(24, 58, 82);
        int outlineWidth = 1;
        std::uint8_t fillTransparency = 0;
        std::uint8_t outlineTransparency = 0;
    };

    /// Resolves an explicit point-style override or falls back to layer options.
    [[nodiscard]] inline PointSymbolStyle ResolvePointStyle(
        const LayerDrawingOptions& options,
        const std::optional<PointSymbolStyle>& overrideStyle) noexcept
    {
        if (overrideStyle.has_value())
        {
            return *overrideStyle;
        }
        return {
            options.pointVisible,
            options.pointDiameter,
            RGB(
                options.fillColor.red,
                options.fillColor.green,
                options.fillColor.blue),
            RGB(
                options.outlineColor.red,
                options.outlineColor.green,
                options.outlineColor.blue),
            options.pointOutlineWidth,
            options.fillTransparency,
            options.outlineTransparency};
    }

    class IVectorRenderBackend
    {
    public:
        virtual ~IVectorRenderBackend() = default;

        /// Draws all scene layers, bottom first, through the same viewport.
        /// bounds is the device rectangle of the viewport; its size must
        /// equal the viewport size, and the viewport must be valid.
        /// Returns S_FALSE when the backend cannot render this scene or target.
        /// A present pointStyle replaces the complete layer point style;
        /// absence uses each layer's drawing options.
        /// When retainStagingBuffer is false, temporary rendering resources
        /// must not replace retained screen buffers.
        [[nodiscard]] virtual HRESULT Draw(
            HDC deviceContext,
            const RECT& bounds,
            const rendering::MapRenderScene& scene,
            const Viewport& viewport,
            bool retainStagingBuffer = true,
            VectorRenderMode renderMode = VectorRenderMode::Fill,
            const std::optional<PointSymbolStyle>& pointStyle =
                std::nullopt) noexcept = 0;
    };

    /// True when bounds has the viewport's size and the viewport is valid.
    [[nodiscard]] inline bool MatchesViewport(const RECT& bounds, const Viewport& viewport) noexcept
    {
        return viewport.IsValid() &&
            static_cast<long long>(bounds.right) - bounds.left == viewport.Width() &&
            static_cast<long long>(bounds.bottom) - bounds.top == viewport.Height();
    }
}
