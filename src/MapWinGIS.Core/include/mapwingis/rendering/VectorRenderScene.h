// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorRenderScene.h
 * @brief Declares backend-neutral point, polyline, and polygon render data.
 *
 * Stores scene coordinates and multipart ranges in flat buffers. Borrowed
 * views let renderers read them without per-geometry allocations. Feature
 * ranges associate the stored geometry and resolved drawing style with each
 * source feature. Fill meshes are prepared only when explicitly requested.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

#include "mapwingis/core/Api.h"
#include "mapwingis/core/Extent.h"
#include "mapwingis/rendering/LayerDrawingOptions.h"

namespace mwg
{
    class VectorDataset;
    class VectorLayer;

    namespace rendering
    {
        /// A two-dimensional scene coordinate. Standalone vector scenes use
        /// source coordinates; map layer scenes may use a display projection.
        struct Point
        {
            double x;
            double y;
        };

        /// One closed polygon boundary, including its exterior or an interior hole.
        using Ring = std::vector<Point>;

        /// A polygon and its rings. The first ring is the exterior boundary.
        using Polygon = std::vector<Ring>;

        /// A contiguous range within one of the scene's flat geometry stores.
        struct GeometryRange
        {
            std::size_t offset;
            std::size_t count;
        };

        /// Owned flat coordinates and one range for each polyline part.
        ///
        /// Copies own their storage. Feature grouping is recorded separately
        /// in VectorRenderScene::features, so a source feature can contain any
        /// number of parts. Not thread-safe. Part access throws InvalidArgument
        /// for an out-of-range index, including front() on an empty buffer.
        class MWG_CORE_API PolylineBuffer
        {
        public:
            PolylineBuffer() = default;
            PolylineBuffer(const PolylineBuffer&) = default;
            PolylineBuffer(PolylineBuffer&&) noexcept = default;
            PolylineBuffer& operator=(PolylineBuffer other) noexcept;

            [[nodiscard]] std::size_t size() const noexcept { return _parts.size(); }
            [[nodiscard]] bool empty() const noexcept { return _parts.empty(); }
            [[nodiscard]] std::span<const Point> operator[](std::size_t index) const;
            [[nodiscard]] std::span<const Point> front() const { return (*this)[0]; }
            [[nodiscard]] std::span<const Point> Coordinates() const noexcept
            {
                return _coordinates;
            }
            [[nodiscard]] std::span<Point> Coordinates() noexcept
            {
                return _coordinates;
            }
            [[nodiscard]] std::span<const GeometryRange> Parts() const noexcept
            {
                return _parts;
            }

            /// Appends parts without retaining the input. partEnds contains
            /// nondecreasing exclusive coordinate ends, including the final
            /// coordinates.size(). Empty parts are allowed.
            /// Input spans must not refer to this buffer's storage.
            /// \throws InvalidArgument when partEnds does not partition coordinates.
            /// \throws std::bad_alloc when memory runs out.
            void AppendParts(std::span<const Point> coordinates,
                             std::span<const std::size_t> partEnds);

        private:
            std::vector<Point> _coordinates;
            std::vector<GeometryRange> _parts;
        };

        /// Borrowed read-only rings of one polygon. The first is its exterior.
        /// Invalidated by mutation, assignment, or destruction of its buffer.
        /// Ring access throws InvalidArgument for an out-of-range index,
        /// including front() on an empty view.
        class MWG_CORE_API PolygonView
        {
        public:
            [[nodiscard]] std::size_t size() const noexcept { return _rings.size(); }
            [[nodiscard]] bool empty() const noexcept { return _rings.empty(); }
            [[nodiscard]] std::span<const Point> operator[](std::size_t index) const;
            [[nodiscard]] std::span<const Point> front() const { return (*this)[0]; }

        private:
            friend class PolygonBuffer;
            PolygonView(std::span<const Point> coordinates,
                        std::span<const GeometryRange> rings) noexcept
                : _coordinates(coordinates), _rings(rings)
            {
            }

