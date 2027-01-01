// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapView.cpp
 * @brief Implements the map view and its render-scene invalidation.
 */
#include "mapwingis/map/MapView.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <windows.h>

#include "mapwingis/core/Error.h"
#include "mapwingis/diagnostics/PerformanceDiagnostics.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/vector/VectorDataset.h"
#include "internal/VectorLayerAccess.h"
#include "internal/VectorRenderSceneBuilder.h"

namespace mwg
{
    namespace
    {
        constexpr double kMinimumViewportSceneMarginPixels = 64.0;
        constexpr double kViewportSceneMarginFraction = 0.5;

        void ValidateStepFactor(const double factor)
        {
            if (!std::isfinite(factor) || factor <= 1.0)
            {
                throw InvalidArgument("Zoom factor must be a finite number above 1");
            }
        }

        void ReportDiagnosticFailure(const std::string_view message) noexcept
        {
            try
            {
                GdalEnvironment::ReportDiagnostic(LogLevel::Warning, message);
            }
            catch (...)
            {
                ::OutputDebugStringA(
                    "The GDAL diagnostic handler also failed.\n");
            }
        }

        [[nodiscard]] std::shared_ptr<const rendering::VectorRenderScene>
            WithLayerDrawingOptions(
                const std::shared_ptr<const rendering::VectorRenderScene>& scene,
                const LayerDrawingOptions& drawingOptions)
        {
            if (scene->styles.empty())
            {
                throw InvalidArgument(
                    "Layer scene must contain a default drawing style");
            }
            if (scene->styles.front() == drawingOptions)
            {
                return scene;
            }

            auto updated =
                std::make_shared<rendering::VectorRenderScene>(*scene);
            updated->styles.clear();
            updated->styles.push_back(drawingOptions);
            std::vector<std::size_t> categoryStyleRemap(
                scene->styles.size(),
                std::numeric_limits<std::size_t>::max());
            for (rendering::FeatureGeometryRanges& feature :
                 updated->features)
            {
                if (feature.styleIndex >= scene->styles.size())
                {
                    throw InvalidArgument(
                        "Layer scene feature has an invalid style index");
                }
                if (feature.usesDefaultStyle)
                {
                    feature.styleIndex = 0;
                    continue;
                }
                std::size_t& remapped =
                    categoryStyleRemap[feature.styleIndex];
                if (remapped == std::numeric_limits<std::size_t>::max())
                {
                    const LayerDrawingOptions& style =
                        scene->styles[feature.styleIndex];
                    const auto existing = std::find(
                        updated->styles.begin(),
                        updated->styles.end(),
                        style);
                    remapped = existing == updated->styles.end()
                        ? updated->styles.size()
                        : static_cast<std::size_t>(
                            existing - updated->styles.begin());
                    if (existing == updated->styles.end())
                    {
                        updated->styles.push_back(style);
                    }
                }
                feature.styleIndex = remapped;
            }
            return updated;
        }

        [[nodiscard]] std::pair<std::optional<int>, std::optional<int>>
            ClampTileZoomRange(
                const TileProvider& provider,
                const std::optional<int> minimumLevel,
                const std::optional<int> maximumLevel,
                const bool chooseNearestWhenDisjoint)
        {
            std::vector<int> levels;
            for (const TileMatrix& matrix : provider.Matrices())
                levels.push_back(matrix.level);
            if (levels.empty())
                throw CoreError("Tile provider has no matrix levels");

            std::optional<int> minimum = minimumLevel;
            if (minimum.has_value())
            {
                const auto level = std::lower_bound(
                    levels.begin(), levels.end(), *minimum);
                minimum = level == levels.end() ? levels.back() : *level;
            }

            std::optional<int> maximum = maximumLevel;
            if (maximum.has_value())
            {
                const auto level = std::upper_bound(
                    levels.begin(), levels.end(), *maximum);
                maximum = level == levels.begin()
                    ? levels.front()
                    : *std::prev(level);
            }

            if (minimum.has_value() && maximum.has_value() &&
                *minimum > *maximum)
            {
                if (!chooseNearestWhenDisjoint)
                {
                    throw InvalidArgument(
                        "Tile zoom range does not include a provider matrix level");
                }
                const long double midpoint =
                    (static_cast<long double>(*minimumLevel) +
                     static_cast<long double>(*maximumLevel)) /
                    2.0L;
                const int nearest = *std::min_element(
                    levels.begin(), levels.end(),
                    [midpoint](const int left, const int right)
                    {
                        return std::abs(static_cast<long double>(left) - midpoint) <
                               std::abs(static_cast<long double>(right) - midpoint);
                    });
                minimum = nearest;
                maximum = nearest;
            }
            return {minimum, maximum};
        }

    }

    class MapView::Impl
    {
    public:
        struct DiagnosticState
        {
            std::mutex mutex;
            std::deque<std::string> messages;
        };

