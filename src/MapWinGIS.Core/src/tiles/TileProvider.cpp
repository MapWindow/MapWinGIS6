// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileProvider.cpp
 * @brief Implements tile matrix selection, bounds, visibility, and URL
 *        generation.
 */
#include "mapwingis/tiles/TileProvider.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

#include "mapwingis/core/Error.h"

namespace mwg
{
    class TileProvider::Impl
    {
    public:
        std::string id;
        std::string name;
        std::string urlTemplate;
        std::string userAgent;
        std::string attribution;
        std::string attributionUrl;
        int projectionEpsg = 0;
        TileAddressingScheme addressingScheme = TileAddressingScheme::Xyz;
        std::vector<TileMatrix> matrices;
    };

    namespace
    {
        constexpr double kWebMercatorRadius = 20'037'508.342789244;
        constexpr double kMaximumWebMercatorLatitude = 85.0511287798066;
        constexpr std::uint64_t kMaximumVisibleTiles = 100'000;
        constexpr double kPi = 3.14159265358979323846;

        [[nodiscard]] std::vector<TileMatrix> OpenStreetMapMatrices()
        {
            std::vector<TileMatrix> matrices;
            matrices.reserve(
                static_cast<std::size_t>(TileProvider::kOpenStreetMapMaxLevel -
                                          TileProvider::kOpenStreetMapMinLevel + 1));
            const Extent world{
                -kWebMercatorRadius, -kWebMercatorRadius,
                 kWebMercatorRadius,  kWebMercatorRadius};
            for (int level = TileProvider::kOpenStreetMapMinLevel;
                 level <= TileProvider::kOpenStreetMapMaxLevel;
                 ++level)
            {
                const std::int64_t dimension = std::int64_t{1} << level;
                matrices.push_back({level, 256, 256, dimension, dimension, world});
            }
            return matrices;
        }

        [[nodiscard]] bool IsValidMatrix(const TileMatrix& matrix)
        {
            return matrix.tileWidth > 0 &&
                   matrix.tileHeight > 0 &&
                   matrix.columnCount > 0 &&
                   matrix.rowCount > 0 &&
                   matrix.extent.IsValid() &&
                   matrix.extent.Width() > 0.0 &&
                   matrix.extent.Height() > 0.0;
        }

        [[nodiscard]] std::string ReplaceToken(
            std::string text, const std::string_view token, const std::string_view value)
        {
            for (std::size_t offset = 0;;)
            {
                const std::size_t position = text.find(token, offset);
                if (position == std::string::npos)
                    return text;
                text.replace(position, token.size(), value);
                offset = position + value.size();
            }
        }
    }

    TileProvider::TileProvider(
        std::string id,
        std::string name,
        std::string urlTemplate,
        std::string userAgent,
        std::string attribution,
        std::string attributionUrl,
        const int projectionEpsg,
        const TileAddressingScheme addressingScheme,
        std::vector<TileMatrix> matrices)
        : _impl(std::make_shared<Impl>())
    {
        if (id.empty() || name.empty() || urlTemplate.empty() || userAgent.empty() ||
            projectionEpsg <= 0 || matrices.empty())
        {
            throw InvalidArgument("Tile provider identity, URL, User-Agent, projection, and matrices are required");
        }

        std::set<int> levels;
        for (const TileMatrix& matrix : matrices)
        {
            if (!IsValidMatrix(matrix) || !levels.insert(matrix.level).second)
                throw InvalidArgument("Tile provider matrices must be valid and have unique levels");
            if (matrix.columnCount >
                    std::numeric_limits<std::int64_t>::max() / matrix.tileWidth ||
                matrix.rowCount >
                    std::numeric_limits<std::int64_t>::max() / matrix.tileHeight)
            {
                throw InvalidArgument("Tile provider matrix dimensions are too large");
            }
        }

        auto impl = std::make_shared<Impl>();
        impl->id = std::move(id);
        impl->name = std::move(name);
        impl->urlTemplate = std::move(urlTemplate);
        impl->userAgent = std::move(userAgent);
        impl->attribution = std::move(attribution);
        impl->attributionUrl = std::move(attributionUrl);
        impl->projectionEpsg = projectionEpsg;
        impl->addressingScheme = addressingScheme;
        impl->matrices = std::move(matrices);
        std::sort(
            impl->matrices.begin(), impl->matrices.end(),
            [](const TileMatrix& left, const TileMatrix& right)
            {
                return left.level < right.level;
            });
        _impl = std::move(impl);
    }

