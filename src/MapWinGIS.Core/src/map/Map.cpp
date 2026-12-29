// SPDX-License-Identifier: MPL-2.0

/**
 * @file Map.cpp
 * @brief Implements the map model, its layer collection, and extent aggregation.
 */
#include "mapwingis/map/Map.h"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/vector/VectorDataset.h"

namespace mwg
{
    class MapLayer::Impl
    {
    public:
        Impl(const LayerId id, std::shared_ptr<VectorDataset> dataset, const int sourceLayerIndex)
            : _id(id),
              _dataset(std::move(dataset)),
              _source(&_dataset->Layer(sourceLayerIndex)),
              _sourceLayerIndex(sourceLayerIndex),
              _name(_source->Name())
        {
        }

        LayerId _id;
        std::shared_ptr<VectorDataset> _dataset;
        VectorLayer* _source;
        int _sourceLayerIndex;
        bool _visible = true;
        std::string _name;
        std::optional<mwg::Projection> _displayProjection;
    };

    MapLayer::MapLayer(std::unique_ptr<Impl> impl)
        : _impl(std::move(impl))
    {
    }

    MapLayer::~MapLayer() = default;

    LayerId MapLayer::Id() const noexcept
    {
        return _impl->_id;
    }

    VectorLayer& MapLayer::Source() const noexcept
    {
        return *_impl->_source;
    }

    VectorDataset& MapLayer::Dataset() const noexcept
    {
        return *_impl->_dataset;
    }

    int MapLayer::SourceLayerIndex() const noexcept
    {
        return _impl->_sourceLayerIndex;
    }

    bool MapLayer::IsVisible() const noexcept
    {
        return _impl->_visible;
    }

    const std::string& MapLayer::Name() const noexcept
    {
        return _impl->_name;
    }

    const std::optional<mwg::Projection>& MapLayer::DisplayProjection() const noexcept
    {
        return _impl->_displayProjection;
    }

    Extent MapLayer::GetExtent() const
    {
        const Extent extent = _impl->_source->GetExtent();
        if (!extent.IsValid() || !_impl->_displayProjection.has_value())
        {
            return extent.IsValid() ? extent : Extent{};
        }

        const Projection sourceProjection = _impl->_source->Projection();
        if (sourceProjection.IsEmpty())
        {
            throw CoreError("Cannot transform an extent from a projectionless source");
        }
        if (sourceProjection.IsSame(*_impl->_displayProjection))
        {
            return extent;
        }

        Extent transformed;
        const ProjectionTransform transform =
            sourceProjection.TransformTo(*_impl->_displayProjection);
        if (!transform.TransformBounds(extent, transformed) ||
            !transformed.IsValid())
        {
            throw CoreError("Cannot transform vector layer extent");
        }
        return transformed;
    }

    class Map::Impl
    {
    public:
        [[nodiscard]] std::vector<std::unique_ptr<MapLayer>>::const_iterator Find(
            const LayerId id) const noexcept
        {
            return std::find_if(
                _layers.begin(),
                _layers.end(),
                [id](const std::unique_ptr<MapLayer>& layer)
                {
                    return layer->Id() == id;
                });
        }