            std::span<const Point> _coordinates;
            std::span<const GeometryRange> _rings;
        };

        /// Owned flat coordinates, ring ranges, and polygon ranges.
        ///
        /// Copies own their storage; no spans are retained in the buffer.
        /// Topology is read-only except through AppendPolygon, which preserves
        /// it on failure. Not thread-safe. Polygon access throws InvalidArgument
        /// for an out-of-range index, including front() on an empty buffer.
        class MWG_CORE_API PolygonBuffer
        {
        public:
            PolygonBuffer() = default;
            PolygonBuffer(std::initializer_list<Polygon> polygons);
            PolygonBuffer(const PolygonBuffer&) = default;
            PolygonBuffer(PolygonBuffer&&) noexcept = default;
            PolygonBuffer& operator=(PolygonBuffer other) noexcept;

            [[nodiscard]] std::size_t size() const noexcept { return _polygons.size(); }
            [[nodiscard]] bool empty() const noexcept { return _polygons.empty(); }
            [[nodiscard]] PolygonView operator[](std::size_t index) const;
            [[nodiscard]] PolygonView front() const { return (*this)[0]; }
            [[nodiscard]] std::span<const Point> Coordinates() const noexcept { return _coordinates; }
            [[nodiscard]] std::span<Point> Coordinates() noexcept { return _coordinates; }
            [[nodiscard]] std::span<const GeometryRange> Rings() const noexcept { return _rings; }
            [[nodiscard]] std::span<const GeometryRange> Polygons() const noexcept { return _polygons; }

            /// Appends rings without retaining the input. ringEnds contains
            /// nondecreasing exclusive coordinate ends, including the final
            /// coordinates.size(). Empty rings and polygons are allowed.
            /// Input spans must not refer to this buffer's storage.
            /// \throws InvalidArgument when ringEnds does not partition coordinates.
            /// \throws std::bad_alloc when memory runs out.
            void AppendPolygon(std::span<const Point> coordinates,
                               std::span<const std::size_t> ringEnds);

            /// Convenience input for standalone polygons; scenes still store
            /// only flat buffers. Does not retain polygon or its rings.
            void AppendPolygon(const Polygon& polygon);

        private:
            std::vector<Point> _coordinates;
            std::vector<GeometryRange> _rings;
            std::vector<GeometryRange> _polygons;
        };

        /// A backend-neutral triangulated 2D fill mesh for one polygon.
        ///
        /// Vertices use the containing scene's coordinate system. Indices
        /// occur in groups of three that each describe one triangle; every
        /// index references a valid vertex. Triangles produced by
        /// TriangulatePolygon share vertices through the index buffer and
        /// have consistent counter-clockwise winding. The representation
        /// contains no graphics-API, Windows, COM, ATL, or MFC types.
        struct MWG_CORE_API TriangleMesh
        {
            std::vector<Point> vertices;
            std::vector<std::uint32_t> indices;
        };

        /// Controls optional fill preparation while constructing a scene.
        struct VectorRenderSceneOptions
        {
            /// When false, preserves polygon rings and leaves fillMeshes empty.
            /// Enable this only for a rendering operation that needs triangle
            /// meshes. Source geometry and bounds are prepared either way.
            bool prepareFillMeshes = false;
            /// When present, only features whose bounding boxes intersect this
            /// extent are converted. Drivers with OLCFastSpatialFilter avoid
            /// reading the other features; other drivers may still read and
            /// parse them. Scene construction restores the source filter.
            /// \throws InvalidArgument when the extent is not valid.
            std::optional<Extent> spatialFilter;
        };

        /// Ranges of geometry owned by one non-empty source feature.
        ///
        /// Point and polyline offsets identify coordinates and parts,
        /// respectively. Polygon offsets identify polygons. A geometry
        /// collection can populate all three ranges.
        struct FeatureGeometryRanges
        {
            GeometryRange points;
            GeometryRange polylines;
            GeometryRange polygons;
            /// Index into VectorRenderScene::styles. Every feature entry has
            /// a valid index.
            std::size_t styleIndex = 0;
            /// True when this feature follows the layer's default style rather
            /// than a resolved category style, including when both styles are
            /// equal and share one style-table entry.
            bool usesDefaultStyle = true;
        };