    TileProvider::TileProvider(std::shared_ptr<const Impl> impl) noexcept
        : _impl(std::move(impl))
    {
    }

    TileProvider::~TileProvider() = default;
    TileProvider::TileProvider(const TileProvider&) = default;
    TileProvider& TileProvider::operator=(const TileProvider&) = default;
    TileProvider::TileProvider(TileProvider&&) noexcept = default;
    TileProvider& TileProvider::operator=(TileProvider&&) noexcept = default;

    TileProvider TileProvider::OpenStreetMap(const std::string_view userAgent)
    {
        if (userAgent.empty())
            throw InvalidArgument("OpenStreetMap requires an identifiable User-Agent");

        return TileProvider(
            "openstreetmap",
            "OpenStreetMap Standard",
            "https://tile.openstreetmap.org/{z}/{x}/{y}.png",
            std::string(userAgent),
            "\u00A9 OpenStreetMap contributors",
            "https://www.openstreetmap.org/copyright",
            3857,
            TileAddressingScheme::Xyz,
            OpenStreetMapMatrices());
    }

    std::string_view TileProvider::Id() const noexcept { return _impl->id; }
    std::string_view TileProvider::Name() const noexcept { return _impl->name; }
    std::string_view TileProvider::UrlTemplate() const noexcept { return _impl->urlTemplate; }
    std::string_view TileProvider::UserAgent() const noexcept { return _impl->userAgent; }
    std::string_view TileProvider::Attribution() const noexcept { return _impl->attribution; }
    std::string_view TileProvider::AttributionUrl() const noexcept { return _impl->attributionUrl; }
    int TileProvider::ProjectionEpsg() const noexcept { return _impl->projectionEpsg; }
    TileAddressingScheme TileProvider::AddressingScheme() const noexcept
    {
        return _impl->addressingScheme;
    }

    std::vector<TileMatrix> TileProvider::Matrices() const
    {
        return _impl->matrices;
    }

    std::optional<TileMatrix> TileProvider::Matrix(const int level) const
    {
        const auto position = std::lower_bound(
            _impl->matrices.begin(), _impl->matrices.end(), level,
            [](const TileMatrix& matrix, const int wanted)
            {
                return matrix.level < wanted;
            });
        if (position == _impl->matrices.end() || position->level != level)
            return std::nullopt;
        return *position;
    }

    std::optional<int> TileProvider::BestMatrixLevel(const double mapUnitsPerPixel) const
    {
        if (!std::isfinite(mapUnitsPerPixel) || mapUnitsPerPixel <= 0.0)
            return std::nullopt;

        std::optional<int> best;
        double bestResolution = 0.0;
        std::optional<int> coarsest;
        double coarsestResolution = 0.0;
        for (const TileMatrix& matrix : _impl->matrices)
        {
            const double matrixResolution =
                matrix.extent.Width() / static_cast<double>(matrix.columnCount * matrix.tileWidth);
            if (!coarsest || matrixResolution > coarsestResolution)
            {
                coarsest = matrix.level;
                coarsestResolution = matrixResolution;
            }
            if (matrixResolution >= mapUnitsPerPixel &&
                (!best || matrixResolution < bestResolution))
            {
                best = matrix.level;
                bestResolution = matrixResolution;
            }
        }
        return best ? best : coarsest;
    }

