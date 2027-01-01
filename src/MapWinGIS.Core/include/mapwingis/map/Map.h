// SPDX-License-Identifier: MPL-2.0

/**
 * @file Map.h
 * @brief Declares the map model: an ordered collection of map layers.
 *
 * The map owns its layer collection and map-level layer state, such as
 * visibility, coordinate reference system, drawing options, feature
 * categories, and calculated extents. It holds no windowing, COM, or
 * rendering-backend state.
 *
 * Source coordinates remain immutable. A map layer can optionally assign a
 * display projection so its scene and extent are transformed without changing
 * the dataset on disk.
 */
#pragma once

#include <compare>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "mapwingis/core/Api.h"
#include "mapwingis/core/Extent.h"
#include "mapwingis/projection/Projection.h"
#include "mapwingis/rendering/LayerDrawingOptions.h"
#include "mapwingis/symbology/Category.h"

namespace mwg
{
    class Map;
    class VectorDataset;
    class VectorLayer;

    /// Stable identity of a layer within one Map.
    ///
    /// Assigned by Map::AddLayer, starting at 1 and increasing. An identity is
    /// never reused by the same map, not even after the layer is removed or
    /// the map is cleared, so a stale identity can never select another layer.
    /// The default value (0) identifies no layer.
    struct LayerId
    {
        std::uint64_t value = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept { return value != 0; }

        friend constexpr auto operator<=>(const LayerId&, const LayerId&) noexcept = default;
    };

    /// Which layers contribute to a map-level extent.
    enum class ExtentScope : int
    {
        /// Only visible layers. This is the extent used for zoom-to-map.
        VisibleLayers,
        /// All layers, including hidden ones.
        AllLayers,
    };

    /// One successful change to a map layer collection.
    enum class MapLayerChangeType : int
    {
        Added,
        Removed,
        Moved,
        VisibilityChanged,
        NameChanged,
        Cleared,
        DrawingOptionsChanged,
        CategoriesChanged,
    };

    /// Describes a layer change raised after the map has committed it.
    ///
    /// Added uses newPosition, Removed uses oldPosition, Moved uses both
    /// positions, VisibilityChanged uses visible, and the other types do not
    /// use those fields. Positions are 0-based and position 0 is the bottom
    /// layer. DrawingOptionsChanged is raised after the layer owns the new
    /// snapshot. CategoriesChanged is raised after one successful category
    /// collection mutation.
    struct MapLayerChange
    {
        MapLayerChangeType type;
        LayerId layerId{};
        int oldPosition = 0;
        int newPosition = 0;
        bool visible = false;
    };

    using MapLayerChangeObserverId = std::uint64_t;
    using MapLayerChangeObserver =
        std::function<void(const MapLayerChange&)>;

    /// One layer of a Map: a vector layer of a dataset plus map-level state.
    ///
    /// Owned by its Map. A MapLayer reference stays valid until that layer is
    /// removed, the map is cleared, or the map is destroyed; adding, removing,
    /// or clearing other layers does not invalidate it. The MapLayer shares
    /// ownership of its dataset, so the source layer stays valid for the
    /// MapLayer's lifetime even when the caller releases the dataset.
    ///
    /// Not thread-safe, consistent with VectorLayer.
    class MWG_CORE_API MapLayer
    {
    public:
        ~MapLayer();

        MapLayer(const MapLayer&) = delete;
        MapLayer& operator=(const MapLayer&) = delete;

        [[nodiscard]] LayerId Id() const noexcept;

        /// The vector layer displayed by this map layer.
        [[nodiscard]] VectorLayer& Source() const noexcept;

        /// The dataset that owns Source().
        [[nodiscard]] VectorDataset& Dataset() const noexcept;

        /// 0-based index of Source() within Dataset().
        [[nodiscard]] int SourceLayerIndex() const noexcept;

        /// Layers are visible when added. Change visibility through
        /// Map::SetLayerVisible.
        [[nodiscard]] bool IsVisible() const noexcept;

        /// Per-map display name. The default is the source layer name.
        [[nodiscard]] const std::string& Name() const noexcept;

        /// Stable map-layer drawing options. These are generated once for
        /// unstyled polygon layers and copied into later render scenes.
        [[nodiscard]] const LayerDrawingOptions& DrawingOptions() const noexcept;

        /// Ordered feature categories. External access is read-only; mutate
        /// categories through Map.
        [[nodiscard]] const CategoryCollection& Categories() const noexcept;

        /// Explicit display projection, or std::nullopt when the source CRS
        /// is used. Reprojection is display-only; editing remains in source
        /// coordinates.
        [[nodiscard]] const std::optional<mwg::Projection>& DisplayProjection() const noexcept;

