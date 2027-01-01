// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorLayerAccess.h
 * @brief Declares private OGR access for vector definitions and geometries.
 *
 * Gives Core algorithms direct non-owning access to each OGR feature and its
 * geometry without exposing GDAL types through the public VectorLayer API.
 */
#pragma once

#include <functional>

#include <ogrsf_frmts.h>

#include "mapwingis/core/Extent.h"
#include "mapwingis/vector/VectorDataset.h"

namespace mwg::detail
{
    struct VectorLayerAccess final
    {
        /// Compiles an OGR feature query against the complete layer metadata,
        /// including layer-specific FID and string capabilities.
        static OGRErr CompileFeatureQuery(
            const VectorLayer& layer,
            OGRFeatureQuery& query,
            const char* expression);

        /// Returns the exact number of features, including absent geometries.
        /// When extent is supplied, computes and caches exact bounds in the
        /// same traversal. The feature and geometry are non-owning and valid
        /// only during callback invocation. Neither cached result changes
        /// after a failed scan. Attributes are ignored for geometry-only
        /// callbacks unless readAttributes is true.
        static std::int64_t ForEachGeometry(
            const VectorLayer& layer,
            const std::function<void(OGRFeature&, const OGRGeometry&)>& callback,
            Extent* extent = nullptr,
            const Extent* spatialFilter = nullptr,
            bool readAttributes = false);

        /// Whether the source driver can return an extent without scanning
        /// every feature.
        [[nodiscard]] static bool HasFastExtent(const VectorLayer& layer);

        /// Whether MapView can safely reduce feature reads with the layer's
        /// single active geometry field.
        [[nodiscard]] static bool HasFastSpatialFilter(const VectorLayer& layer);
    };
}