        /// Owned point, polyline, and polygon geometry with source feature ranges.
        struct MWG_CORE_API VectorRenderScene
        {
            Extent extent;
            /// Feature count of the layer used to create this scene.
            std::int64_t sourceFeatureCount = 0;
            /// Non-empty geometry parts that were unsupported or degenerate.
            std::int64_t skippedGeometryCount = 0;
            PolygonBuffer polygons;
            /// Optional fill meshes prepared when the scene is created. This
            /// is empty when scene options omit fill preparation; otherwise
            /// fillMeshes[i] belongs to polygons[i]. An entry is std::nullopt
            /// when that polygon could not be triangulated; its rings remain
            /// available for outline drawing and for backends such as GDI.
            std::vector<std::optional<TriangleMesh>> fillMeshes;
            std::vector<Point> points;
            PolylineBuffer polylines;
            /// Distinct drawing options used by the scene. The first entry is
            /// the layer's default style and is always present.
            std::vector<LayerDrawingOptions> styles{LayerDrawingOptions{}};
            /// One entry per non-empty source geometry visited while building
            /// the scene. Null and empty source geometries do not add entries.
            /// Entries follow source-feature order and retain one resolved style.
            std::vector<FeatureGeometryRanges> features;

            [[nodiscard]] bool Empty() const noexcept
            {
                return points.empty() && polylines.empty() && polygons.empty();
            }
        };

        /// Copies supported geometry from a layer into backend-neutral scene data.
        ///
        /// Supports point, line, polygon, and their multi-part and curved
        /// variants. Supported members of geometry collections retain the
        /// collection's feature boundary. Empty geometries are skipped.
        /// Unsupported geometry and degenerate parts are counted in
        /// skippedGeometryCount instead of being reinterpreted. The returned
        /// coordinates remain in the layer's coordinate system; this function
        /// does not transform projections. When options specify a spatial
        /// filter, sourceFeatureCount is the number of matching source features
        /// and extent covers only their geometry.
        /// Not thread-safe, consistent with the input layer's contract.
        /// \throws CoreError when the layer contains no supported geometry.
        [[nodiscard]] MWG_CORE_API VectorRenderScene CreateVectorRenderScene(
            const VectorLayer& layer);

        /// Creates a scene with explicit fill-preparation behavior.
        ///
        /// The default is source geometry only. Set prepareFillMeshes to true
        /// when the requested fill rendering operation needs triangle meshes.
        /// Set spatialFilter to avoid converting geometry outside a viewport.
        /// Drivers with OLCFastSpatialFilter can also avoid reading it.
        /// Features returned by an OGR spatial filter include bounding-box
        /// boundary intersections. The default overload never invokes polygon
        /// triangulation.
        [[nodiscard]] MWG_CORE_API VectorRenderScene CreateVectorRenderScene(
            const VectorLayer& layer,
            const VectorRenderSceneOptions& options);

        /// Copies supported geometry from the first layer into owned scene data.
        ///
        /// A dataset with no layers is rejected. Only the first layer is
        /// considered. The scene's sourceFeatureCount matches that layer.
        /// \throws CoreError when the dataset has no layers or its first layer
        ///         contains no supported geometry.
        [[nodiscard]] MWG_CORE_API VectorRenderScene CreateVectorRenderScene(
            const VectorDataset& dataset);

        /// Creates the first layer's scene with explicit fill preparation.
        /// Layer selection and errors match the default overload.
        [[nodiscard]] MWG_CORE_API VectorRenderScene CreateVectorRenderScene(
            const VectorDataset& dataset,
            const VectorRenderSceneOptions& options);
    }
}