        explicit Impl(
            std::shared_ptr<TileHttpClient> tileHttpClient = {})
            : _tileProvider(TileProvider::OpenStreetMap(
                  "MapWinGIS6/6.0 (OpenStreetMap interactive map)")),
              _tileHttpClient(std::move(tileHttpClient))
        {
            _tileProviders.emplace(_tileProvider.Id(), _tileProvider);
            _tileLayerOptions.manager.memoryCache =
                std::make_shared<TileMemoryCache>(
                    _tileLayerOptions.manager.memoryCacheBytes);
            const std::shared_ptr<DiagnosticState> diagnostics = _diagnostics;
            _tileLayerOptions.manager.diagnosticCallback =
                [diagnostics](const std::string_view message)
                {
                    if (message.empty())
                        return;
                    const std::lock_guard lock(diagnostics->mutex);
                    diagnostics->messages.emplace_back(message);
                    constexpr std::size_t kMaximumDiagnosticMessages = 2048;
                    if (diagnostics->messages.size() >
                        kMaximumDiagnosticMessages)
                    {
                        diagnostics->messages.pop_front();
                    }
                };
        }

        void ReportTileState(const std::string_view message) noexcept
        {
            try
            {
                if (message == _lastTileState)
                    return;
                _lastTileState.assign(message);
                if (_tileLayerOptions.manager.diagnosticCallback)
                {
                    _tileLayerOptions.manager.diagnosticCallback(
                        "Tile state: " + _lastTileState);
                }
            }
            catch (const std::exception& error)
            {
                ReportDiagnosticFailure(error.what());
            }
            catch (...)
            {
                ReportDiagnosticFailure(
                    "Tile state diagnostic failed with a non-standard exception");
            }
        }

        /// A fit that waits for the viewport to get a size.
        struct PendingFit
        {
            /// The layer to fit, or std::nullopt to fit the whole map.
            std::optional<LayerId> layer;
            double padding = 0.0;
        };

        /// Fits extent and returns true, or keeps the fit pending when only
        /// the viewport size prevents it.
        bool Fit(const Extent& extent, const PendingFit& request)
        {
            if (_viewport.FitExtent(extent, request.padding))
            {
                _pendingFit.reset();
                return true;
            }

            // FitExtent fails for an invalid extent or a zero-sized viewport;
            // only the second can succeed later without another request.
            if (extent.IsValid())
            {
                _pendingFit = request;
            }
            else
            {
                _pendingFit.reset();
            }
            return false;
        }

        using LayerScene = rendering::detail::LayerScene;

        struct CachedLayerScene
        {
            LayerScene scene;
            Extent processingExtent;
            /// True for complete scenes and stable failures. False with an
            /// empty extent means that the scene is awaiting a valid viewport.
            bool complete = true;
        };

        [[nodiscard]] Extent ViewportProcessingExtent() const
        {
            const Extent visible = _viewport.VisibleExtent();
            const std::optional<double> resolution = _viewport.Resolution();
            if (!visible.IsValid() || !resolution.has_value())
            {
                return {};
            }
            const double horizontalMarginPixels =
                std::max(kMinimumViewportSceneMarginPixels,
                         static_cast<double>(_viewport.Width()) *
                             kViewportSceneMarginFraction);
            const double verticalMarginPixels =
                std::max(kMinimumViewportSceneMarginPixels,
                         static_cast<double>(_viewport.Height()) *
                             kViewportSceneMarginFraction);
            const double horizontalMargin = horizontalMarginPixels * *resolution;
            const double verticalMargin = verticalMarginPixels * *resolution;
            return {
                visible.xMin - horizontalMargin,
                visible.yMin - verticalMargin,
                visible.xMax + horizontalMargin,
                visible.yMax + verticalMargin};
        }

        [[nodiscard]] bool CacheCoversViewport(const CachedLayerScene& cached) const
        {
            const Extent visible = _viewport.VisibleExtent();
            if (!visible.IsValid() || cached.complete)
            {
                return true;
            }
            if (cached.processingExtent.IsEmpty())
            {
                return false;
            }
            const Extent& processing = cached.processingExtent;
            return processing.xMin <= visible.xMin &&
                   processing.yMin <= visible.yMin &&
                   processing.xMax >= visible.xMax &&
                   processing.yMax >= visible.yMax;
        }

        void NotifyLayerChange(const MapLayerChange& change) noexcept
        {
            for (const auto& [observerId, observer] : _observers)
            {
                (void)observerId;
                try
                {
                    observer(change);
                }
                catch (const std::exception& error)
                {
                    ReportDiagnosticFailure(error.what());
                }
                catch (...)
                {
                    ReportDiagnosticFailure(
                        "Map view layer change observer failed with a non-standard exception");
                }
            }
        }

        Map _map;
        Viewport _viewport;
        TileProvider _tileProvider;
        std::map<std::string, TileProvider, std::less<>> _tileProviders;
        TileLayerOptions _tileLayerOptions;
        std::shared_ptr<TileHttpClient> _tileHttpClient;
        std::unique_ptr<TileLayer> _tileLayer;
        TileLayer::UpdateCallback _tileUpdateCallback = nullptr;
        void* _tileUpdateContext = nullptr;
        bool _tileLayerVisible = true;
        bool _tileLayerEnabled = false;
        std::shared_ptr<DiagnosticState> _diagnostics =
            std::make_shared<DiagnosticState>();
        std::map<LayerId, CachedLayerScene> _layerScenes;
        rendering::MapRenderScene _scene;
        bool _sceneStale = false;
        std::string _lastTileState;
        std::optional<PendingFit> _pendingFit;
        std::vector<std::pair<MapLayerChangeObserverId, MapLayerChangeObserver>>
            _observers;
        MapLayerChangeObserverId _lastObserverId = 0;
    };

    MapView::MapView()
        : _impl(std::make_unique<Impl>())
    {
    }