        void Notify(const MapLayerChange& change) noexcept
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
                    try
                    {
                        GdalEnvironment::ReportDiagnostic(
                            LogLevel::Warning,
                            std::string("Map layer change observer failed: ") +
                                error.what());
                    }
                    catch (...)
                    {
                    }
                }
                catch (...)
                {
                    try
                    {
                        GdalEnvironment::ReportDiagnostic(
                            LogLevel::Warning,
                            "Map layer change observer failed with a non-standard exception.");
                    }
                    catch (...)
                    {
                    }
                }
            }
        }

        // unique_ptr elements keep MapLayer addresses stable while the
        // vector reorders or reallocates.
        std::vector<std::unique_ptr<MapLayer>> _layers;
        std::uint64_t _lastId = 0;
        std::vector<std::pair<MapLayerChangeObserverId, MapLayerChangeObserver>> _observers;
        MapLayerChangeObserverId _lastObserverId = 0;
        std::optional<mwg::Projection> _projection;
    };

    Map::Map()
        : _impl(std::make_unique<Impl>())
    {
    }

    Map::~Map() = default;

    LayerId Map::AddLayer(std::shared_ptr<VectorDataset> dataset, const int layerIndex)
    {
        if (dataset == nullptr)
        {
            throw InvalidArgument("Cannot add a layer without a dataset");
        }
        if (layerIndex < 0 || layerIndex >= dataset->LayerCount())
        {
            throw InvalidArgument("Dataset layer index out of range: " + std::to_string(layerIndex));
        }
        if (_impl->_lastId == std::numeric_limits<std::uint64_t>::max())
        {
            throw CoreError("Map layer identity space is exhausted");
        }

        const LayerId id{_impl->_lastId + 1};
        mwg::Projection layerProjection;
        if (!_impl->_projection.has_value())
        {
            const VectorLayer& source = dataset->Layer(layerIndex);
            try
            {
                layerProjection = source.Projection();
            }
            catch (const CoreError& error)
            {
                GdalEnvironment::ReportDiagnostic(
                    LogLevel::Warning,
                    std::string("Cannot adopt vector layer projection: ") + error.what());
            }
        }
        auto layer = std::unique_ptr<MapLayer>(
            new MapLayer(std::make_unique<MapLayer::Impl>(id, std::move(dataset), layerIndex)));
        _impl->_layers.push_back(std::move(layer));
        _impl->_lastId = id.value;
        if (!_impl->_projection.has_value() && !layerProjection.IsEmpty())
        {
            _impl->_projection = std::move(layerProjection);
        }
        _impl->Notify({
            MapLayerChangeType::Added,
            id,
            0,
            static_cast<int>(_impl->_layers.size()) - 1,
            true});
        return id;
    }

    bool Map::RemoveLayer(const LayerId id) noexcept
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return false;
        }

        const int position = static_cast<int>(layer - _impl->_layers.begin());
        _impl->_layers.erase(layer);
        _impl->Notify({
            MapLayerChangeType::Removed,
            id,
            position,
            0,
            false});
        return true;
    }

    bool Map::MoveLayer(const LayerId id, const int newPosition)
    {
        if (newPosition < 0 || newPosition >= LayerCount())
        {
            throw InvalidArgument("Map layer position out of range: " +
                                  std::to_string(newPosition));
        }
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return false;
        }

        const int oldPosition = static_cast<int>(layer - _impl->_layers.begin());
        if (oldPosition == newPosition)
        {
            return false;
        }
        auto selected = std::move(
            _impl->_layers[static_cast<std::size_t>(oldPosition)]);
        const bool visible = selected->IsVisible();
        (void)_impl->_layers.erase(
            _impl->_layers.begin() + static_cast<std::ptrdiff_t>(oldPosition));
        _impl->_layers.insert(
            _impl->_layers.begin() + static_cast<std::ptrdiff_t>(newPosition),
            std::move(selected));
        _impl->Notify({
            MapLayerChangeType::Moved,
            id,
            oldPosition,
            newPosition,
            visible});
        return true;
    }

    void Map::Clear() noexcept
    {
        if (_impl->_layers.empty())
        {
            return;
        }
        _impl->_layers.clear();
        _impl->Notify({MapLayerChangeType::Cleared});
    }

    const std::optional<mwg::Projection>& Map::Projection() const noexcept
    {
        return _impl->_projection;
    }

    void Map::SetProjection(mwg::Projection projection)
    {
        if (projection.IsEmpty())
        {
            throw InvalidArgument("Cannot set an empty map projection");
        }
        _impl->_projection = std::move(projection);
    }

    void Map::ClearProjection() noexcept
    {
        _impl->_projection.reset();
    }

    int Map::LayerCount() const noexcept
    {
        return static_cast<int>(_impl->_layers.size());
    }

    const MapLayer& Map::Layer(const int position) const
    {
        if (position < 0 || position >= LayerCount())
        {
            throw InvalidArgument("Map layer position out of range: " + std::to_string(position));
        }
        return *_impl->_layers[static_cast<std::size_t>(position)];
    }

    const MapLayer* Map::FindLayer(const LayerId id) const noexcept
    {
        const auto layer = _impl->Find(id);
        return layer != _impl->_layers.end() ? layer->get() : nullptr;
    }

    std::optional<int> Map::LayerPosition(const LayerId id) const noexcept
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return std::nullopt;
        }
        return static_cast<int>(layer - _impl->_layers.begin());
    }

    bool Map::SetLayerVisible(const LayerId id, const bool visible) noexcept
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return false;
        }

        if ((*layer)->_impl->_visible == visible)
        {
            return false;
        }
        (*layer)->_impl->_visible = visible;
        _impl->Notify({
            MapLayerChangeType::VisibilityChanged,
            id,
            0,
            0,
            visible});
        return true;
    }

    bool Map::SetLayerName(const LayerId id, std::string name)
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return false;
        }
        if (name.empty())
        {
            throw InvalidArgument("Cannot set an empty map layer display name");
        }
        if ((*layer)->_impl->_name == name)
        {
            return false;
        }
        (*layer)->_impl->_name = std::move(name);
        _impl->Notify({MapLayerChangeType::NameChanged, id});
        return true;
    }

    MapLayerChangeObserverId Map::AddLayerChangeObserver(
        MapLayerChangeObserver observer)
    {
        if (!observer)
        {
            throw InvalidArgument("Map layer change observer must not be empty");
        }
        if (_impl->_lastObserverId ==
            std::numeric_limits<MapLayerChangeObserverId>::max())
        {
            throw CoreError("Map layer observer identity space is exhausted");
        }
        const MapLayerChangeObserverId observerId = ++_impl->_lastObserverId;
        _impl->_observers.emplace_back(observerId, std::move(observer));
        return observerId;
    }

    bool Map::RemoveLayerChangeObserver(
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

    bool Map::SetLayerDisplayProjection(
        const LayerId id,
        mwg::Projection projection)
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return false;
        }
        if (projection.IsEmpty())
        {
            throw InvalidArgument("Cannot set an empty layer display projection");
        }

        const mwg::Projection sourceProjection = (*layer)->Source().Projection();
        if (sourceProjection.IsEmpty())
        {
            throw InvalidArgument("Cannot reproject a vector layer without a source projection");
        }
        if (sourceProjection.IsSame(projection))
        {
            return ClearLayerDisplayProjection(id);
        }
        if ((*layer)->_impl->_displayProjection.has_value() &&
            (*layer)->_impl->_displayProjection->IsSame(projection))
        {
            return false;
        }
        (*layer)->_impl->_displayProjection = std::move(projection);
        return true;
    }

    bool Map::ClearLayerDisplayProjection(const LayerId id) noexcept
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end() ||
            !(*layer)->_impl->_displayProjection.has_value())
        {
            return false;
        }
        (*layer)->_impl->_displayProjection.reset();
        return true;
    }

    Extent Map::GetExtent(const ExtentScope scope) const
    {
        Extent combined;
        for (const std::unique_ptr<MapLayer>& layer : _impl->_layers)
        {
            if (scope == ExtentScope::VisibleLayers && !layer->IsVisible())
            {
                continue;
            }
            combined = combined.Union(layer->GetExtent());
        }
        return combined;
    }
}