        /// Extent in display coordinates, read from the source on every call
        /// so that edits are reflected. An explicit display projection uses a
        /// densified bounds transform. Empty when the layer has no geometry or
        /// its extent is not valid (see Extent::IsValid).
        /// May read the whole layer for formats that don't store an extent;
        /// the source layer caches the result.
        [[nodiscard]] Extent GetExtent() const;

    private:
        friend class Map;

        CategoryId AddCategory(
            std::string name,
            std::string expression,
            const LayerDrawingOptions& drawingOptions,
            bool isEnabled);
        bool RemoveCategory(CategoryId id) noexcept;
        bool ClearCategories() noexcept;
        bool MoveCategory(CategoryId id, int newPosition);
        bool SetCategoryName(CategoryId id, std::string name);
        bool SetCategoryExpression(CategoryId id, std::string expression);
        bool SetCategoryDrawingOptions(
            CategoryId id,
            const LayerDrawingOptions& drawingOptions);
        bool SetCategoryEnabled(CategoryId id, bool isEnabled) noexcept;

        class Impl;
        explicit MapLayer(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> _impl;
    };

    /// The map model: an ordered collection of layers and map-level state.
    ///
    /// Ordering: position 0 is the bottom layer, drawn first; the last
    /// position is the top layer, drawn last. AddLayer appends a layer on top.
    /// Positions shift when layers are removed, so use LayerId to refer to a
    /// layer over time.
    ///
    /// Projection: the first added layer with a readable CRS sets the map projection.
    /// It persists after layers are removed or cleared until explicitly
    /// changed with SetProjection or ClearProjection.
    ///
    /// Duplicates: the same source layer may be added more than once. Each
    /// addition is a separate map layer with its own identity and state.
    ///
    /// Extents: map-level extents are computed from the layers on every call,
    /// so they reflect visibility changes, added and removed layers, and edits
    /// to source geometry without explicit invalidation. Layers whose extent
    /// is empty or not valid are ignored. A map without any valid layer extent
    /// reports an empty Extent.
    ///
    /// Not thread-safe; see VectorLayer.
    class MWG_CORE_API Map
    {
    public:
        Map();
        ~Map();

        Map(const Map&) = delete;
        Map& operator=(const Map&) = delete;

        /// Adds layer layerIndex of dataset on top of the map and returns its
        /// new identity. The map shares ownership of the dataset; the dataset
        /// is released when its last map layer is removed and no other owner
        /// remains.
        /// When the map has no projection, it tries to adopt the layer's CRS.
        /// An unreadable CRS is reported as a warning and is not adopted.
        /// \throws InvalidArgument when dataset is null or layerIndex is out of
        ///         range.
        /// \throws CoreError when the map has exhausted its layer identity space.
        LayerId AddLayer(std::shared_ptr<VectorDataset> dataset, int layerIndex = 0);

        /// Adds a layer with explicit drawing options. The options are retained
        /// unchanged instead of generating defaults.
        /// \throws InvalidArgument when the dataset is null, layerIndex is out
        ///         of range, or the options contain invalid dimensions.
        /// \throws CoreError when the map has exhausted its layer identity space.
        LayerId AddLayer(
            std::shared_ptr<VectorDataset> dataset,
            int layerIndex,
            const LayerDrawingOptions& drawingOptions);

        /// Removes the layer with this identity. Returns false, and changes
        /// nothing, when the map has no such layer.
        bool RemoveLayer(LayerId id) noexcept;

        /// Moves a layer to a 0-based drawing position. Position 0 is the
        /// bottom. Returns false for an unknown identity or a same-position
        /// move. References to every MapLayer remain valid.
        /// \throws InvalidArgument when newPosition is out of range.
        bool MoveLayer(LayerId id, int newPosition);

        /// Removes all layers. Raises no change notification when already
        /// empty. Identities of removed layers are not reused.
        void Clear() noexcept;

        /// The current map projection, or std::nullopt if none was set or adopted.
        [[nodiscard]] const std::optional<mwg::Projection>& Projection() const noexcept;

        /// Replaces the map projection without transforming layer coordinates.
        /// \throws InvalidArgument when projection is empty.
        void SetProjection(mwg::Projection projection);

        /// Clears the map projection. The next added layer with a readable
        /// CRS can set it again. Existing layers are not consulted.
        void ClearProjection() noexcept;

        [[nodiscard]] int LayerCount() const noexcept;

        /// Layer at a 0-based position; see the ordering rules above.
        /// \throws InvalidArgument when position is out of range.
        [[nodiscard]] const MapLayer& Layer(int position) const;

        /// nullptr when the map has no layer with this identity.
        [[nodiscard]] const MapLayer* FindLayer(LayerId id) const noexcept;

        /// Current 0-based position of a layer, or std::nullopt when the map
        /// has no layer with this identity.
        [[nodiscard]] std::optional<int> LayerPosition(LayerId id) const noexcept;