    std::optional<TileCoordinate> TileProvider::CoordinateAt(
        const int level, const double x, const double y) const noexcept
    {
        const auto matrix = Matrix(level);
        if (!matrix || !std::isfinite(x) || !std::isfinite(y) ||
            x < matrix->extent.xMin || x > matrix->extent.xMax ||
            y < matrix->extent.yMin || y > matrix->extent.yMax)
        {
            return std::nullopt;
        }

        const double column = (x - matrix->extent.xMin) /
                              matrix->extent.Width() * static_cast<double>(matrix->columnCount);
        const double row = (matrix->extent.yMax - y) /
                           matrix->extent.Height() * static_cast<double>(matrix->rowCount);
        const auto safeColumn = std::min(
            static_cast<std::int64_t>(std::floor(column)), matrix->columnCount - 1);
        const auto safeRow = std::min(
            static_cast<std::int64_t>(std::floor(row)), matrix->rowCount - 1);
        return TileCoordinate{level, safeColumn, safeRow};
    }

    std::optional<TileMapPoint> TileProvider::LonLatToMap(
        const double longitude, const double latitude) const noexcept
    {
        if (_impl->projectionEpsg != 3857 ||
            !std::isfinite(longitude) || !std::isfinite(latitude))
        {
            return std::nullopt;
        }
        const double clampedLongitude = std::clamp(longitude, -180.0, 180.0);
        const double clampedLatitude = std::clamp(
            latitude, -kMaximumWebMercatorLatitude, kMaximumWebMercatorLatitude);
        const double x = std::clamp(
            clampedLongitude * kWebMercatorRadius / 180.0,
            -kWebMercatorRadius, kWebMercatorRadius);
        const double latitudeRadians = clampedLatitude * kPi / 180.0;
        const double projectedY =
            kWebMercatorRadius / kPi * std::log(std::tan(kPi / 4.0 + latitudeRadians / 2.0));
        const double y = std::clamp(
            projectedY, -kWebMercatorRadius, kWebMercatorRadius);
        return TileMapPoint{x, y};
    }

    std::optional<TileCoordinate> TileProvider::CoordinateFromLonLat(
        const int level, const double longitude, const double latitude) const noexcept
    {
        const auto point = LonLatToMap(longitude, latitude);
        if (!point)
            return std::nullopt;
        return CoordinateAt(level, point->x, point->y);
    }

    std::optional<Extent> TileProvider::TileExtent(
        const TileCoordinate& coordinate) const noexcept
    {
        const auto matrix = Matrix(coordinate.matrixLevel);
        if (!matrix ||
            coordinate.column < 0 || coordinate.column >= matrix->columnCount ||
            coordinate.row < 0 || coordinate.row >= matrix->rowCount)
        {
            return std::nullopt;
        }

        const double tileWidth =
            matrix->extent.Width() / static_cast<double>(matrix->columnCount);
        const double tileHeight =
            matrix->extent.Height() / static_cast<double>(matrix->rowCount);
        const double xMin =
            matrix->extent.xMin + static_cast<double>(coordinate.column) * tileWidth;
        const double yMax =
            matrix->extent.yMax - static_cast<double>(coordinate.row) * tileHeight;
        return Extent{xMin, yMax - tileHeight, xMin + tileWidth, yMax};
    }

