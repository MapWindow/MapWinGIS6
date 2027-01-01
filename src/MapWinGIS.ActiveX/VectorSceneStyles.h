// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorSceneStyles.h
 * @brief Maps vector geometry ranges to resolved drawing styles.
 *
 * The mapping validates Core feature ranges once per render and preserves the
 * legacy uniform-style behavior for scenes that do not contain feature ranges.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "mapwingis/rendering/VectorRenderScene.h"

namespace mwg::activex::detail
{
    struct VectorSceneStyleMap final
    {
        std::vector<std::size_t> polygonStyles;
        std::vector<std::size_t> polylineStyles;
        std::vector<std::size_t> pointStyles;
    };

    class VectorSceneStyleCursor final
    {
    public:
        enum class GeometryKind : int
        {
            Polygon,
            Polyline,
            Point
        };

        VectorSceneStyleCursor(
            const rendering::VectorRenderScene& scene,
            const LayerDrawingOptions& fallbackStyle,
            const GeometryKind kind) noexcept
            : _scene(scene),
              _fallbackStyle(fallbackStyle),
              _kind(kind),
              _geometryCount(
                  kind == GeometryKind::Polygon
                      ? scene.polygons.size()
                      : kind == GeometryKind::Polyline
                          ? scene.polylines.size()
                          : scene.points.size())
        {
        }

        [[nodiscard]] std::optional<std::size_t> Next() noexcept
        {
            if (_scene.features.empty())
            {
                if (_nextGeometry >= _geometryCount)
                {
                    return std::nullopt;
                }
                ++_nextGeometry;
                return 0U;
            }
            while (_featureIndex < _scene.features.size())
            {
                const rendering::FeatureGeometryRanges& feature =
                    _scene.features[_featureIndex];
                const rendering::GeometryRange range = Range(feature);
                if (feature.styleIndex >= _scene.styles.size() ||
                    range.offset > _geometryCount ||
                    range.count > _geometryCount - range.offset)
                {
                    return std::nullopt;
                }
                if (range.count == 0)
                {
                    ++_featureIndex;
                    continue;
                }
                if (_nextGeometry < range.offset ||
                    _nextGeometry >= range.offset + range.count)
                {
                    return std::nullopt;
                }
                const std::size_t result = feature.styleIndex;
                ++_nextGeometry;
                if (_nextGeometry == range.offset + range.count)
                {
                    ++_featureIndex;
                }
                return result;
            }
            return std::nullopt;
        }

        [[nodiscard]] const LayerDrawingOptions& Style(
            const std::size_t index) const noexcept
        {
            return _scene.features.empty()
                ? _fallbackStyle
                : _scene.styles[index];
        }

        [[nodiscard]] bool Complete() const noexcept
        {
            if (_nextGeometry != _geometryCount)
            {
                return false;
            }
            for (std::size_t index = _featureIndex;
                 index < _scene.features.size();
                 ++index)
            {
                const rendering::FeatureGeometryRanges& feature =
                    _scene.features[index];
                const rendering::GeometryRange range = Range(feature);
                if (feature.styleIndex >= _scene.styles.size() ||
                    range.offset != _geometryCount ||
                    range.count != 0)
                {
                    return false;
                }
            }
            return true;
        }

    private:
        [[nodiscard]] rendering::GeometryRange Range(
            const rendering::FeatureGeometryRanges& feature) const noexcept
        {
            return _kind == GeometryKind::Polygon
                ? feature.polygons
                : _kind == GeometryKind::Polyline
                    ? feature.polylines
                    : feature.points;
        }

        const rendering::VectorRenderScene& _scene;
        const LayerDrawingOptions& _fallbackStyle;
        GeometryKind _kind;
        std::size_t _geometryCount = 0;
        std::size_t _featureIndex = 0;
        std::size_t _nextGeometry = 0;
    };

