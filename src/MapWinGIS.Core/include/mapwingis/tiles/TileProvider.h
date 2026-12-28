// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileProvider.h
 * @brief Declares provider metadata and tile-matrix coordinate types.
 *
 * The provider model separates service configuration from tile addressing and
 * supports XYZ and TMS row numbering without tying future services to Web
 * Mercator.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mapwingis/core/Api.h"
#include "mapwingis/core/Extent.h"
#include "mapwingis/projection/Projection.h"

namespace mwg
{
    enum class TileAddressingScheme : int
    {
        Xyz,
        Tms
    };

    struct TileCoordinate
    {
        int matrixLevel = 0;
        std::int64_t column = 0;
        std::int64_t row = 0;

        [[nodiscard]] bool operator==(const TileCoordinate&) const noexcept = default;
    };

    struct TileMatrix
    {
        int level = 0;
        int tileWidth = 256;
        int tileHeight = 256;
        std::int64_t columnCount = 0;
        std::int64_t rowCount = 0;
        Extent extent;
    };

    struct TileMapPoint
    {
        double x = 0.0;
        double y = 0.0;
    };

    /// Immutable raster tile provider configuration.
    ///
    /// Coordinates accepted by this API always use top-origin matrix rows.
    /// BuildUrl performs the XYZ/TMS row conversion required by the provider.
    /// The type is safe to share between threads after construction.
    class MWG_CORE_API TileProvider
    {
    public:
        static constexpr int kOpenStreetMapMinLevel = 0;
        static constexpr int kOpenStreetMapMaxLevel = 19;

        TileProvider(
            std::string id,
            std::string name,
            std::string urlTemplate,
            std::string userAgent,
            std::string attribution,
            std::string attributionUrl,
            int projectionEpsg,
            TileAddressingScheme addressingScheme,
            std::vector<TileMatrix> matrices);
        ~TileProvider();

        TileProvider(const TileProvider&);
        TileProvider& operator=(const TileProvider&);
        TileProvider(TileProvider&&) noexcept;
        TileProvider& operator=(TileProvider&&) noexcept;

        [[nodiscard]] static TileProvider OpenStreetMap(std::string_view userAgent);

        /// Builds a provider with square power-of-two Web Mercator matrices
        /// for levels minLevel..maxLevel in EPSG:3857. The same URL template
        /// rules as the constructor apply; rows follow the addressing scheme.
        /// \throws InvalidArgument when the level range is empty or a
        /// required string is empty.
        [[nodiscard]] static TileProvider WebMercator(
            std::string id,
            std::string name,
            std::string urlTemplate,
            std::string userAgent,
            std::string attribution,
            std::string attributionUrl,
            TileAddressingScheme addressingScheme,
            int minLevel,
            int maxLevel);

        [[nodiscard]] std::string_view Id() const noexcept;
        [[nodiscard]] std::string_view Name() const noexcept;
        [[nodiscard]] std::string_view UrlTemplate() const noexcept;
        [[nodiscard]] std::string_view UserAgent() const noexcept;
        [[nodiscard]] std::string_view Attribution() const noexcept;
        [[nodiscard]] std::string_view AttributionUrl() const noexcept;
        [[nodiscard]] int ProjectionEpsg() const noexcept;
        [[nodiscard]] TileAddressingScheme AddressingScheme() const noexcept;
        [[nodiscard]] std::vector<TileMatrix> Matrices() const;

        [[nodiscard]] std::optional<TileMatrix> Matrix(int level) const;
        /// Selects the nearest non-oversampled level, restricted to
        /// [minimumLevel, maximumLevel] when given. Falls back to the
        /// coarsest level inside the restriction.
        [[nodiscard]] std::optional<int> BestMatrixLevel(
            double mapUnitsPerPixel,
            std::optional<int> minimumLevel = {},
            std::optional<int> maximumLevel = {}) const;
        [[nodiscard]] std::optional<TileCoordinate> CoordinateAt(
            int level, double x, double y) const noexcept;
        /// Maps geographic degrees to provider map units. EPSG:3857 uses the
        /// closed-form Web Mercator formulas; other projections use a GDAL
        /// geographic-to-provider transform created on first use. Longitudes
        /// are normalized to the matrix x-range by the caller's wrap policy;
        /// here they are only required to be finite. Returns no value when
        /// the projection is unavailable or the transform fails.
        [[nodiscard]] std::optional<TileMapPoint> LonLatToMap(
            double longitude, double latitude) const noexcept;
        [[nodiscard]] std::optional<TileCoordinate> CoordinateFromLonLat(
            int level, double longitude, double latitude) const noexcept;
        [[nodiscard]] std::optional<Extent> TileExtent(
            const TileCoordinate& coordinate) const noexcept;
        /// Selects the matrix tiles intersecting an extent in provider map
        /// units. An extent that does not intersect the matrix is shifted by
        /// whole matrix widths first, so views crossing the antimeridian of
        /// a global matrix still resolve to tiles. Tiles are reported once;
        /// no duplicate wrapped copies are produced.
        [[nodiscard]] std::vector<TileCoordinate> VisibleCoordinates(
            int level, const Extent& extent) const;
        [[nodiscard]] std::string BuildUrl(const TileCoordinate& coordinate) const;

    private:
        class Impl;
        explicit TileProvider(std::shared_ptr<const Impl> impl) noexcept;
        std::shared_ptr<const Impl> _impl;
    };
}
