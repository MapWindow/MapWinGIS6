// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileLayer.h
 * @brief Declares a provider-independent background raster tile layer.
 *
 * TileLayer selects visible matrix tiles, coordinates asynchronous delivery,
 * and builds backend-neutral display-coordinate texture meshes. It has no
 * dependency on COM, windowing, or graphics APIs.
 */
#pragma once

#include <cstddef>
#include <memory>
#include <optional>

#include "mapwingis/core/Api.h"
#include "mapwingis/map/Viewport.h"
#include "mapwingis/projection/Projection.h"
#include "mapwingis/rendering/TileRenderScene.h"
#include "mapwingis/tiles/TileManager.h"

namespace mwg
{
    struct TileLayerOptions
    {
        TileManagerOptions manager;
        double reprojectionErrorPixels = 0.5;
        int maximumReprojectionDepth = 5;
        std::size_t maximumVisibleTiles = 256;
        /// Optional restriction of the selectable provider matrix levels.
        /// Unset values leave the provider range unrestricted.
        std::optional<int> minimumLevel;
        std::optional<int> maximumLevel;
    };

    /// Reusable asynchronous background tile model for one provider.
    ///
    /// Scene requests and state changes must run on one owner thread. Download
    /// callbacks update retained images on worker threads and wake the host
    /// through a non-throwing callback. Returned scenes remain valid through
    /// retained shared image ownership after the layer cache evicts them.
    class MWG_CORE_API TileLayer
    {
    public:
        using UpdateCallback = bool (*)(void*) noexcept;

        explicit TileLayer(
            TileProvider provider,
            TileLayerOptions options = {},
            std::shared_ptr<TileHttpClient> httpClient = {});
        ~TileLayer();

        TileLayer(const TileLayer&) = delete;
        TileLayer& operator=(const TileLayer&) = delete;

        [[nodiscard]] bool IsVisible() const noexcept;
        bool SetVisible(bool visible) noexcept;

        /// Returns the immutable provider used by this layer.
        [[nodiscard]] const TileProvider& Provider() const noexcept;

        /// Returns the active request, cache, and reprojection configuration.
        [[nodiscard]] const TileLayerOptions& Options() const noexcept;

        /// Reports the matrix level selected by the latest valid Scene call,
        /// or no value while the layer has no drawable viewport selection.
        [[nodiscard]] std::optional<int> SelectedMatrixLevel() const noexcept;

        /// Configures a host wake invoked after a downloaded or decoded image
        /// becomes available. The callback must return promptly and not throw.
        void SetUpdateCallback(UpdateCallback callback, void* context) noexcept;

        /// Selects the display projection's visible tiles and requests missing
        /// images off-thread. The returned snapshot contains only ready images.
        /// Invalid projection regions leave affected tiles out of the scene.
        [[nodiscard]] std::shared_ptr<const rendering::TileRenderScene> Scene(
            const Viewport& viewport,
            const Projection& displayProjection);

        void CancelPending() noexcept;
        void ClearCache();

    private:
        class Impl;
        std::unique_ptr<Impl> _impl;
    };
}
