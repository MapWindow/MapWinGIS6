// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorRenderSceneBuilder.h
 * @brief Declares private scene building shared by layer and map scenes.
 *
 * Shares vector geometry preparation, feature style resolution, and
 * per-layer failure classification between standalone map snapshots and
 * the map view's scene cache.
 */
#pragma once

#include <variant>

#include "mapwingis/rendering/MapRenderScene.h"

namespace mwg
{
    class CategoryCollection;
}

namespace mwg::rendering::detail
{
    using LayerScene = std::variant<LayerRenderScene, SkippedLayer>;

    /// Builds drawable geometry or a skip diagnostic for one map layer.
    /// Explicit display projections transform coordinates and extents before
    /// the immutable scene is returned.
    /// Allocation failures and non-standard exceptions propagate.
    [[nodiscard]] LayerScene BuildLayerRenderScene(
        const MapLayer& layer,
        const VectorRenderSceneOptions& options = {});

    /// Copies supported geometry from a layer into scene data. Unlike
    /// CreateVectorRenderScene, a layer without supported geometry returns an
    /// empty scene instead of an error.
    /// \throws CoreError when the layer's geometry cannot be converted.
    [[nodiscard]] VectorRenderScene BuildVectorRenderScene(
        const VectorLayer& layer,
        const VectorRenderSceneOptions& options = {});

    /// Builds a scene with the layer default style and category priority
    /// table. The category collection and feature expressions remain private
    /// to the builder and are evaluated before each OGR feature is released.
    [[nodiscard]] VectorRenderScene BuildVectorRenderScene(
        const VectorLayer& layer,
        const VectorRenderSceneOptions& options,
        const LayerDrawingOptions& defaultDrawingOptions,
        const CategoryCollection* categories);

    /// Rejects programmer errors in scene options before per-layer failures
    /// can convert them into skipped-layer diagnostics.
    void ValidateVectorRenderSceneOptions(const VectorRenderSceneOptions& options);
}
