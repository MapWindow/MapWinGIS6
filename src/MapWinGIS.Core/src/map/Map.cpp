// SPDX-License-Identifier: MPL-2.0

/**
 * @file Map.cpp
 * @brief Implements the map model, layer styles, categories, and extents.
 */
#include "mapwingis/map/Map.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "internal/CategoryCollectionAccess.h"
#include "internal/LayerDrawingOptionsValidation.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/vector/VectorDataset.h"

namespace mwg
{
    namespace
    {
        constexpr std::uint8_t kPastelFillTransparency = 204;
        constexpr std::uint8_t kPastelOutlineTransparency = 230;

        [[nodiscard]] double HueDistance(const double first, const double second) noexcept
        {
            const double distance = std::abs(first - second);
            return std::min(distance, 1.0 - distance);
        }

        [[nodiscard]] RgbColor HslToRgb(
            const double hue,
            const double saturation,
            const double lightness) noexcept
        {
            const double chroma = (1.0 - std::abs(2.0 * lightness - 1.0)) * saturation;
            const double segment = hue * 6.0;
            const double secondary = chroma * (1.0 - std::abs(std::fmod(segment, 2.0) - 1.0));
            double red = 0.0;
            double green = 0.0;
            double blue = 0.0;
            if (segment < 1.0)
            {
                red = chroma;
                green = secondary;
            }
            else if (segment < 2.0)
            {
                red = secondary;
                green = chroma;
            }
            else if (segment < 3.0)
            {
                green = chroma;
                blue = secondary;
            }
            else if (segment < 4.0)
            {
                green = secondary;
                blue = chroma;
            }
            else if (segment < 5.0)
            {
                red = secondary;
                blue = chroma;
            }
            else
            {
                red = chroma;
                blue = secondary;
            }
            const double match = lightness - chroma / 2.0;
            const auto channel = [match](const double value)
            {
                return static_cast<std::uint8_t>(
                    std::clamp(std::lround((value + match) * 255.0), 0L, 255L));
            };
            return {channel(red), channel(green), channel(blue)};
        }

    }

    class MapLayer::Impl
    {
    public:
        Impl(
            const LayerId id,
            std::shared_ptr<VectorDataset> dataset,
            const int sourceLayerIndex,
            LayerDrawingOptions drawingOptions)
            : _id(id),
              _dataset(std::move(dataset)),
              _source(&_dataset->Layer(sourceLayerIndex)),
              _sourceLayerIndex(sourceLayerIndex),
              _name(_source->Name()),
              _drawingOptions(std::move(drawingOptions)),
              _categories(detail::CategoryCollectionAccess::Create(*_source))
        {
        }

        LayerId _id;
        std::shared_ptr<VectorDataset> _dataset;
        VectorLayer* _source;
        int _sourceLayerIndex;
        bool _visible = true;
        std::string _name;
        LayerDrawingOptions _drawingOptions;
        std::unique_ptr<CategoryCollection> _categories;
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

    const LayerDrawingOptions& MapLayer::DrawingOptions() const noexcept
    {
        return _impl->_drawingOptions;
    }

    const CategoryCollection& MapLayer::Categories() const noexcept
    {
        return *_impl->_categories;
    }

    CategoryId MapLayer::AddCategory(
        std::string name,
        std::string expression,
        const LayerDrawingOptions& drawingOptions,
        const bool isEnabled)
    {
        return _impl->_categories->Add(
            std::move(name),
            std::move(expression),
            drawingOptions,
            isEnabled);
    }

    bool MapLayer::RemoveCategory(const CategoryId id) noexcept
    {
        return _impl->_categories->Remove(id);
    }

    bool MapLayer::ClearCategories() noexcept
    {
        return _impl->_categories->Clear();
    }

    bool MapLayer::MoveCategory(
        const CategoryId id,
        const int newPosition)
    {
        return _impl->_categories->Move(id, newPosition);
    }

    bool MapLayer::SetCategoryName(
        const CategoryId id,
        std::string name)
    {
        return _impl->_categories->SetName(id, std::move(name));
    }

    bool MapLayer::SetCategoryExpression(
        const CategoryId id,
        std::string expression)
    {
        return _impl->_categories->SetExpression(
            id,
            std::move(expression));
    }

    bool MapLayer::SetCategoryDrawingOptions(
        const CategoryId id,
        const LayerDrawingOptions& drawingOptions)
    {
        return _impl->_categories->SetDrawingOptions(id, drawingOptions);
    }

