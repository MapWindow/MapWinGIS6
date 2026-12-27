// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileProvider.cpp
 * @brief Implements tile matrix selection, bounds, visibility, and URL
 *        generation.
 */
#include "mapwingis/tiles/TileProvider.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>

#include <windows.h>
#include <winhttp.h>

#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"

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

        /// Geographic-to-provider transform for non-3857 projections,
        /// created on first use. mutable: Impl is held as shared_ptr<const>
        /// and the type stays logically immutable after construction.
        mutable std::mutex geoTransformMutex;
        mutable std::optional<ProjectionTransform> geoTransform;
        mutable bool geoTransformFailed = false;
    };

    namespace
    {
        constexpr double kWebMercatorRadius = 20'037'508.342789244;
        constexpr double kMaximumWebMercatorLatitude = 85.0511287798066;
        constexpr std::uint64_t kMaximumVisibleTiles = 100'000;
        constexpr double kPi = 3.14159265358979323846;

        [[nodiscard]] std::wstring ToWideUrl(const std::string_view url)
        {
            if (url.size() >
                static_cast<std::size_t>(std::numeric_limits<int>::max()))
            {
                throw InvalidArgument("Tile URL is too long");
            }
            const int length = MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, url.data(),
                static_cast<int>(url.size()), nullptr, 0);
            if (length <= 0)
                throw InvalidArgument("Tile URL is not valid UTF-8");
            std::wstring result(static_cast<std::size_t>(length), L'\0');
            if (MultiByteToWideChar(
                    CP_UTF8, MB_ERR_INVALID_CHARS, url.data(),
                    static_cast<int>(url.size()), result.data(), length) != length)
            {
                throw InvalidArgument("Tile URL is not valid UTF-8");
            }
            return result;
        }

        void ValidateHttpUrl(const std::string_view url)
        {
            if (url.empty() ||
                std::any_of(
                    url.begin(), url.end(),
                    [](const unsigned char character)
                    {
                        return character <= 0x20 || character == 0x7f;
                    }))
            {
                throw InvalidArgument(
                    "Tile URL must not be empty or contain spaces or control characters");
            }

            const std::size_t schemeEnd = url.find("://");
            if (schemeEnd == std::string_view::npos)
                throw InvalidArgument("Tile URL must use HTTP or HTTPS");
            const std::size_t authorityStart = schemeEnd + 3;
            const std::size_t authorityEnd =
                url.find_first_of("/?#", authorityStart);
            const std::string_view authority = url.substr(
                authorityStart,
                authorityEnd == std::string_view::npos
                    ? std::string_view::npos
                    : authorityEnd - authorityStart);
            if (authority.empty() || authority.find('@') != std::string_view::npos)
            {
                throw InvalidArgument(
                    "Tile URL must have a host and must not contain credentials");
            }

            const std::wstring wideUrl = ToWideUrl(url);
            URL_COMPONENTS components{};
            components.dwStructSize = sizeof(components);
            components.dwHostNameLength = static_cast<DWORD>(-1);
            if (!WinHttpCrackUrl(wideUrl.c_str(), 0, 0, &components) ||
                (components.nScheme != INTERNET_SCHEME_HTTP &&
                 components.nScheme != INTERNET_SCHEME_HTTPS) ||
                components.dwHostNameLength == 0)
            {
                throw InvalidArgument("Tile URL must be a valid HTTP or HTTPS URL");
            }
            if ((components.nScheme == INTERNET_SCHEME_HTTP &&
                 components.nPort == INTERNET_DEFAULT_HTTPS_PORT) ||
                (components.nScheme == INTERNET_SCHEME_HTTPS &&
                 components.nPort == INTERNET_DEFAULT_HTTP_PORT))
            {
                throw InvalidArgument(
                    "Tile URL scheme does not match its standard service port");
            }
        }

        [[nodiscard]] bool IsGlobalWebMercatorMatrix(
            const int projectionEpsg, const TileMatrix& matrix) noexcept
        {
            constexpr double radius = 20'037'508.342789244;
            constexpr double tolerance = 0.01;
            return projectionEpsg == 3857 &&
                   std::abs(matrix.extent.xMin + radius) <= tolerance &&
                   std::abs(matrix.extent.xMax - radius) <= tolerance;
        }

        [[nodiscard]] std::vector<TileMatrix> WebMercatorMatrices(
            const int minLevel, const int maxLevel)
        {
            if (minLevel < 0 || maxLevel < minLevel || maxLevel > 30)
            {
                throw InvalidArgument(
                    "Web Mercator matrix levels must be within 0..30");
            }
            std::vector<TileMatrix> matrices;
            matrices.reserve(
                static_cast<std::size_t>(maxLevel - minLevel + 1));
            const Extent world{
                -kWebMercatorRadius, -kWebMercatorRadius,
                 kWebMercatorRadius,  kWebMercatorRadius};
            for (int level = minLevel; level <= maxLevel; ++level)
            {
                const std::int64_t dimension = std::int64_t{1} << level;
                matrices.push_back({level, 256, 256, dimension, dimension, world});
            }
            return matrices;
        }

        [[nodiscard]] std::vector<TileMatrix> OpenStreetMapMatrices()
        {
            return WebMercatorMatrices(
                TileProvider::kOpenStreetMapMinLevel,
                TileProvider::kOpenStreetMapMaxLevel);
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
        ValidateHttpUrl(urlTemplate);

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

    TileProvider TileProvider::WebMercator(
        std::string id,
        std::string name,
        std::string urlTemplate,
        std::string userAgent,
        std::string attribution,
        std::string attributionUrl,
        const TileAddressingScheme addressingScheme,
        const int minLevel,
        const int maxLevel)
    {
        return TileProvider(
            std::move(id),
            std::move(name),
            std::move(urlTemplate),
            std::move(userAgent),
            std::move(attribution),
            std::move(attributionUrl),
            3857,
            addressingScheme,
            WebMercatorMatrices(minLevel, maxLevel));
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

    std::optional<int> TileProvider::BestMatrixLevel(
        const double mapUnitsPerPixel,
        const std::optional<int> minimumLevel,
        const std::optional<int> maximumLevel) const
    {
        if (!std::isfinite(mapUnitsPerPixel) || mapUnitsPerPixel <= 0.0)
            return std::nullopt;
        if (minimumLevel.has_value() && maximumLevel.has_value() &&
            *minimumLevel > *maximumLevel)
        {
            return std::nullopt;
        }

        std::optional<int> best;
        double bestResolution = 0.0;
        std::optional<int> coarsest;
        double coarsestResolution = 0.0;
        for (const TileMatrix& matrix : _impl->matrices)
        {
            if (minimumLevel.has_value() && matrix.level < *minimumLevel)
                continue;
            if (maximumLevel.has_value() && matrix.level > *maximumLevel)
                continue;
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
        if (!std::isfinite(longitude) || !std::isfinite(latitude))
            return std::nullopt;

        if (_impl->projectionEpsg == 3857)
        {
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

        try
        {
            const std::lock_guard lock(_impl->geoTransformMutex);
            if (!_impl->geoTransform.has_value() &&
                !_impl->geoTransformFailed)
            {
                try
                {
                    _impl->geoTransform =
                        Projection::FromEpsg(4326).TransformTo(
                            Projection::FromEpsg(_impl->projectionEpsg));
                }
                catch (const std::exception& error)
                {
                    _impl->geoTransformFailed = true;
                    try
                    {
                        GdalEnvironment::ReportDiagnostic(
                            LogLevel::Warning,
                            std::string(
                                "Cannot create tile longitude/latitude transform: ") +
                                error.what());
                    }
                    catch (...)
                    {
                        ::OutputDebugStringA(
                            "The tile transform diagnostic handler failed.\n");
                    }
                }
                catch (...)
                {
                    _impl->geoTransformFailed = true;
                    try
                    {
                        GdalEnvironment::ReportDiagnostic(
                            LogLevel::Warning,
                            "Cannot create tile longitude/latitude transform");
                    }
                    catch (...)
                    {
                        ::OutputDebugStringA(
                            "The tile transform diagnostic handler failed.\n");
                    }
                }
            }
            if (!_impl->geoTransform.has_value())
                return std::nullopt;
            double x = longitude;
            double y = latitude;
            if (!(*_impl->geoTransform)(x, y) ||
                !std::isfinite(x) || !std::isfinite(y))
                return std::nullopt;
            return TileMapPoint{x, y};
        }
        catch (...)
        {
            try
            {
                GdalEnvironment::ReportDiagnostic(
                    LogLevel::Warning,
                    "Cannot create tile longitude/latitude transform");
            }
            catch (...)
            {
                ::OutputDebugStringA(
                    "The tile transform diagnostic handler failed.\n");
            }
            return std::nullopt;
        }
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
        const int level, const Extent& requestedExtent) const
    {
        const auto matrix = Matrix(level);
        if (!matrix || !requestedExtent.IsValid())
            return {};

        // Decompose global Web Mercator views into matrix windows. Regional
        // matrices keep their native coverage and never wrap.
        std::vector<std::pair<double, double>> windows;
        const double width = matrix->extent.Width();
        Extent extent = requestedExtent;
        if (IsGlobalWebMercatorMatrix(_impl->projectionEpsg, *matrix))
        {
            const double requestedWidth = requestedExtent.Width();
            const double largestMagnitude = std::max(
                std::abs(requestedExtent.xMin),
                std::abs(requestedExtent.xMax));
            const double spacing =
                std::nextafter(
                    largestMagnitude,
                    std::numeric_limits<double>::infinity()) -
                largestMagnitude;
            if (!std::isfinite(requestedWidth) ||
                requestedWidth <= 0.0 ||
                spacing >= width)
            {
                throw InvalidArgument(
                    "Visible tile extent cannot be normalized at this magnitude");
            }
            const bool crossesWest =
                requestedExtent.xMin < matrix->extent.xMin &&
                requestedExtent.xMax > matrix->extent.xMin;
            const bool crossesEast =
                requestedExtent.xMax > matrix->extent.xMax &&
                requestedExtent.xMin < matrix->extent.xMax;
            const bool insideMatrix =
                requestedExtent.xMin >= matrix->extent.xMin &&
                requestedExtent.xMax <= matrix->extent.xMax;
            if (requestedWidth >= width)
            {
                extent.xMin = matrix->extent.xMin;
                extent.xMax = matrix->extent.xMax;
            }
            else if (!crossesWest && !crossesEast && !insideMatrix)
            {
                double offset =
                    std::fmod(requestedExtent.xMin - matrix->extent.xMin, width);
                if (offset < 0.0)
                    offset += width;
                extent.xMin = matrix->extent.xMin + offset;
                if (extent.xMin >= matrix->extent.xMax)
                    extent.xMin = matrix->extent.xMin;
                extent.xMax = extent.xMin + requestedWidth;
            }
        }
        const bool globalMercator =
            IsGlobalWebMercatorMatrix(_impl->projectionEpsg, *matrix);
        const bool crossesWest =
            globalMercator &&
            extent.xMin < matrix->extent.xMin &&
            extent.xMax > matrix->extent.xMin;
        const bool crossesEast =
            globalMercator &&
            extent.xMax > matrix->extent.xMax &&
            extent.xMin < matrix->extent.xMax;
        if (!crossesWest && !crossesEast)
        {
            windows.emplace_back(extent.xMin, extent.xMax);
        }
        else
        {
            if (crossesWest)
            {
                windows.emplace_back(
                    matrix->extent.xMin,
                    std::min(extent.xMax, matrix->extent.xMax));
                const double overflow =
                    std::min(matrix->extent.xMin - extent.xMin, width);
                windows.emplace_back(matrix->extent.xMax - overflow,
                                     matrix->extent.xMax);
            }
            if (crossesEast)
            {
                windows.emplace_back(
                    std::max(extent.xMin, matrix->extent.xMin),
                    matrix->extent.xMax);
                const double overflow =
                    std::min(extent.xMax - matrix->extent.xMax, width);
                windows.emplace_back(matrix->extent.xMin,
                                     matrix->extent.xMin + overflow);
            }
        }

        std::vector<TileCoordinate> coordinates;
        std::set<std::pair<std::int64_t, std::int64_t>> emitted;
        for (const auto& [requestedXMin, requestedXMax] : windows)
        {
            const Extent windowExtent{
                requestedXMin, extent.yMin, requestedXMax, extent.yMax};
            const double xMin = std::max(windowExtent.xMin, matrix->extent.xMin);
            const double yMin = std::max(windowExtent.yMin, matrix->extent.yMin);
            const double xMax = std::min(windowExtent.xMax, matrix->extent.xMax);
            const double yMax = std::min(windowExtent.yMax, matrix->extent.yMax);
            if (xMin >= xMax || yMin >= yMax)
                continue;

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

        coordinates.reserve(
            coordinates.size() + static_cast<std::size_t>(tileCount));
        for (std::int64_t row = topLeft->row; row <= bottomRight->row; ++row)
        {
            for (std::int64_t column = topLeft->column;
                 column <= bottomRight->column;
                 ++column)
            {
                if (emitted.emplace(column, row).second)
                {
                    coordinates.push_back({level, column, row});
                    if (coordinates.size() >
                        kMaximumVisibleTiles)
                    {
                        throw InvalidArgument(
                            "Visible tile range is too large");
                    }
                }
            }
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
        ValidateHttpUrl(url);
        return url;
    }
}
