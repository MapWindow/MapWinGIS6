// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileRenderScene.h
 * @brief Declares backend-neutral raster tile render data.
 *
 * Tile scenes contain immutable decoded images and display-coordinate texture
 * meshes. Renderers may cache backend resources by tile key while consumers
 * share the immutable image and mesh represented by each snapshot.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "mapwingis/core/Api.h"
#include "mapwingis/tiles/TileCache.h"

namespace mwg::rendering
{
    struct TileRenderVertex
    {
        double x = 0.0;
        double y = 0.0;
        float u = 0.0F;
        float v = 0.0F;
    };

    struct TileRenderMesh
    {
        std::vector<TileRenderVertex> vertices;
        std::vector<std::uint32_t> indices;
    };

    struct TileRenderItem
    {
        TileKey key;
        std::shared_ptr<const TileImage> image;
        std::shared_ptr<const TileRenderMesh> mesh;
    };

    /// Snapshot of background raster tiles in drawing order.
    struct MWG_CORE_API TileRenderScene
    {
        std::vector<TileRenderItem> tiles;

        [[nodiscard]] bool Empty() const noexcept
        {
            return tiles.empty();
        }
    };
}