    bool MapLayer::SetCategoryEnabled(
        const CategoryId id,
        const bool isEnabled) noexcept
    {
        return _impl->_categories->SetEnabled(id, isEnabled);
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
        std::mt19937 _random{
            static_cast<std::mt19937::result_type>(
                std::chrono::steady_clock::now().time_since_epoch().count())};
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

        LayerDrawingOptions options;
        if (BaseShapeType(dataset->Layer(layerIndex).Type()) == ShapeType::Polygon)
        {
            std::uniform_real_distribution<double> hueDistribution(0.0, 1.0);
            std::uniform_real_distribution<double> saturationDistribution(0.35, 0.55);
            std::uniform_real_distribution<double> lightnessDistribution(0.75, 0.88);
            double selectedHue = hueDistribution(_impl->_random);
            const double selectedSaturation = saturationDistribution(_impl->_random);
            const double selectedLightness = lightnessDistribution(_impl->_random);
            std::vector<double> existingHues;
            existingHues.reserve(_impl->_layers.size());
            for (const std::unique_ptr<MapLayer>& existing : _impl->_layers)
            {
                if (BaseShapeType(existing->Source().Type()) == ShapeType::Polygon)
                {
                    const RgbColor color = existing->DrawingOptions().fillColor;
                    const double red = static_cast<double>(color.red) / 255.0;
                    const double green = static_cast<double>(color.green) / 255.0;
                    const double blue = static_cast<double>(color.blue) / 255.0;
                    const double maximum = std::max({red, green, blue});
                    const double minimum = std::min({red, green, blue});
                    const double delta = maximum - minimum;
                    if (delta != 0.0)
                    {
                        double hue = maximum == red
                            ? std::fmod((green - blue) / delta, 6.0)
                            : maximum == green
                                ? (blue - red) / delta + 2.0
                                : (red - green) / delta + 4.0;
                        hue /= 6.0;
                        existingHues.push_back(hue < 0.0 ? hue + 1.0 : hue);
                    }
                }
            }

            if (!existingHues.empty())
            {
                double bestDistance = -1.0;
                for (int attempt = 0; attempt < 32; ++attempt)
                {
                    const double hue = hueDistribution(_impl->_random);
                    double nearest = 1.0;
                    for (const double existing : existingHues)
                    {
                        nearest = std::min(nearest, HueDistance(hue, existing));
                    }
                    if (nearest > bestDistance)
                    {
                        bestDistance = nearest;
                        selectedHue = hue;
                    }
                }
            }

            options.fillColor = HslToRgb(
                selectedHue, selectedSaturation, selectedLightness);
            options.outlineColor = HslToRgb(
                selectedHue,
                std::min(0.65, selectedSaturation + 0.10),
                std::max(0.35, selectedLightness - 0.24));
            options.fillTransparency = kPastelFillTransparency;
            options.outlineTransparency = kPastelOutlineTransparency;
        }
        return AddLayer(std::move(dataset), layerIndex, options);
    }

    LayerId Map::AddLayer(
        std::shared_ptr<VectorDataset> dataset,
        const int layerIndex,
        const LayerDrawingOptions& drawingOptions)
    {
        detail::ValidateDrawingOptions(drawingOptions);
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
            new MapLayer(std::make_unique<MapLayer::Impl>(
                id, std::move(dataset), layerIndex, drawingOptions)));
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

    bool Map::SetLayerDrawingOptions(
        const LayerId id,
        const LayerDrawingOptions& drawingOptions)
    {
        const auto layer = _impl->Find(id);
        if (layer == _impl->_layers.end())
        {
            return false;
        }
        detail::ValidateDrawingOptions(drawingOptions);
        if ((*layer)->_impl->_drawingOptions == drawingOptions)
        {
            return false;
        }

        (*layer)->_impl->_drawingOptions = drawingOptions;
        _impl->Notify({MapLayerChangeType::DrawingOptionsChanged, id});
        return true;
    }

    std::optional<CategoryId> Map::AddCategory(
        const LayerId layerId,
        std::string name,
        std::string expression,
        const LayerDrawingOptions& drawingOptions,
        const bool isEnabled)
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end())
        {
            return std::nullopt;
        }
        const CategoryId id = (*layer)->AddCategory(
            std::move(name),
            std::move(expression),
            drawingOptions,
            isEnabled);
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return id;
    }

    bool Map::RemoveCategory(
        const LayerId layerId,
        const CategoryId categoryId) noexcept
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end() ||
            !(*layer)->RemoveCategory(categoryId))
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool Map::ClearCategories(const LayerId layerId) noexcept
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end() ||
            !(*layer)->ClearCategories())
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool Map::MoveCategory(
        const LayerId layerId,
        const CategoryId categoryId,
        const int newPosition)
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end())
        {
            return false;
        }
        if (!(*layer)->MoveCategory(categoryId, newPosition))
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool Map::SetCategoryName(
        const LayerId layerId,
        const CategoryId categoryId,
        std::string name)
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end() ||
            !(*layer)->SetCategoryName(
                categoryId,
                std::move(name)))
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool Map::SetCategoryExpression(
        const LayerId layerId,
        const CategoryId categoryId,
        std::string expression)
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end() ||
            !(*layer)->SetCategoryExpression(
                categoryId,
                std::move(expression)))
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool Map::SetCategoryDrawingOptions(
        const LayerId layerId,
        const CategoryId categoryId,
        const LayerDrawingOptions& drawingOptions)
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end() ||
            !(*layer)->SetCategoryDrawingOptions(
                categoryId,
                drawingOptions))
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
        return true;
    }

    bool Map::SetCategoryEnabled(
        const LayerId layerId,
        const CategoryId categoryId,
        const bool isEnabled) noexcept
    {
        const auto layer = _impl->Find(layerId);
        if (layer == _impl->_layers.end() ||
            !(*layer)->SetCategoryEnabled(
                categoryId,
                isEnabled))
        {
            return false;
        }
        _impl->Notify({MapLayerChangeType::CategoriesChanged, layerId});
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