    std::vector<TileCoordinate> TileProvider::VisibleCoordinates(
        const int level, const Extent& extent) const
    {
        const auto matrix = Matrix(level);
        if (!matrix || !extent.IsValid())
            return {};

        const double xMin = std::max(extent.xMin, matrix->extent.xMin);
        const double yMin = std::max(extent.yMin, matrix->extent.yMin);
        const double xMax = std::min(extent.xMax, matrix->extent.xMax);
        const double yMax = std::min(extent.yMax, matrix->extent.yMax);
        if (xMin >= xMax || yMin >= yMax)
            return {};

        auto topLeft = CoordinateAt(
            level,
            std::nextafter(xMin, xMax),
            std::nextafter(yMax, yMin));
        auto bottomRight = CoordinateAt(
            level,
            std::nextafter(xMax, xMin),
            std::nextafter(yMin, yMax));
        if (!topLeft || !bottomRight)
            return {};
        while (topLeft->column < matrix->columnCount - 1)
        {
            const auto edgeTile = TileExtent(*topLeft);
            const double tolerance =
                16.0 * std::numeric_limits<double>::epsilon() *
                std::max({1.0, std::abs(xMin),
                          std::abs(edgeTile ? edgeTile->xMax : xMin)});
            if (!edgeTile ||
                std::abs(edgeTile->xMax - xMin) > tolerance)
                break;
            ++topLeft->column;
        }
        while (topLeft->row < matrix->rowCount - 1)
        {
            const auto edgeTile = TileExtent(*topLeft);
            const double tolerance =
                16.0 * std::numeric_limits<double>::epsilon() *
                std::max({1.0, std::abs(yMax),
                          std::abs(edgeTile ? edgeTile->yMin : yMax)});
            if (!edgeTile ||
                std::abs(edgeTile->yMin - yMax) > tolerance)
                break;
            ++topLeft->row;
        }
        while (bottomRight->column > 0)
        {
            TileCoordinate previous = *bottomRight;
            --previous.column;
            const auto previousExtent = TileExtent(previous);
            const double tolerance =
                16.0 * std::numeric_limits<double>::epsilon() *
                std::max({1.0, std::abs(xMax),
                          std::abs(previousExtent ? previousExtent->xMax : xMax)});
            if (!previousExtent ||
                std::abs(previousExtent->xMax - xMax) > tolerance)
                break;
            --bottomRight->column;
        }
        while (bottomRight->row > 0)
        {
            TileCoordinate previous = *bottomRight;
            --previous.row;
            const auto previousExtent = TileExtent(previous);
            const double tolerance =
                16.0 * std::numeric_limits<double>::epsilon() *
                std::max({1.0, std::abs(yMin),
                          std::abs(previousExtent ? previousExtent->yMin : yMin)});
            if (!previousExtent ||
                std::abs(previousExtent->yMin - yMin) > tolerance)
                break;
            --bottomRight->row;
        }

        const auto columnCount = bottomRight->column - topLeft->column + 1;
        const auto rowCount = bottomRight->row - topLeft->row + 1;
        if (columnCount <= 0 || rowCount <= 0)
            throw InvalidArgument("Visible tile range is invalid");
        if (static_cast<std::uint64_t>(columnCount) >
                static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()) /
                    static_cast<std::uint64_t>(rowCount))
        {
            throw InvalidArgument("Visible tile range is too large");
        }
        const auto tileCount =
            static_cast<std::uint64_t>(columnCount) *
            static_cast<std::uint64_t>(rowCount);
        if (tileCount > kMaximumVisibleTiles)
            throw InvalidArgument("Visible tile range is too large");

        std::vector<TileCoordinate> coordinates;
        coordinates.reserve(static_cast<std::size_t>(tileCount));
        for (std::int64_t row = topLeft->row; row <= bottomRight->row; ++row)
        {
            for (std::int64_t column = topLeft->column;
                 column <= bottomRight->column;
                 ++column)
            {
                coordinates.push_back({level, column, row});
            }
        }
        return coordinates;
    }

    std::string TileProvider::BuildUrl(const TileCoordinate& coordinate) const
    {
        const auto matrix = Matrix(coordinate.matrixLevel);
        if (!matrix || !TileExtent(coordinate))
            throw InvalidArgument("Tile coordinate is outside the provider matrix");

        const std::int64_t urlRow =
            _impl->addressingScheme == TileAddressingScheme::Tms
                ? matrix->rowCount - coordinate.row - 1
                : coordinate.row;

        std::string url(_impl->urlTemplate);
        url = ReplaceToken(url, "{z}", std::to_string(coordinate.matrixLevel));
        url = ReplaceToken(url, "{x}", std::to_string(coordinate.column));
        url = ReplaceToken(url, "{y}", std::to_string(urlRow));
        if (url.find("{z}") != std::string::npos ||
            url.find("{x}") != std::string::npos ||
            url.find("{y}") != std::string::npos)
        {
            throw CoreError("Tile URL template was not expanded");
        }
        return url;
    }
}