    MapView::MapView(
        std::shared_ptr<TileHttpClient> tileHttpClient)
        : _impl(std::make_unique<Impl>(
              std::move(tileHttpClient)))
    {
    }

    MapView::~MapView() = default;

    const Map& MapView::GetMap() const noexcept
    {
        return _impl->_map;
    }

    const Viewport& MapView::GetViewport() const noexcept
    {
        return _impl->_viewport;
    }

    bool MapView::SetTileLayerVisible(const bool visible) noexcept
    {
        if (_impl->_tileLayerVisible == visible)
        {
            return false;
        }
        _impl->_tileLayerVisible = visible;
        _impl->ReportTileState(
            visible ? "visible" : "hidden");
        if (_impl->_tileLayer)
        {
            (void)_impl->_tileLayer->SetVisible(visible);
            if (!visible)
            {
                _impl->_tileLayer->CancelPending();
            }
        }
        _impl->_scene.backgroundTiles.reset();
        return true;
    }

    void MapView::EnableTileLayer() noexcept
    {
        _impl->_tileLayerEnabled = true;
        _impl->ReportTileState("enabled; waiting for a projected view");
    }

    bool MapView::IsTileLayerEnabled() const noexcept
    {
        return _impl->_tileLayerEnabled;
    }

    bool MapView::IsTileLayerVisible() const noexcept
    {
        return _impl->_tileLayerVisible;
    }

    const TileProvider& MapView::GetTileProvider() const noexcept
    {
        return _impl->_tileProvider;
    }

    bool MapView::RegisterTileProvider(TileProvider provider)
    {
        const std::string id(provider.Id());
        const auto inserted = _impl->_tileProviders.emplace(id, std::move(provider));
        if (!inserted.second)
        {
            return false;
        }
        _impl->ReportTileState("provider registered: " + inserted.first->first);
        return true;
    }

    std::size_t MapView::TileProviderCount() const noexcept
    {
        return _impl->_tileProviders.size();
    }

    std::optional<std::string> MapView::TileProviderId(const std::size_t index) const
    {
        if (index >= _impl->_tileProviders.size())
        {
            return std::nullopt;
        }
        auto position = _impl->_tileProviders.begin();
        std::advance(position, static_cast<std::ptrdiff_t>(index));
        return position->first;
    }