    [[nodiscard]] inline std::optional<VectorSceneStyleMap>
    BuildVectorSceneStyleMap(
        const rendering::VectorRenderScene& scene)
    {
        constexpr std::size_t noStyle =
            std::numeric_limits<std::size_t>::max();
        VectorSceneStyleMap result;
        result.polygonStyles.assign(scene.polygons.size(), noStyle);
        result.polylineStyles.assign(scene.polylines.size(), noStyle);
        result.pointStyles.assign(scene.points.size(), noStyle);

        if (scene.features.empty())
        {
            std::fill(
                result.polygonStyles.begin(),
                result.polygonStyles.end(),
                0U);
            std::fill(
                result.polylineStyles.begin(),
                result.polylineStyles.end(),
                0U);
            std::fill(result.pointStyles.begin(), result.pointStyles.end(), 0U);
            return result;
        }
        if (scene.styles.empty())
        {
            return std::nullopt;
        }

        const auto assignRange =
            [noStyle](
                const rendering::GeometryRange& range,
                const std::size_t style,
                std::vector<std::size_t>& assignments,
                std::size_t& nextOffset)
            {
                if (range.offset != nextOffset ||
                    range.offset > assignments.size() ||
                    range.count > assignments.size() - range.offset)
                {
                    return false;
                }
                for (std::size_t index = range.offset;
                     index < range.offset + range.count;
                     ++index)
                {
                    if (assignments[index] != noStyle)
                    {
                        return false;
                    }
                    assignments[index] = style;
                }
                nextOffset += range.count;
                return true;
            };

        std::size_t nextPolygonOffset = 0;
        std::size_t nextPolylineOffset = 0;
        std::size_t nextPointOffset = 0;
        for (const rendering::FeatureGeometryRanges& feature : scene.features)
        {
            if (feature.styleIndex >= scene.styles.size() ||
                !assignRange(
                    feature.polygons,
                    feature.styleIndex,
                    result.polygonStyles,
                    nextPolygonOffset) ||
                !assignRange(
                    feature.polylines,
                    feature.styleIndex,
                    result.polylineStyles,
                    nextPolylineOffset) ||
                !assignRange(
                    feature.points,
                    feature.styleIndex,
                    result.pointStyles,
                    nextPointOffset))
            {
                return std::nullopt;
            }
        }
        if (std::find(
                result.polygonStyles.begin(),
                result.polygonStyles.end(),
                noStyle) != result.polygonStyles.end() ||
            std::find(
                result.polylineStyles.begin(),
                result.polylineStyles.end(),
                noStyle) != result.polylineStyles.end() ||
            std::find(
                result.pointStyles.begin(),
                result.pointStyles.end(),
                noStyle) != result.pointStyles.end())
        {
            return std::nullopt;
        }
        return result;
    }

    [[nodiscard]] inline std::optional<std::vector<std::uint8_t>>
    BuildPolygonFillRequirements(
        const rendering::VectorRenderScene& scene,
        const LayerDrawingOptions& fallbackStyle)
    {
        const std::optional<VectorSceneStyleMap> styleMap =
            BuildVectorSceneStyleMap(scene);
        if (!styleMap.has_value())
        {
            return std::nullopt;
        }

        std::vector<std::uint8_t> result;
        result.reserve(scene.polygons.size());
        for (const std::size_t styleIndex : styleMap->polygonStyles)
        {
            const LayerDrawingOptions& style = scene.features.empty()
                ? fallbackStyle
                : scene.styles[styleIndex];
            result.push_back(
                style.fillVisible && style.fillTransparency < 255 ? 1U : 0U);
        }
        return result;
    }

    [[nodiscard]] inline bool NeedsFeatureFill(
        const rendering::VectorRenderScene& scene,
        const LayerDrawingOptions& fallbackStyle) noexcept
    {
        if (scene.polygons.empty())
        {
            return false;
        }
        if (scene.features.empty())
        {
            return fallbackStyle.fillVisible &&
                   fallbackStyle.fillTransparency < 255;
        }
        for (const rendering::FeatureGeometryRanges& feature : scene.features)
        {
            if (feature.polygons.count == 0)
            {
                continue;
            }
            if (feature.styleIndex >= scene.styles.size())
            {
                return false;
            }
            const LayerDrawingOptions& style = scene.styles[feature.styleIndex];
            if (style.fillVisible && style.fillTransparency < 255)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] inline bool NeedsFeatureFill(
        const rendering::LayerRenderScene& layer) noexcept
    {
        return layer.scene != nullptr &&
            NeedsFeatureFill(*layer.scene, layer.drawingOptions);
    }
}
