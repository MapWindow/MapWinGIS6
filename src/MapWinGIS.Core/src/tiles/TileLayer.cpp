// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileLayer.cpp
 * @brief Implements visible tile selection, request coordination, and
 *        adaptive display-projection meshes for background raster tiles.
 */
#include "mapwingis/tiles/TileLayer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"

namespace mwg
{
    namespace
    {
        constexpr std::size_t kMaximumFailureRecords = 4096;

        struct TileKeyLess
        {
            [[nodiscard]] bool operator()(
                const TileKey& left, const TileKey& right) const noexcept
            {
                if (left.providerId != right.providerId)
                {
                    return left.providerId < right.providerId;
                }
                if (left.coordinate.matrixLevel != right.coordinate.matrixLevel)
                {
                    return left.coordinate.matrixLevel <
                           right.coordinate.matrixLevel;
                }
                if (left.coordinate.column != right.coordinate.column)
                {
                    return left.coordinate.column < right.coordinate.column;
                }
                return left.coordinate.row < right.coordinate.row;
            }
        };

        [[nodiscard]] bool IsUsableImage(const TileImage& image) noexcept
        {
            return image.width > 0 && image.height > 0 &&
                   static_cast<std::size_t>(image.width) <=
                       std::numeric_limits<std::size_t>::max() /
                           static_cast<std::size_t>(image.height) / 4U &&
                   image.rgba.size() ==
                       static_cast<std::size_t>(image.width) *
                           static_cast<std::size_t>(image.height) * 4U;
        }

        [[nodiscard]] bool TransformPoint(
            const std::optional<ProjectionTransform>& transform,
            double& x,
            double& y)
        {
            return !transform.has_value() || (*transform)(x, y);
        }

        void ReportTileDiagnostic(
            const TileLayerOptions& options,
            const std::string_view message) noexcept
        {
            if (!options.manager.diagnosticCallback || message.empty())
                return;
            try
            {
                options.manager.diagnosticCallback(message);
            }
            catch (...)
            {
            }
        }

        [[nodiscard]] bool ImagesEqual(
            const TileImage& left,
            const TileImage& right) noexcept
        {
            return left.width == right.width &&
                   left.height == right.height &&
                   left.rgba == right.rgba;
        }