    bool MapView::SetTileProvider(const std::string_view providerId)
    {
        const auto found = _impl->_tileProviders.find(providerId);
        if (found == _impl->_tileProviders.end())
        {
            return false;
        }
        if (found->second.Id() == _impl->_tileProvider.Id())
        {
            return true;
        }
        const auto [minimumLevel, maximumLevel] = ClampTileZoomRange(
            found->second,
            _impl->_tileLayerOptions.minimumLevel,
            _impl->_tileLayerOptions.maximumLevel,
            true);
        _impl->_tileProvider = found->second;
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->CancelPending();
            _impl->_tileLayer.reset();
        }
        _impl->_scene.backgroundTiles.reset();
        _impl->ReportTileState(
            "provider selected: " + found->first +
            ", zoom range: minimum=" +
            (minimumLevel.has_value()
                 ? std::to_string(*minimumLevel)
                 : std::string{"unrestricted"}) +
            ", maximum=" +
            (maximumLevel.has_value()
                 ? std::to_string(*maximumLevel)
                 : std::string{"unrestricted"}));
        return true;
    }

    bool MapView::SetTileZoomRange(
        const std::optional<int> minimumLevel,
        const std::optional<int> maximumLevel)
    {
        if (minimumLevel.has_value() && maximumLevel.has_value() &&
            *minimumLevel > *maximumLevel)
        {
            throw InvalidArgument(
                "Minimum tile zoom level must not exceed the maximum level");
        }
        TileLayerOptions& options = _impl->_tileLayerOptions;
        if (options.minimumLevel == minimumLevel &&
            options.maximumLevel == maximumLevel)
        {
            return false;
        }
        options.minimumLevel = minimumLevel;
        options.maximumLevel = maximumLevel;
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->CancelPending();
            _impl->_tileLayer.reset();
        }
        _impl->_scene.backgroundTiles.reset();
        _impl->ReportTileState(
            "zoom range changed: minimum=" +
            (minimumLevel.has_value()
                 ? std::to_string(*minimumLevel)
                 : std::string{"unrestricted"}) +
            ", maximum=" +
            (maximumLevel.has_value()
                 ? std::to_string(*maximumLevel)
                 : std::string{"unrestricted"}));
        return true;
    }

    const TileManagerOptions& MapView::GetTileCacheOptions() const noexcept
    {
        return _impl->_tileLayerOptions.manager;
    }

    const TileLayerOptions& MapView::GetTileLayerOptions() const noexcept
    {
        return _impl->_tileLayerOptions;
    }

    std::optional<int> MapView::GetSelectedTileMatrixLevel() const noexcept
    {
        return _impl->_tileLayerEnabled &&
                _impl->_tileLayerVisible &&
                _impl->_map.Projection().has_value() &&
                _impl->_viewport.IsValid() &&
                _impl->_tileLayer != nullptr
            ? _impl->_tileLayer->SelectedMatrixLevel()
            : std::optional<int>{};
    }

    bool MapView::SetTileCacheConfiguration(
        const std::size_t memoryCacheBytes,
        const std::size_t diskCacheBytes,
        std::filesystem::path diskCachePath)
    {
        TileManagerOptions& options = _impl->_tileLayerOptions.manager;
        const bool memoryCacheChanged =
            options.memoryCacheBytes != memoryCacheBytes;
        if (options.memoryCacheBytes == memoryCacheBytes &&
            options.diskCacheBytes == diskCacheBytes &&
            options.diskCachePath == diskCachePath)
        {
            return false;
        }
        options.memoryCacheBytes = memoryCacheBytes;
        options.diskCacheBytes = diskCacheBytes;
        options.diskCachePath = std::move(diskCachePath);
        if (memoryCacheChanged)
        {
            options.memoryCache =
                std::make_shared<TileMemoryCache>(memoryCacheBytes);
        }
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->CancelPending();
            _impl->_tileLayer.reset();
        }
        _impl->_scene.backgroundTiles.reset();
        _impl->ReportTileState("cache configuration changed");
        return true;
    }

    void MapView::SetTileUpdateCallback(
        const TileLayer::UpdateCallback callback,
        void* const context) noexcept
    {
        _impl->_tileUpdateCallback = callback;
        _impl->_tileUpdateContext = context;
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->SetUpdateCallback(callback, context);
        }
    }

    void MapView::ClearTileCache()
    {
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->ClearCache();
        }
        else if (!_impl->_tileLayerOptions.manager.diskCachePath.empty())
        {
            TileDiskCache cache(
                _impl->_tileLayerOptions.manager.diskCachePath,
                _impl->_tileLayerOptions.manager.diskCacheBytes);
            cache.Clear();
        }
        _impl->_scene.backgroundTiles.reset();
        if (!_impl->_tileLayer)
        {
            _impl->_tileLayerOptions.manager.memoryCache->Clear();
        }
        _impl->ReportTileState("cache cleared");
    }

    void MapView::CancelTileRequests() noexcept
    {
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->CancelPending();
        }
        _impl->ReportTileState("pending requests cancelled");
    }

    void MapView::LogDiagnostic(const std::string_view message) noexcept
    {
        try
        {
            const std::lock_guard lock(_impl->_diagnostics->mutex);
            if (!message.empty())
            {
                _impl->_diagnostics->messages.emplace_back(message);
                constexpr std::size_t kMaximumDiagnosticMessages = 2048;
                if (_impl->_diagnostics->messages.size() >
                    kMaximumDiagnosticMessages)
                {
                    _impl->_diagnostics->messages.pop_front();
                }
            }
        }
        catch (const std::exception& error)
        {
            ReportDiagnosticFailure(error.what());
        }
        catch (...)
        {
            ReportDiagnosticFailure(
                "Diagnostic queue update failed with a non-standard exception");
        }
    }

    std::vector<std::string> MapView::DrainDiagnostics()
    {
        std::lock_guard lock(_impl->_diagnostics->mutex);
        std::vector<std::string> messages;
        messages.reserve(_impl->_diagnostics->messages.size());
        while (!_impl->_diagnostics->messages.empty())
        {
            messages.push_back(
                std::move(_impl->_diagnostics->messages.front()));
            _impl->_diagnostics->messages.pop_front();
        }
        return messages;
    }

    void MapView::ClearDiagnostics() noexcept
    {
        try
        {
            const std::lock_guard lock(_impl->_diagnostics->mutex);
            _impl->_diagnostics->messages.clear();
        }
        catch (const std::exception& error)
        {
            ReportDiagnosticFailure(error.what());
        }
        catch (...)
        {
            ReportDiagnosticFailure(
                "Diagnostic queue clear failed with a non-standard exception");
        }
    }

    void MapView::SetProjection(mwg::Projection projection)
    {
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->CancelPending();
        }
        _impl->_map.SetProjection(std::move(projection));
    }

    void MapView::ClearProjection() noexcept
    {
        if (_impl->_tileLayer)
        {
            _impl->_tileLayer->CancelPending();
        }
        _impl->_map.ClearProjection();
    }

    LayerId MapView::AddLayerWithoutNotification(
        std::shared_ptr<VectorDataset> dataset,
        const int layerIndex,
        const std::optional<LayerDrawingOptions>& drawingOptions)
    {
        const std::optional<mwg::Projection> previousProjection =
            _impl->_map.Projection();
        const LayerId id = drawingOptions.has_value()
            ? _impl->_map.AddLayer(std::move(dataset), layerIndex, *drawingOptions)
            : _impl->_map.AddLayer(std::move(dataset), layerIndex);
        _impl->_sceneStale = true;
        if (!_impl->_viewport.HasView())
        {
            try
            {
                (void)FitToMap();
            }
            catch (...)
            {
                // Reading the extent failed; leave the map as it was.
                (void)RollbackLayerAdd(id, previousProjection);
                throw;
            }
        }
        return id;
    }

    LayerId MapView::AddLayer(std::shared_ptr<VectorDataset> dataset, const int layerIndex)
    {
        const LayerId id =
            AddLayerWithoutNotification(std::move(dataset), layerIndex);
        _impl->NotifyLayerChange({
            MapLayerChangeType::Added,
            id,
            0,
            static_cast<int>(_impl->_map.LayerCount()) - 1,
            true});
        return id;
    }

    LayerId MapView::AddLayer(
        std::shared_ptr<VectorDataset> dataset,
        const int layerIndex,
        const LayerDrawingOptions& drawingOptions)
    {
        const LayerId id = AddLayerWithoutNotification(
            std::move(dataset), layerIndex, drawingOptions);
        _impl->NotifyLayerChange({
            MapLayerChangeType::Added,
            id,
            0,
            static_cast<int>(_impl->_map.LayerCount()) - 1,
            true});
        return id;
    }

    LayerId MapView::AddLayer(std::shared_ptr<VectorDataset> dataset,
                             rendering::VectorRenderScene scene, const int layerIndex)
    {
        return AddLayer(
            std::move(dataset),
            std::make_shared<const rendering::VectorRenderScene>(std::move(scene)),
            layerIndex);
    }

    LayerId MapView::AddLayer(std::shared_ptr<VectorDataset> dataset,
                             std::shared_ptr<const rendering::VectorRenderScene> scene,
                             const int layerIndex)
    {
        return AddPreparedLayer(
            std::move(dataset), std::move(scene), layerIndex, std::nullopt);
    }

    LayerId MapView::AddLayer(
        std::shared_ptr<VectorDataset> dataset,
        std::shared_ptr<const rendering::VectorRenderScene> scene,
        const int layerIndex,
        const LayerDrawingOptions& drawingOptions)
    {
        return AddPreparedLayer(
            std::move(dataset),
            std::move(scene),
            layerIndex,
            drawingOptions);
    }

    LayerId MapView::AddPreparedLayer(
        std::shared_ptr<VectorDataset> dataset,
        std::shared_ptr<const rendering::VectorRenderScene> scene,
        const int layerIndex,
        const std::optional<LayerDrawingOptions>& drawingOptions)
    {
        if (scene == nullptr)
        {
            throw InvalidArgument("Layer scene must not be null");
        }
        if (scene->styles.empty())
        {
            throw InvalidArgument(
                "Layer scene must contain a default drawing style");
        }
        (void)Scene();
        const bool empty = scene->Empty();
        if (empty)
        {
            _impl->_scene.skippedLayers.reserve(_impl->_scene.skippedLayers.size() + 1);
        }
        else
        {
            _impl->_scene.layers.reserve(_impl->_scene.layers.size() + 1);
        }

        // Stage the cache node before AddLayer can change the map or pending
        // fit. Updating a node handle's key and inserting it later cannot allocate.
        std::map<LayerId, Impl::CachedLayerScene> staged;
        if (empty)
        {
            staged.emplace(LayerId{}, Impl::CachedLayerScene{
                rendering::SkippedLayer{
                    LayerId{}, rendering::LayerSkipReason::NoGeometry, {}},
                {}, true});
        }
        else
        {
            staged.emplace(LayerId{}, Impl::CachedLayerScene{
                rendering::LayerRenderScene{LayerId{}, scene},
                {}, true});
        }
        auto cachedScene = staged.extract(staged.begin());

        const std::optional<mwg::Projection> previousProjection =
            _impl->_map.Projection();
        std::optional<LayerId> addedId;
        try
        {
            addedId = drawingOptions.has_value()
                ? _impl->_map.AddLayer(
                    std::move(dataset), layerIndex, *drawingOptions)
                : _impl->_map.AddLayer(std::move(dataset), layerIndex);
            _impl->_sceneStale = true;
            const MapLayer* addedLayer =
                _impl->_map.FindLayer(*addedId);
            if (addedLayer == nullptr)
            {
                throw CoreError("The added map layer is missing");
            }
            scene = WithLayerDrawingOptions(
                scene, addedLayer->DrawingOptions());
            if (!_impl->_viewport.HasView())
            {
                (void)FitToMap();
            }
        }
        catch (...)
        {
            if (addedId.has_value())
            {
                (void)RollbackLayerAdd(*addedId, previousProjection);
            }
            throw;
        }
        const LayerId id = *addedId;
        const MapLayer& addedLayer = _impl->_map.Layer(
            static_cast<int>(_impl->_map.LayerCount()) - 1);
        cachedScene.key() = id;
        if (auto* drawable =
                std::get_if<rendering::LayerRenderScene>(
                    &cachedScene.mapped().scene))
        {
            drawable->scene = scene;
            drawable->drawingOptions = addedLayer.DrawingOptions();
        }
        if (empty)
        {
            std::get<rendering::SkippedLayer>(cachedScene.mapped().scene).layerId = id;
        }
        else
        {
            std::get<rendering::LayerRenderScene>(cachedScene.mapped().scene).layerId = id;
        }
        _impl->_layerScenes.insert(std::move(cachedScene));
        if (empty)
        {
            _impl->_scene.skippedLayers.push_back(
                {id, rendering::LayerSkipReason::NoGeometry, {}});
        }
        else
        {
            _impl->_scene.layers.push_back(
                {id, std::move(scene), addedLayer.DrawingOptions()});
        }
        _impl->_sceneStale = false;
        _impl->NotifyLayerChange({
            MapLayerChangeType::Added,
            id,
            0,
            static_cast<int>(_impl->_map.LayerCount()) - 1,
            true});
        return id;
    }

    bool MapView::RemoveLayer(const LayerId id) noexcept
    {
        const std::optional<int> oldPosition = _impl->_map.LayerPosition(id);
        if (!RemoveLayerWithoutNotification(id))
        {
            return false;
        }
        _impl->NotifyLayerChange({
            MapLayerChangeType::Removed,
            id,
            oldPosition.value_or(0),
            0,
            false});
        return true;
    }

    bool MapView::MoveLayer(const LayerId id, const int newPosition)
    {
        const std::optional<int> oldPosition = _impl->_map.LayerPosition(id);
        const MapLayer* layer = _impl->_map.FindLayer(id);
        if (!_impl->_map.MoveLayer(id, newPosition))
        {
            return false;
        }
        _impl->_sceneStale = true;
        _impl->NotifyLayerChange({
            MapLayerChangeType::Moved,
            id,
            oldPosition.value_or(0),
            newPosition,
            layer != nullptr && layer->IsVisible()});
        return true;
    }

    bool MapView::RollbackLayerAdd(
        const LayerId id,
        const std::optional<mwg::Projection>& previousProjection)
    {
        if (_impl->_map.FindLayer(id) == nullptr)
        {
            return false;
        }

        if (previousProjection.has_value())
        {
            _impl->_map.SetProjection(*previousProjection);
        }
        else
        {
            _impl->_map.ClearProjection();
        }
        return RemoveLayerWithoutNotification(id);
    }

    bool MapView::RemoveLayerWithoutNotification(
        const LayerId id) noexcept
    {
        if (!_impl->_map.RemoveLayer(id))
        {
            return false;
        }
        _impl->_layerScenes.erase(id);
        _impl->_sceneStale = true;
        return true;
    }

    bool MapView::ClearLayers() noexcept
    {
        if (_impl->_map.LayerCount() == 0)
        {
            return false;
        }
        _impl->_map.Clear();
        _impl->_layerScenes.clear();
        _impl->_sceneStale = true;
        _impl->NotifyLayerChange({MapLayerChangeType::Cleared});
        return true;
    }

    bool MapView::SetLayerVisible(const LayerId id, const bool visible) noexcept
    {
        const MapLayer* layer = _impl->_map.FindLayer(id);
        if (layer == nullptr || layer->IsVisible() == visible)
        {
            return false;
        }
        (void)_impl->_map.SetLayerVisible(id, visible);
        _impl->_sceneStale = true;
        _impl->NotifyLayerChange({
            MapLayerChangeType::VisibilityChanged,
            id,
            0,
            0,
            visible});
        return true;
    }

    bool MapView::SetLayerName(const LayerId id, std::string name)
    {
        if (!_impl->_map.SetLayerName(id, std::move(name)))
        {
            return false;
        }
        _impl->NotifyLayerChange({MapLayerChangeType::NameChanged, id});
        return true;
    }

    bool MapView::SetLayerDrawingOptions(
        const LayerId id,
        const LayerDrawingOptions& drawingOptions)
    {
        const LayerDrawingOptions requestedDrawingOptions = drawingOptions;
        auto cached = _impl->_layerScenes.find(id);
        std::shared_ptr<const rendering::VectorRenderScene> updatedScene;
        if (cached != _impl->_layerScenes.end())
        {
            if (const auto* drawable =
                    std::get_if<rendering::LayerRenderScene>(
                        &cached->second.scene))
            {
                updatedScene =
                    WithLayerDrawingOptions(
                        drawable->scene, requestedDrawingOptions);
            }
        }

        if (!_impl->_map.SetLayerDrawingOptions(
                id, requestedDrawingOptions))
        {
            return false;
        }

        if (updatedScene != nullptr)
        {
            auto* drawable =
                std::get_if<rendering::LayerRenderScene>(
                    &cached->second.scene);
            drawable->scene = updatedScene;
            drawable->drawingOptions = requestedDrawingOptions;
            for (rendering::LayerRenderScene& published :
                 _impl->_scene.layers)
            {
                if (published.layerId != id)
                {
                    continue;
                }
                published.scene = std::move(updatedScene);
                published.drawingOptions = requestedDrawingOptions;
                break;
            }
        }

        _impl->NotifyLayerChange({MapLayerChangeType::DrawingOptionsChanged, id});
        return true;
    }

    std::optional<CategoryId> MapView::AddCategory(
        const LayerId layerId,
        std::string name,
        std::string expression,
        const LayerDrawingOptions& drawingOptions,
        const bool isEnabled)
    {
        const std::optional<CategoryId> categoryId = _impl->_map.AddCategory(
            layerId,
            std::move(name),
            std::move(expression),
            drawingOptions,
            isEnabled);
        if (!categoryId.has_value())
        {
            return std::nullopt;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return categoryId;
    }

    bool MapView::RemoveCategory(
        const LayerId layerId,
        const CategoryId categoryId) noexcept
    {
        if (!_impl->_map.RemoveCategory(layerId, categoryId))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool MapView::ClearCategories(const LayerId layerId) noexcept
    {
        if (!_impl->_map.ClearCategories(layerId))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool MapView::MoveCategory(
        const LayerId layerId,
        const CategoryId categoryId,
        const int newPosition)
    {
        if (!_impl->_map.MoveCategory(layerId, categoryId, newPosition))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool MapView::SetCategoryName(
        const LayerId layerId,
        const CategoryId categoryId,
        std::string name)
    {
        if (!_impl->_map.SetCategoryName(
                layerId,
                categoryId,
                std::move(name)))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool MapView::SetCategoryExpression(
        const LayerId layerId,
        const CategoryId categoryId,
        std::string expression)
    {
        if (!_impl->_map.SetCategoryExpression(
                layerId,
                categoryId,
                std::move(expression)))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool MapView::SetCategoryDrawingOptions(
        const LayerId layerId,
        const CategoryId categoryId,
        const LayerDrawingOptions& drawingOptions)
    {
        if (!_impl->_map.SetCategoryDrawingOptions(
                layerId,
                categoryId,
                drawingOptions))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool MapView::SetCategoryEnabled(
        const LayerId layerId,
        const CategoryId categoryId,
        const bool isEnabled) noexcept
    {
        if (!_impl->_map.SetCategoryEnabled(
                layerId,
                categoryId,
                isEnabled))
        {
            return false;
        }
        (void)InvalidateLayerScene(layerId);
        _impl->NotifyLayerChange({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    MapLayerChangeObserverId MapView::AddLayerChangeObserver(
        MapLayerChangeObserver observer)
    {
        if (!observer)
        {
            throw InvalidArgument("Map view layer change observer must not be empty");
        }
        if (_impl->_lastObserverId ==
            std::numeric_limits<MapLayerChangeObserverId>::max())
        {
            throw CoreError("Map view layer observer identity space is exhausted");
        }
        const MapLayerChangeObserverId observerId = ++_impl->_lastObserverId;
        _impl->_observers.emplace_back(observerId, std::move(observer));
        return observerId;
    }

    bool MapView::RemoveLayerChangeObserver(
        const MapLayerChangeObserverId observerId) noexcept
    {
        const auto observer = std::find_if(
            _impl->_observers.begin(),
            _impl->_observers.end(),
            [observerId](const auto& entry)
            {
                return entry.first == observerId;
            });
        if (observer == _impl->_observers.end())
        {
            return false;
        }
        _impl->_observers.erase(observer);
        return true;
    }

    bool MapView::SetLayerDisplayProjection(
        const LayerId id,
        mwg::Projection projection)
    {
        if (!_impl->_map.SetLayerDisplayProjection(id, std::move(projection)))
        {
            return false;
        }
        (void)InvalidateLayerScene(id);
        return true;
    }

    bool MapView::ClearLayerDisplayProjection(const LayerId id) noexcept
    {
        if (!_impl->_map.ClearLayerDisplayProjection(id))
        {
            return false;
        }
        (void)InvalidateLayerScene(id);
        return true;
    }

    bool MapView::Resize(const int width, const int height)
    {
        Viewport& viewport = _impl->_viewport;
        const bool sizeChanged = viewport.Width() != width || viewport.Height() != height;
        viewport.SetSize(width, height);

        bool fitted = false;
        if (_impl->_pendingFit.has_value() && width > 0 && height > 0)
        {
            // Cleared first, so a layer removed in the meantime does not
            // leave the fit pending forever.
            const Impl::PendingFit pending = *_impl->_pendingFit;
            _impl->_pendingFit.reset();
            fitted = pending.layer.has_value()
                ? ZoomToLayer(*pending.layer, pending.padding)
                : FitToMap(pending.padding);
        }
        return sizeChanged || fitted;
    }

    bool MapView::FitToMap(const double paddingPixels)
    {
        return _impl->Fit(_impl->_map.GetExtent(), {std::nullopt, paddingPixels});
    }

    bool MapView::ZoomToLayer(const LayerId id, const double paddingPixels)
    {
        if (!std::isfinite(paddingPixels) || paddingPixels < 0.0)
        {
            throw InvalidArgument("Viewport padding must be a finite non-negative number");
        }
        const MapLayer* layer = _impl->_map.FindLayer(id);
        if (layer == nullptr)
        {
            _impl->_pendingFit.reset();
            return false;
        }
        return _impl->Fit(layer->GetExtent(), {id, paddingPixels});
    }

    bool MapView::ZoomIn(const double factor)
    {
        ValidateStepFactor(factor);
        return ViewChanged(_impl->_viewport.Zoom(factor));
    }

    bool MapView::ZoomOut(const double factor)
    {
        ValidateStepFactor(factor);
        return ViewChanged(_impl->_viewport.ZoomOut(factor));
    }

    bool MapView::ZoomAt(const ScreenPoint& anchor, const double factor)
    {
        return ViewChanged(_impl->_viewport.ZoomAt(anchor, factor));
    }

    bool MapView::Pan(const double deltaX, const double deltaY)
    {
        return ViewChanged(_impl->_viewport.Pan(deltaX, deltaY));
    }

    bool MapView::ViewChanged(const bool changed) noexcept
    {
        if (changed)
        {
            _impl->_pendingFit.reset();
        }
        return changed;
    }

    const rendering::MapRenderScene& MapView::Scene()
    {
        const Extent processingExtent = _impl->ViewportProcessingExtent();
        bool refreshScene = _impl->_sceneStale;
        if (!refreshScene)
        {
            for (int position = 0; position < _impl->_map.LayerCount(); ++position)
            {
                const MapLayer& layer = _impl->_map.Layer(position);
                if (!layer.IsVisible())
                {
                    continue;
                }
                const auto cached = _impl->_layerScenes.find(layer.Id());
                if (cached == _impl->_layerScenes.end() ||
                    !_impl->CacheCoversViewport(cached->second))
                {
                    refreshScene = true;
                    break;
                }
            }
        }

        if (refreshScene)
        {
            _impl->_sceneStale = true;
            rendering::MapRenderScene scene;
            scene.layers.reserve(static_cast<std::size_t>(_impl->_map.LayerCount()));
            scene.skippedLayers.reserve(static_cast<std::size_t>(_impl->_map.LayerCount()));

            for (int position = 0; position < _impl->_map.LayerCount(); ++position)
            {
                const MapLayer& layer = _impl->_map.Layer(position);
                if (!layer.IsVisible())
                {
                    scene.skippedLayers.push_back(
                        {layer.Id(), rendering::LayerSkipReason::Hidden, {}});
                    continue;
                }

                auto cached = _impl->_layerScenes.find(layer.Id());
                if (cached == _impl->_layerScenes.end() ||
                    !_impl->CacheCoversViewport(cached->second))
                {
                    diagnostics::PerformanceDiagnostics::IncrementCounter(
                        diagnostics::PerformanceCounter::SceneCacheMisses);
                    rendering::VectorRenderSceneOptions options;
                    const bool canFilter =
                        processingExtent.IsValid() &&
                        detail::VectorLayerAccess::HasFastSpatialFilter(layer.Source());
                    if (canFilter)
                    {
                        options.spatialFilter = processingExtent;
                    }
                    Impl::LayerScene layerScene =
                        rendering::detail::BuildLayerRenderScene(layer, options);
                    bool complete = processingExtent.IsValid() && !canFilter;
                    if (canFilter)
                    {
                        const auto* skipped =
                            std::get_if<rendering::SkippedLayer>(&layerScene);
                        if (skipped != nullptr &&
                            skipped->reason == rendering::LayerSkipReason::Failed)
                        {
                            layerScene =
                                rendering::detail::BuildLayerRenderScene(layer, {});
                            complete = true;
                        }
                    }
                    else if (const auto* skipped =
                                 std::get_if<rendering::SkippedLayer>(&layerScene);
                             skipped != nullptr &&
                             skipped->reason == rendering::LayerSkipReason::Failed)
                    {
                        complete = true;
                    }
                    cached = _impl->_layerScenes.insert_or_assign(
                        layer.Id(),
                        Impl::CachedLayerScene{
                            std::move(layerScene),
                            canFilter && !complete ? processingExtent : Extent{},
                            complete}).first;
                }
                else
                {
                    diagnostics::PerformanceDiagnostics::IncrementCounter(
                        diagnostics::PerformanceCounter::SceneCacheHits);
                }

                if (const auto* drawable =
                        std::get_if<rendering::LayerRenderScene>(&cached->second.scene))
                {
                    scene.layers.push_back(*drawable);
                }
                else
                {
                    scene.skippedLayers.push_back(
                        std::get<rendering::SkippedLayer>(cached->second.scene));
                }
            }

            _impl->_scene = std::move(scene);
            _impl->_sceneStale = false;
        }
        else if (diagnostics::PerformanceDiagnostics::IsEnabled())
        {
            std::int64_t hits = static_cast<std::int64_t>(_impl->_scene.layers.size());
            for (const rendering::SkippedLayer& layer : _impl->_scene.skippedLayers)
            {
                if (layer.reason != rendering::LayerSkipReason::Hidden)
                {
                    ++hits;
                }
            }
            diagnostics::PerformanceDiagnostics::IncrementCounter(
                diagnostics::PerformanceCounter::SceneCacheHits, hits);
        }
        const std::optional<mwg::Projection>& projection =
            _impl->_map.Projection();
        if (_impl->_tileLayerEnabled &&
            _impl->_tileLayerVisible &&
            projection.has_value() &&
            _impl->_viewport.IsValid())
        {
            if (!_impl->_tileLayer)
            {
                TileLayerOptions layerOptions = _impl->_tileLayerOptions;
                const auto [minimumLevel, maximumLevel] = ClampTileZoomRange(
                    _impl->_tileProvider,
                    layerOptions.minimumLevel,
                    layerOptions.maximumLevel,
                    true);
                layerOptions.minimumLevel = minimumLevel;
                layerOptions.maximumLevel = maximumLevel;
                _impl->_tileLayer = std::make_unique<TileLayer>(
                    _impl->_tileProvider,
                    layerOptions,
                    _impl->_tileHttpClient);
                _impl->_tileLayer->SetUpdateCallback(
                    _impl->_tileUpdateCallback,
                    _impl->_tileUpdateContext);
            }
            _impl->_scene.backgroundTiles =
                _impl->_tileLayer->Scene(_impl->_viewport, *projection);
            const std::optional<int> level =
                _impl->_tileLayer->SelectedMatrixLevel();
            _impl->ReportTileState(
                level.has_value()
                    ? "active; tile matrix selected"
                    : "active; no tile matrix level selected");
        }
        else
        {
            if (!_impl->_tileLayerEnabled)
            {
                _impl->ReportTileState("disabled");
            }
            else if (!_impl->_tileLayerVisible)
            {
                _impl->ReportTileState("hidden");
            }
            else if (!projection.has_value())
            {
                _impl->ReportTileState(
                    "inactive: the map projection is unknown");
            }
            else if (!_impl->_viewport.IsValid())
            {
                _impl->ReportTileState(
                    "inactive: the viewport has no valid view");
            }
            _impl->_scene.backgroundTiles.reset();
        }
        return _impl->_scene;
    }

    bool MapView::InvalidateScene() noexcept
    {
        _impl->_layerScenes.clear();
        _impl->_sceneStale = true;
        return true;
    }

    bool MapView::InvalidateLayerScene(const LayerId id) noexcept
    {
        if (_impl->_map.FindLayer(id) == nullptr)
        {
            return false;
        }
        _impl->_layerScenes.erase(id);
        _impl->_sceneStale = true;
        return true;
    }
}