        /// Shows or hides a layer. Returns false when the map has no such
        /// layer or the visibility is already the requested value.
        bool SetLayerVisible(LayerId id, bool visible) noexcept;

        /// Overrides the map-level display name without changing the source.
        /// Returns false for an unknown identity or an unchanged name.
        /// \throws InvalidArgument when name is empty.
        bool SetLayerName(LayerId id, std::string name);

        /// Replaces one layer's complete drawing-options snapshot. Returns
        /// false for an unknown identity or unchanged options. A successful
        /// change is visible to observers before the method returns.
        /// \throws InvalidArgument when the options contain invalid dimensions.
        bool SetLayerDrawingOptions(
            LayerId id,
            const LayerDrawingOptions& drawingOptions);

        /// Adds a category at the end of the layer's category priority order
        /// (lowest evaluation priority).
        /// Returns std::nullopt for an unknown layer.
        /// \throws InvalidArgument when the name is empty or drawing options
        ///         contain invalid dimensions.
        /// \throws CoreError when the expression does not compile or the
        ///         layer's category identity space is exhausted.
        [[nodiscard]] std::optional<CategoryId> AddCategory(
            LayerId layerId,
            std::string name,
            std::string expression,
            const LayerDrawingOptions& drawingOptions = LayerDrawingOptions{},
            bool isEnabled = true);

        /// Removes one category. Returns false for an unknown layer or
        /// category.
        bool RemoveCategory(LayerId layerId, CategoryId categoryId) noexcept;

        /// Removes all categories from one layer. Returns false for an unknown
        /// layer or a layer with no categories.
        bool ClearCategories(LayerId layerId) noexcept;

        /// Moves a category to a 0-based priority position. Position 0 is
        /// evaluated first. Returns false for an unknown layer or category,
        /// or a same-position move.
        /// \throws InvalidArgument when newPosition is out of range.
        bool MoveCategory(
            LayerId layerId,
            CategoryId categoryId,
            int newPosition);

        /// Renames a category. Duplicate names are allowed.
        /// Returns false for an unknown layer/category or an unchanged name.
        /// \throws InvalidArgument when name is empty.
        bool SetCategoryName(
            LayerId layerId,
            CategoryId categoryId,
            std::string name);

        /// Replaces and compiles a category expression before committing it.
        /// Returns false for an unknown layer/category or unchanged expression.
        /// \throws CoreError when the expression does not compile.
        bool SetCategoryExpression(
            LayerId layerId,
            CategoryId categoryId,
            std::string expression);

        /// Replaces one category's complete drawing-options snapshot.
        /// Returns false for an unknown layer/category or unchanged options.
        /// \throws InvalidArgument when options contain invalid dimensions.
        bool SetCategoryDrawingOptions(
            LayerId layerId,
            CategoryId categoryId,
            const LayerDrawingOptions& drawingOptions);

        /// Enables or disables a category. Returns false for an unknown
        /// layer/category or an unchanged enabled state.
        bool SetCategoryEnabled(
            LayerId layerId,
            CategoryId categoryId,
            bool isEnabled) noexcept;

        /// Adds an observer and returns its subscription identity.
        /// Notifications run synchronously on the mutating thread after one
        /// successful operation, in call order. The map is not thread-safe.
        /// Observer exceptions cannot escape into the map operation. Reentrant
        /// map mutation, subscription, and unsubscription are unsupported.
        /// \throws InvalidArgument when observer is empty.
        /// \throws CoreError when the observer identity space is exhausted.
        [[nodiscard]] MapLayerChangeObserverId AddLayerChangeObserver(
            MapLayerChangeObserver observer);

        /// Removes a subscription. Returns false for an unknown identity.
        bool RemoveLayerChangeObserver(MapLayerChangeObserverId observerId) noexcept;

        /// Sets a display-only projection for one layer. The stored dataset is
        /// not changed. Setting the source projection restores the default.
        /// Projectionless layers cannot be reprojected.
        /// Returns false for an unknown identity or an unchanged display CRS.
        /// \throws InvalidArgument when projection is empty or the source has
        ///         no readable projection.
        /// \throws CoreError when the source projection cannot be read.
        bool SetLayerDisplayProjection(LayerId id, mwg::Projection projection);

        /// Restores the source projection for display. Returns false for an
        /// unknown identity or a layer already using its source projection.
        bool ClearLayerDisplayProjection(LayerId id) noexcept;

        /// Union of the valid extents of the layers in scope, or an empty
        /// Extent when none of them has a valid extent. Deterministic for a
        /// given set of layer extents. Reads each layer's extent; see
        /// MapLayer::GetExtent for the cost.
        [[nodiscard]] Extent GetExtent(ExtentScope scope = ExtentScope::VisibleLayers) const;

    private:
        class Impl;
        std::unique_ptr<Impl> _impl;
    };
}