        [[nodiscard]] std::optional<rendering::TileRenderMesh> BuildMesh(
            const Extent& sourceExtent,
            const std::optional<ProjectionTransform>& transform,
            const double reprojectionErrorPixels,
            const int maximumReprojectionDepth,
            const double mapUnitsPerPixel)
        {
            int depth = 0;
            if (maximumReprojectionDepth == 0 || !transform.has_value())
            {
                depth = 0;
            }
            else
            {
                const double errorTolerance =
                    reprojectionErrorPixels * mapUnitsPerPixel;
                for (; depth < maximumReprojectionDepth; ++depth)
                {
                    const int divisions = 1 << depth;
                    bool refine = false;
                    for (int row = 0; row < divisions && !refine; ++row)
                    {
                        for (int column = 0;
                             column < divisions && !refine;
                             ++column)
                        {
                            auto transformed = [&](const double u, const double v)
                            {
                                double x =
                                    sourceExtent.xMin + u * sourceExtent.Width();
                                double y =
                                    sourceExtent.yMax - v * sourceExtent.Height();
                                if (!TransformPoint(transform, x, y))
                                {
                                    return std::optional<std::pair<double, double>>();
                                }
                                return std::optional<std::pair<double, double>>(
                                    std::in_place, x, y);
                            };

                            const double u0 =
                                static_cast<double>(column) /
                                static_cast<double>(divisions);
                            const double v0 =
                                static_cast<double>(row) /
                                static_cast<double>(divisions);
                            const double u1 =
                                static_cast<double>(column + 1) /
                                static_cast<double>(divisions);
                            const double v1 =
                                static_cast<double>(row + 1) /
                                static_cast<double>(divisions);
                            const double um = (u0 + u1) * 0.5;
                            const double vm = (v0 + v1) * 0.5;

                            const auto topLeft = transformed(u0, v0);
                            const auto topRight = transformed(u1, v0);
                            const auto bottomLeft = transformed(u0, v1);
                            const auto bottomRight = transformed(u1, v1);
                            const auto top = transformed(um, v0);
                            const auto right = transformed(u1, vm);
                            const auto bottom = transformed(um, v1);
                            const auto left = transformed(u0, vm);
                            const auto center = transformed(um, vm);
                            if (!topLeft || !topRight || !bottomLeft ||
                                !bottomRight || !top || !right ||
                                !bottom || !left || !center)
                            {
                                return std::nullopt;
                            }

                            const auto exceeds = [&](const auto& actual,
                                                     const auto& expected)
                            {
                                const double dx = actual->first - expected.first;
                                const double dy = actual->second - expected.second;
                                return std::hypot(dx, dy) > errorTolerance;
                            };
                            refine |= exceeds(
                                top,
                                std::pair{
                                    (topLeft->first + topRight->first) * 0.5,
                                    (topLeft->second + topRight->second) * 0.5});
                            refine |= exceeds(
                                right,
                                std::pair{
                                    (topRight->first + bottomRight->first) * 0.5,
                                    (topRight->second + bottomRight->second) * 0.5});
                            refine |= exceeds(
                                bottom,
                                std::pair{
                                    (bottomLeft->first + bottomRight->first) * 0.5,
                                    (bottomLeft->second + bottomRight->second) * 0.5});
                            refine |= exceeds(
                                left,
                                std::pair{
                                    (topLeft->first + bottomLeft->first) * 0.5,
                                    (topLeft->second + bottomLeft->second) * 0.5});
                            refine |= exceeds(
                                center,
                                std::pair{
                                    (topRight->first + bottomLeft->first) * 0.5,
                                    (topRight->second + bottomLeft->second) * 0.5});
                            if (!refine)
                            {
                                const std::pair<double, double>
                                    interiorSamples[]{
                                        {0.25, 0.25},
                                        {0.75, 0.25},
                                        {0.25, 0.75},
                                        {0.75, 0.75}};
                                for (const auto& [u, v] : interiorSamples)
                                {
                                    const auto actual =
                                        transformed(
                                            u0 + (u1 - u0) * u,
                                            v0 + (v1 - v0) * v);
                                    if (!actual)
                                    {
                                        return std::nullopt;
                                    }
                                    std::pair<double, double> expected;
                                    if (u + v <= 1.0)
                                    {
                                        expected = {
                                            (1.0 - u - v) * topLeft->first +
                                                u * topRight->first +
                                                v * bottomLeft->first,
                                            (1.0 - u - v) * topLeft->second +
                                                u * topRight->second +
                                                v * bottomLeft->second};
                                    }
                                    else
                                    {
                                        expected = {
                                            (1.0 - v) * topRight->first +
                                                (1.0 - u) * bottomLeft->first +
                                                (u + v - 1.0) *
                                                    bottomRight->first,
                                            (1.0 - v) * topRight->second +
                                                (1.0 - u) * bottomLeft->second +
                                                (u + v - 1.0) *
                                                    bottomRight->second};
                                    }
                                    refine |= exceeds(
                                        actual, expected);
                                    if (refine)
                                    {
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (!refine)
                    {
                        break;
                    }
                }
            }

            const int divisions = 1 << depth;
            rendering::TileRenderMesh mesh;
            const std::size_t side =
                static_cast<std::size_t>(divisions) + 1U;
            mesh.vertices.reserve(side * side);
            mesh.indices.reserve(
                static_cast<std::size_t>(divisions) *
                static_cast<std::size_t>(divisions) * 6U);
            for (int row = 0; row <= divisions; ++row)
            {
                const double v =
                    static_cast<double>(row) /
                    static_cast<double>(divisions);
                for (int column = 0; column <= divisions; ++column)
                {
                    const double u =
                        static_cast<double>(column) /
                        static_cast<double>(divisions);
                    double x = sourceExtent.xMin + u * sourceExtent.Width();
                    double y = sourceExtent.yMax - v * sourceExtent.Height();
                    if (!TransformPoint(transform, x, y))
                    {
                        return std::nullopt;
                    }
                    mesh.vertices.push_back(
                        {x, y, static_cast<float>(u), static_cast<float>(v)});
                }
            }
            for (int row = 0; row < divisions; ++row)
            {
                for (int column = 0; column < divisions; ++column)
                {
                    const auto topLeft = static_cast<std::uint32_t>(
                        static_cast<std::size_t>(row) * side +
                        static_cast<std::size_t>(column));
                    const auto topRight = topLeft + 1U;
                    const auto bottomLeft =
                        topLeft + static_cast<std::uint32_t>(side);
                    const auto bottomRight = bottomLeft + 1U;
                    mesh.indices.insert(
                        mesh.indices.end(),
                        {topLeft, bottomLeft, topRight,
                         topRight, bottomLeft, bottomRight});
                }
            }
            return mesh;
        }
    }

    class TileLayer::Impl
    {
        struct CachedImage
        {
            std::shared_ptr<const TileImage> image;
            std::uint64_t lastUse = 0;
            bool cacheable = false;
            std::int64_t expiresAt = 0;
        };

        struct State
        {
            std::mutex mutex;
            std::map<TileKey, CachedImage, TileKeyLess> images;
            std::map<TileKey,
                     std::shared_ptr<const rendering::TileRenderMesh>,
                     TileKeyLess> meshes;
            std::set<TileKey, TileKeyLess> requested;
            std::map<TileKey, std::int64_t, TileKeyLess> retryAfter;
            std::set<TileKey, TileKeyLess> visibleKeys;
            Projection meshProjection;
            double meshMapUnitsPerPixel = 0.0;
            std::uint64_t useSequence = 0;
            std::size_t maximumBytes = 0;
            std::size_t cachedBytes = 0;
            std::int64_t retrySeconds = 60;
            std::optional<int> selectedMatrixLevel;
            bool visible = true;
            bool updateWakePending = false;
            UpdateCallback updateCallback = nullptr;
            void* updateContext = nullptr;
        };

    public:
        Impl(
            TileProvider providerValue,
            TileLayerOptions optionsValue,
            std::shared_ptr<TileHttpClient> httpClient)
            : provider(std::move(providerValue)),
              options(std::move(optionsValue)),
              state(std::make_shared<State>()),
              manager(provider, options.manager, std::move(httpClient))
        {
            state->maximumBytes = options.manager.memoryCacheBytes;
            state->retrySeconds = options.manager.failedRequestRetrySeconds;
            if (!std::isfinite(options.reprojectionErrorPixels) ||
                options.reprojectionErrorPixels <= 0.0)
            {
                throw InvalidArgument(
                    "Tile reprojection error tolerance must be finite and positive");
            }
            if (options.maximumReprojectionDepth < 0 ||
                options.maximumReprojectionDepth > 6)
            {
                throw InvalidArgument(
                    "Tile reprojection depth must be between 0 and 6");
            }
            if (options.maximumVisibleTiles == 0)
            {
                throw InvalidArgument(
                    "Tile layer visible tile limit must be positive");
            }
            if (options.minimumLevel.has_value() &&
                options.maximumLevel.has_value() &&
                *options.minimumLevel > *options.maximumLevel)
            {
                throw InvalidArgument(
                    "Tile layer minimum level must not exceed the maximum level");
            }
        }

        ~Impl()
        {
            manager.CancelAll();
        }

        [[nodiscard]] bool IsVisible() const noexcept
        {
            const std::lock_guard lock(state->mutex);
            return state->visible;
        }

        bool SetVisible(const bool visible) noexcept
        {
            {
                std::lock_guard lock(state->mutex);
                if (state->visible == visible)
                {
                    return false;
                }
                state->visible = visible;
            }
            if (!visible)
            {
                manager.CancelAll();
                const std::lock_guard lock(state->mutex);
                state->requested.clear();
                state->visibleKeys.clear();
                state->selectedMatrixLevel.reset();
            }
            return true;
        }

        [[nodiscard]] const TileProvider& Provider() const noexcept
        {
            return provider;
        }

        [[nodiscard]] const TileLayerOptions& Options() const noexcept
        {
            return options;
        }

        [[nodiscard]] std::optional<int> SelectedMatrixLevel() const noexcept
        {
            const std::lock_guard lock(state->mutex);
            return state->selectedMatrixLevel;
        }

        void SetUpdateCallback(
            const UpdateCallback callback,
            void* const context) noexcept
        {
            const std::lock_guard lock(state->mutex);
            state->updateCallback = callback;
            state->updateContext = context;
        }

        [[nodiscard]] std::shared_ptr<const rendering::TileRenderScene> Scene(
            const Viewport& viewport,
            const Projection& displayProjection)
        {
            auto scene = std::make_shared<rendering::TileRenderScene>();
            {
                const std::lock_guard lock(state->mutex);
                state->selectedMatrixLevel.reset();
                if (!state->visible || !viewport.IsValid() ||
                    displayProjection.IsEmpty())
                {
                    return scene;
                }
            }

            const Projection providerProjection =
                Projection::FromEpsg(provider.ProjectionEpsg());
            const bool sameProjection = providerProjection.IsSame(displayProjection);
            Extent providerExtent;
            const Extent displayExtent = viewport.VisibleExtent();
            if (sameProjection)
            {
                providerExtent = displayExtent;
            }
            else
            {
                try
                {
                    if (!displayProjection.TransformTo(providerProjection)
                             .TransformBounds(displayExtent, providerExtent))
                    {
                        ReportTileDiagnostic(
                            options,
                            "Tile state: display extent cannot be transformed "
                            "to the provider projection");
                        return scene;
                    }
                }
                catch (const CoreError& error)
                {
                    GdalEnvironment::ReportDiagnostic(
                        LogLevel::Warning,
                        std::string(
                            "Cannot transform the display extent for background tiles: ") +
                            error.what());
                    ReportTileDiagnostic(
                        options,
                        std::string(
                            "Tile state: cannot transform display extent: ") +
                            error.what());
                    return scene;
                }
            }

            const std::optional<double> resolution = viewport.Resolution();
            if (!resolution.has_value())
            {
                return scene;
            }
            const double providerResolution =
                std::max(providerExtent.Width() /
                             static_cast<double>(viewport.Width()),
                         providerExtent.Height() /
                             static_cast<double>(viewport.Height()));
            const auto level = provider.BestMatrixLevel(
                providerResolution, options.minimumLevel, options.maximumLevel);
            if (!level.has_value())
            {
                ReportTileDiagnostic(
                    options,
                    "Tile state: viewport resolution is outside the provider "
                    "matrix levels");
                return scene;
            }
            bool selectedMatrixLevelChanged = false;
            {
                const std::lock_guard lock(state->mutex);
                selectedMatrixLevelChanged =
                    !state->selectedMatrixLevel.has_value() ||
                    state->selectedMatrixLevel != *level;
                state->selectedMatrixLevel = *level;
            }
            std::vector<TileCoordinate> coordinates =
                provider.VisibleCoordinates(*level, providerExtent);
            if (coordinates.size() > options.maximumVisibleTiles)
            {
                const std::pair<double, double> providerExtentCenter{
                    providerExtent.CenterX(), providerExtent.CenterY()};
                const auto distanceFromCenter =
                    [this, providerExtentCenter](
                        const TileCoordinate& coordinate)
                    {
                        const auto extent = provider.TileExtent(coordinate);
                        if (!extent.has_value())
                        {
                            return std::numeric_limits<double>::infinity();
                        }
                        const double dx =
                            extent->CenterX() - providerExtentCenter.first;
                        const double dy =
                            extent->CenterY() - providerExtentCenter.second;
                        return dx * dx + dy * dy;
                    };
                std::sort(
                    coordinates.begin(),
                    coordinates.end(),
                    [&distanceFromCenter](const TileCoordinate& left,
                                          const TileCoordinate& right)
                    {
                        return distanceFromCenter(left) <
                               distanceFromCenter(right);
                    });
                coordinates.resize(options.maximumVisibleTiles);
            }
            std::set<TileKey, TileKeyLess> visibleKeys;
            for (const TileCoordinate& coordinate : coordinates)
            {
                if (provider.TileExtent(coordinate).has_value())
                {
                    visibleKeys.emplace(
                        std::string(provider.Id()), coordinate);
                }
            }
            const std::int64_t now =
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
            bool visibleSetChanged = false;
            std::vector<TileKey> obsoleteKeys;
            {
                std::lock_guard lock(state->mutex);
                state->updateWakePending = false;
                visibleSetChanged = state->visibleKeys != visibleKeys;
                if (visibleSetChanged)
                {
                    for (const TileKey& key : state->visibleKeys)
                    {
                        if (visibleKeys.find(key) == visibleKeys.end())
                        {
                            obsoleteKeys.push_back(key);
                        }
                    }
                    state->visibleKeys = visibleKeys;
                    for (auto image = state->images.begin();
                         image != state->images.end();)
                    {
                        if (!image->second.cacheable &&
                            state->visibleKeys.find(image->first) ==
                                state->visibleKeys.end())
                        {
                            state->cachedBytes -=
                                image->second.image->ByteSize();
                            image = state->images.erase(image);
                        }
                        else
                        {
                            ++image;
                        }
                    }
                    for (auto mesh = state->meshes.begin();
                         mesh != state->meshes.end();)
                    {
                        if (state->visibleKeys.find(mesh->first) ==
                            state->visibleKeys.end())
                        {
                            mesh = state->meshes.erase(mesh);
                        }
                        else
                        {
                            ++mesh;
                        }
                    }
                }
                for (auto retry = state->retryAfter.begin();
                     retry != state->retryAfter.end();)
                {
                    if (retry->second <= now)
                    {
                        retry = state->retryAfter.erase(retry);
                    }
                    else
                    {
                        ++retry;
                    }
                }
                while (state->retryAfter.size() > kMaximumFailureRecords)
                {
                    const auto oldest = std::min_element(
                        state->retryAfter.begin(),
                        state->retryAfter.end(),
                        [](const auto& left, const auto& right)
                        {
                            return left.second < right.second;
                        });
                    state->retryAfter.erase(oldest);
                }
                if (state->meshProjection.IsEmpty() ||
                    !state->meshProjection.IsSame(displayProjection) ||
                    state->meshMapUnitsPerPixel != *resolution)
                {
                    state->meshes.clear();
                    state->meshProjection = displayProjection;
                    state->meshMapUnitsPerPixel = *resolution;
                }
            }
            if (selectedMatrixLevelChanged || visibleSetChanged)
            {
                const std::optional<int> displayEpsg =
                    displayProjection.Epsg();
                ReportTileDiagnostic(
                    options,
                    "Tile scene: display EPSG " +
                        (displayEpsg.has_value()
                             ? std::to_string(*displayEpsg)
                             : std::string{"unknown"}) +
                        ", zoom " + std::to_string(*level) +
                        ", viewport uses " +
                        std::to_string(visibleKeys.size()) + " visible tile(s)");
            }
            if (!obsoleteKeys.empty())
            {
                manager.CancelTiles(obsoleteKeys);
                const std::lock_guard lock(state->mutex);
                for (const TileKey& key : obsoleteKeys)
                {
                    state->requested.erase(key);
                }
            }
            std::optional<ProjectionTransform> transform;
            if (!sameProjection)
            {
                try
                {
                    transform =
                        providerProjection.TransformTo(displayProjection);
                }
                catch (const CoreError& error)
                {
                    GdalEnvironment::ReportDiagnostic(
                        LogLevel::Warning,
                        std::string(
                            "Cannot transform background tiles to the display projection: ") +
                            error.what());
                    ReportTileDiagnostic(
                        options,
                        std::string(
                            "Tile state: cannot create display transform: ") +
                            error.what());
                    return scene;
                }
            }
            std::vector<TileRequest> requests;
            requests.reserve(coordinates.size());
            for (const TileCoordinate& coordinate : coordinates)
            {
                const auto extent = provider.TileExtent(coordinate);
                if (!extent.has_value())
                {
                    continue;
                }
                const TileKey key{std::string(provider.Id()), coordinate};
                bool available = false;
                bool request = false;
                bool refresh = false;
                std::shared_ptr<const TileImage> image;
                {
                    std::lock_guard lock(state->mutex);
                    const auto cached = state->images.find(key);
                    if (cached != state->images.end() &&
                        IsUsableImage(*cached->second.image))
                    {
                        image = cached->second.image;
                        available = true;
                        refresh = cached->second.cacheable &&
                                  cached->second.expiresAt <= now;
                    }
                    if (available)
                    {
                        cached->second.lastUse = ++state->useSequence;
                    }
                    if ((!available || refresh) &&
                        state->requested.find(key) ==
                                 state->requested.end())
                    {
                        const auto retry = state->retryAfter.find(key);
                        if (retry == state->retryAfter.end() ||
                            retry->second <= now)
                        {
                            state->requested.insert(key);
                            request = true;
                            if (retry != state->retryAfter.end())
                            {
                                state->retryAfter.erase(retry);
                            }
                        }
                    }
                }

                if (request)
                {
                    const double dx = extent->CenterX() - providerExtent.CenterX();
                    const double dy = extent->CenterY() - providerExtent.CenterY();
                    requests.push_back({coordinate, dx * dx + dy * dy});
                }
                if (!available)
                {
                    continue;
                }

                std::shared_ptr<const rendering::TileRenderMesh> mesh;
                {
                    const std::lock_guard lock(state->mutex);
                    const auto cachedMesh = state->meshes.find(key);
                    if (cachedMesh != state->meshes.end())
                    {
                        mesh = cachedMesh->second;
                    }
                }
                if (mesh == nullptr)
                {
                    auto built = BuildMesh(
                        *extent,
                        transform,
                        options.reprojectionErrorPixels,
                        options.maximumReprojectionDepth,
                        *resolution);
                    if (built.has_value())
                    {
                        mesh = std::make_shared<const rendering::TileRenderMesh>(
                            std::move(*built));
                        const std::lock_guard lock(state->mutex);
                        const auto inserted =
                            state->meshes.emplace(key, mesh).first;
                        mesh = inserted->second;
                    }
                }
                if (mesh != nullptr)
                {
                    scene->tiles.push_back(
                        rendering::TileRenderItem{
                            key, std::move(image), std::move(mesh)});
                }
            }

            if (!requests.empty())
            {
                ReportTileDiagnostic(
                    options,
                    "Tile scene: requesting " +
                        std::to_string(requests.size()) +
                        " missing or stale tile(s)");
                const std::weak_ptr<State> weak = state;
                try
                {
                    manager.RequestTiles(
                        requests,
                        [weak](const TileRequestResult& result)
                        {
                            const auto owner = weak.lock();
                            if (!owner)
                            {
                                return;
                            }
                            bool changed = false;
                            bool shouldWake = false;
                            UpdateCallback callback = nullptr;
                            void* context = nullptr;
                            {
                                const std::lock_guard lock(owner->mutex);
                                owner->requested.erase(result.key);
                                const bool isVisible =
                                    owner->visibleKeys.find(result.key) !=
                                    owner->visibleKeys.end();
                                if (result.image &&
                                    IsUsableImage(*result.image) &&
                                    (result.cacheable ||
                                     isVisible))
                                {
                                    auto existing = owner->images.find(result.key);
                                    changed = isVisible &&
                                        (existing == owner->images.end() ||
                                         !ImagesEqual(
                                             *existing->second.image,
                                             *result.image));
                                    if (existing == owner->images.end())
                                    {
                                        owner->cachedBytes += result.image->ByteSize();
                                    }
                                    else
                                    {
                                        owner->cachedBytes -=
                                            existing->second.image->ByteSize();
                                        owner->cachedBytes += result.image->ByteSize();
                                    }
                                    owner->images[result.key] =
                                        {result.image,
                                         ++owner->useSequence,
                                         result.cacheable,
                                         result.expiresAt};
                                    while (owner->cachedBytes > owner->maximumBytes &&
                                           owner->images.size() > 1U)
                                    {
                                        auto oldest = owner->images.begin();
                                        for (auto candidate = owner->images.begin();
                                             candidate != owner->images.end();
                                             ++candidate)
                                        {
                                            if (candidate->second.lastUse <
                                                oldest->second.lastUse)
                                            {
                                                oldest = candidate;
                                            }
                                        }
                                        owner->cachedBytes -=
                                            oldest->second.image->ByteSize();
                                        owner->images.erase(oldest);
                                    }
                                    owner->retryAfter.erase(result.key);
                                }
                                else
                                {
                                    const std::int64_t now =
                                        std::chrono::duration_cast<
                                            std::chrono::seconds>(
                                                std::chrono::system_clock::now()
                                                    .time_since_epoch()).count();
                                    owner->retryAfter[result.key] =
                                        now + owner->retrySeconds;
                                    while (owner->retryAfter.size() >
                                           kMaximumFailureRecords)
                                    {
                                        const auto oldest = std::min_element(
                                            owner->retryAfter.begin(),
                                            owner->retryAfter.end(),
                                            [](const auto& left,
                                               const auto& right)
                                            {
                                                return left.second <
                                                       right.second;
                                            });
                                        owner->retryAfter.erase(oldest);
                                    }
                                }
                                callback = owner->updateCallback;
                                context = owner->updateContext;
                                if (changed &&
                                    callback != nullptr &&
                                    !owner->updateWakePending)
                                {
                                    owner->updateWakePending = true;
                                    shouldWake = true;
                                }
                            }
                            if (shouldWake &&
                                !callback(context))
                            {
                                const std::lock_guard lock(owner->mutex);
                                owner->updateWakePending = false;
                            }
                        });
                }
                catch (...)
                {
                    const std::lock_guard lock(state->mutex);
                    for (const TileRequest& request : requests)
                    {
                        state->requested.erase(
                            TileKey{std::string(provider.Id()), request.coordinate});
                    }
                    throw;
                }
            }
            return scene;
        }

        void CancelPending() noexcept
        {
            manager.CancelAll();
            const std::lock_guard lock(state->mutex);
            state->requested.clear();
            state->retryAfter.clear();
            state->selectedMatrixLevel.reset();
        }

        void ClearCache()
        {
            manager.ClearCache();
            const std::lock_guard lock(state->mutex);
            state->images.clear();
            state->meshes.clear();
            state->requested.clear();
            state->retryAfter.clear();
            state->visibleKeys.clear();
            state->cachedBytes = 0;
        }

        TileProvider provider;
        TileLayerOptions options;
        std::shared_ptr<State> state;
        TileManager manager;
    };

    TileLayer::TileLayer(
        TileProvider provider,
        TileLayerOptions options,
        std::shared_ptr<TileHttpClient> httpClient)
        : _impl(std::make_unique<Impl>(
              std::move(provider),
              std::move(options),
              std::move(httpClient)))
    {
    }

    TileLayer::~TileLayer() = default;

    bool TileLayer::IsVisible() const noexcept
    {
        return _impl->IsVisible();
    }

    bool TileLayer::SetVisible(const bool visible) noexcept
    {
        return _impl->SetVisible(visible);
    }

    const TileProvider& TileLayer::Provider() const noexcept
    {
        return _impl->Provider();
    }

    const TileLayerOptions& TileLayer::Options() const noexcept
    {
        return _impl->Options();
    }

    std::optional<int> TileLayer::SelectedMatrixLevel() const noexcept
    {
        return _impl->SelectedMatrixLevel();
    }

    void TileLayer::SetUpdateCallback(
        const UpdateCallback callback,
        void* const context) noexcept
    {
        _impl->SetUpdateCallback(callback, context);
    }

    std::shared_ptr<const rendering::TileRenderScene> TileLayer::Scene(
        const Viewport& viewport,
        const Projection& displayProjection)
    {
        return _impl->Scene(viewport, displayProjection);
    }

    void TileLayer::CancelPending() noexcept
    {
        _impl->CancelPending();
    }

    void TileLayer::ClearCache()
    {
        _impl->ClearCache();
    }
}
