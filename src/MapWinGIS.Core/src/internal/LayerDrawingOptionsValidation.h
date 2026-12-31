// SPDX-License-Identifier: MPL-2.0

/**
 * @file LayerDrawingOptionsValidation.h
 * @brief Declares shared validation for layer and category drawing options.
 */
#pragma once

#include <limits>

#include "mapwingis/core/Error.h"
#include "mapwingis/rendering/LayerDrawingOptions.h"

namespace mwg::detail
{
    inline void ValidateDrawingOptions(const LayerDrawingOptions& options)
    {
        if (options.outlineWidth < 0 ||
            options.lineWidth < 0 ||
            options.pointDiameter < 1 ||
            options.pointDiameter >= std::numeric_limits<int>::max() ||
            options.pointOutlineWidth < 0)
        {
            throw InvalidArgument("Layer drawing-option dimensions are out of range");
        }
    }
}
