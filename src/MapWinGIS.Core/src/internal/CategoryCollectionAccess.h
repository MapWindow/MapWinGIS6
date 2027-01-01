// SPDX-License-Identifier: MPL-2.0

/**
 * @file CategoryCollectionAccess.h
 * @brief Declares private category construction and feature-resolution access.
 *
 * Keeps OGR feature types out of the public category API while allowing Core
 * scene code to resolve a category for one feature in collection priority order.
 */
#pragma once

#include <memory>

#include <ogrsf_frmts.h>

#include "mapwingis/core/Api.h"
#include "mapwingis/symbology/Category.h"

namespace mwg
{
    class VectorLayer;

    namespace detail
    {
        struct MWG_CORE_API CategoryCollectionAccess final
        {
            [[nodiscard]] static std::unique_ptr<CategoryCollection> Create(
                const VectorLayer& source);

            /// First enabled category matching feature, or nullptr when none
            /// matches. The feature must conform to the collection's source
            /// layer definition.
            [[nodiscard]] static const Category* Resolve(
                const CategoryCollection& categories,
                OGRFeature& feature);
        };
    }
}
