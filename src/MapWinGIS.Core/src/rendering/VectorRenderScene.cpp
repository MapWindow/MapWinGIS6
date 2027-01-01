// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorRenderScene.cpp
 * @brief Builds owned vector geometry and optional polygon fill meshes.
 *
 * Reads vector geometries sequentially and copies supported point, polyline,
 * and polygon coordinates into owned scene data, resolving feature styles
 * before releasing each OGR feature. Triangulation is a separate, opt-in
 * preparation step after source geometry conversion. Unsupported or
 * degenerate parts are skipped and counted rather than failing the layer.
 */
#include "mapwingis/rendering/VectorRenderScene.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#include <ogrsf_frmts.h>

#include "mapwingis/core/Error.h"
#include "mapwingis/diagnostics/PerformanceDiagnostics.h"
#include "mapwingis/vector/VectorDataset.h"

#include "internal/CategoryCollectionAccess.h"
#include "internal/VectorLayerAccess.h"
#include "internal/VectorRenderSceneBuilder.h"
#include "mapwingis/rendering/PolygonTriangulation.h"

namespace mwg::rendering
{
    std::span<const Point> PolylineBuffer::operator[](
        const std::size_t index) const
    {
        if (index >= _parts.size())
        {
            throw InvalidArgument("Polyline part index out of range");
        }
        const GeometryRange range = _parts[index];
        return std::span<const Point>(_coordinates).subspan(
            range.offset, range.count);
    }

    PolylineBuffer& PolylineBuffer::operator=(PolylineBuffer other) noexcept
    {
        _coordinates.swap(other._coordinates);
        _parts.swap(other._parts);
        return *this;
    }

    void PolylineBuffer::AppendParts(
        const std::span<const Point> coordinates,
        const std::span<const std::size_t> partEnds)
    {
        std::size_t previous = 0;
        for (const std::size_t end : partEnds)
        {
            if (end < previous || end > coordinates.size())
            {
                throw InvalidArgument(
                    "Polyline part offsets must partition the coordinates");
            }
            previous = end;
        }
        if (previous != coordinates.size())
        {
            throw InvalidArgument(
                "Polyline part offsets must cover all coordinates");
        }

        const std::size_t pointCount = _coordinates.size();
        const std::size_t partCount = _parts.size();
        try
        {
            _coordinates.insert(
                _coordinates.end(), coordinates.begin(), coordinates.end());
            previous = 0;
            for (const std::size_t end : partEnds)
            {
                _parts.push_back({pointCount + previous, end - previous});
                previous = end;
            }
        }
        catch (...)
        {
            _coordinates.resize(pointCount);
            _parts.resize(partCount);
            throw;
        }
    }

    std::span<const Point> PolygonView::operator[](const std::size_t index) const
    {
        if (index >= _rings.size())
        {
            throw InvalidArgument("Polygon ring index out of range");
        }
        const GeometryRange range = _rings[index];
        return _coordinates.subspan(range.offset, range.count);
    }

    PolygonView PolygonBuffer::operator[](const std::size_t index) const
    {
        if (index >= _polygons.size())
        {
            throw InvalidArgument("Polygon index out of range");
        }
        const GeometryRange range = _polygons[index];
        return PolygonView(_coordinates,
            std::span<const GeometryRange>(_rings).subspan(range.offset, range.count));
    }

    PolygonBuffer::PolygonBuffer(const std::initializer_list<Polygon> polygons)
    {
        for (const Polygon& polygon : polygons)
        {
            AppendPolygon(polygon);
        }
    }

    PolygonBuffer& PolygonBuffer::operator=(PolygonBuffer other) noexcept
    {
        _coordinates.swap(other._coordinates);
        _rings.swap(other._rings);
        _polygons.swap(other._polygons);
        return *this;
    }

    void PolygonBuffer::AppendPolygon(const Polygon& polygon)
    {
        std::vector<Point> coordinates;
        std::vector<std::size_t> ringEnds;
        for (const Ring& ring : polygon)
        {
            coordinates.insert(coordinates.end(), ring.begin(), ring.end());
            ringEnds.push_back(coordinates.size());
        }
        AppendPolygon(coordinates, ringEnds);
    }

    void PolygonBuffer::AppendPolygon(const std::span<const Point> coordinates,
                                     const std::span<const std::size_t> ringEnds)
    {
        std::size_t previous = 0;
        for (const std::size_t end : ringEnds)
        {
            if (end < previous || end > coordinates.size())
            {
                throw InvalidArgument("Polygon ring offsets must partition the coordinates");
            }
            previous = end;
        }
        if (previous != coordinates.size())
        {
            throw InvalidArgument("Polygon ring offsets must cover all coordinates");
        }

        const std::size_t pointCount = _coordinates.size();
        const std::size_t ringCount = _rings.size();
        const std::size_t polygonCount = _polygons.size();
        try
        {
            // Insert coordinates first: its size check also prevents overflow
            // when the existing coordinate count is added to a ring offset.
            _coordinates.insert(_coordinates.end(), coordinates.begin(), coordinates.end());
            previous = 0;
            for (const std::size_t end : ringEnds)
            {
                _rings.push_back({pointCount + previous, end - previous});
                previous = end;
            }
            _polygons.push_back({ringCount, ringEnds.size()});
        }
        catch (...)
        {
            _coordinates.resize(pointCount);
            _rings.resize(ringCount);
            _polygons.resize(polygonCount);
            throw;
        }
    }

    namespace
    {
        [[nodiscard]] Extent RetainedGeometryExtent(
            const VectorRenderScene& scene)
        {
            Extent result;
            const auto include = [&result](const Point& point)
            {
                const Extent extent{
                    point.x, point.y, point.x, point.y};
                result = result.Union(extent);
            };

            for (const Point& point : scene.points)
            {
                include(point);
            }
            for (const Point& point : scene.polylines.Coordinates())
            {
                include(point);
            }
            for (const Point& point : scene.polygons.Coordinates())
            {
                include(point);
            }
            return result;
        }

        class GeometryBuilder
        {
        public:
            explicit GeometryBuilder(VectorRenderScene& scene) : _scene(scene) {}

            void AppendGeometry(const OGRGeometry& geometry)
            {
                if (geometry.IsEmpty())
                {
                    return;
                }
                switch (wkbFlatten(geometry.getGeometryType()))
                {
                case wkbPoint:
                    AppendPoint(static_cast<const OGRPoint&>(geometry));
                    return;

                case wkbMultiPoint:
                {
                    const auto& multiPoint =
                        static_cast<const OGRMultiPoint&>(geometry);
                    for (int index = 0;
                         index < multiPoint.getNumGeometries();
                         ++index)
                    {
                        if (const OGRPoint* point =
                                multiPoint.getGeometryRef(index))
                        {
                            AppendPoint(*point);
                        }
                    }
                    return;
                }

                case wkbLineString:
                    AppendLineString(
                        static_cast<const OGRLineString&>(geometry));
                    return;

                case wkbMultiLineString:
                {
                    const auto& multiLine =
                        static_cast<const OGRMultiLineString&>(geometry);
                    for (int index = 0;
                         index < multiLine.getNumGeometries();
                         ++index)
                    {
                        if (const OGRLineString* line =
                                multiLine.getGeometryRef(index))
                        {
                            AppendLineString(*line);
                        }
                    }
                    return;
                }

                case wkbPolygon:
                    AppendPolygon(static_cast<const OGRPolygon&>(geometry));
                    return;

                case wkbMultiPolygon:
                {
                    const auto& multiPolygon = static_cast<const OGRMultiPolygon&>(geometry);
                    for (int index = 0; index < multiPolygon.getNumGeometries(); ++index)
                    {
                        const OGRPolygon* polygon = multiPolygon.getGeometryRef(index);
                        if (polygon != nullptr)
                        {
                            AppendPolygon(*polygon);
                        }
                    }
                    return;
                }

                case wkbCurvePolygon:
                case wkbMultiSurface:
                case wkbCircularString:
                case wkbCompoundCurve:
                case wkbMultiCurve:
                {
                    const std::unique_ptr<OGRGeometry> linear(geometry.getLinearGeometry());
                    if (linear == nullptr)
                    {
                        throw CoreError("Cannot linearize curved vector geometry");
                    }
                    AppendGeometry(*linear);
                    return;
                }

                case wkbGeometryCollection:
                {
                    const auto& collection = static_cast<const OGRGeometryCollection&>(geometry);
                    for (int index = 0; index < collection.getNumGeometries(); ++index)
                    {
                        if (const OGRGeometry* member = collection.getGeometryRef(index))
                        {
                            AppendGeometry(*member);
                        }
                    }
                    return;
                }

                default:
                    ++_scene.skippedGeometryCount;
                    return;
                }
            }

        private:
            [[nodiscard]] static bool IsFinite(const Point& point) noexcept
            {
                return std::isfinite(point.x) && std::isfinite(point.y);
            }

            [[nodiscard]] static bool IsUsableRing(const OGRLinearRing* ring)
            {
                if (ring == nullptr || ring->getNumPoints() < 3)
                {
                    return false;
                }
                for (int index = 0; index < ring->getNumPoints(); ++index)
                {
                    if (!IsFinite({ring->getX(index), ring->getY(index)}))
                    {
                        return false;
                    }
                }
                return true;
            }

            void AppendPoint(const OGRPoint& source)
            {
                if (source.IsEmpty())
                {
                    return;
                }
                const Point point{source.getX(), source.getY()};
                if (!IsFinite(point))
                {
                    ++_scene.skippedGeometryCount;
                    return;
                }
                _scene.points.push_back(point);
            }

            void AppendLineString(const OGRLineString& source)
            {
                if (source.IsEmpty())
                {
                    return;
                }
                if (source.getNumPoints() < 2)
                {
                    ++_scene.skippedGeometryCount;
                    return;
                }

                _coordinates.clear();
                _coordinates.reserve(
                    static_cast<std::size_t>(source.getNumPoints()));
                for (int index = 0; index < source.getNumPoints(); ++index)
                {
                    const Point point{source.getX(index), source.getY(index)};
                    if (!IsFinite(point))
                    {
                        ++_scene.skippedGeometryCount;
                        return;
                    }
                    _coordinates.push_back(point);
                }
                const std::size_t end = _coordinates.size();
                _scene.polylines.AppendParts(_coordinates, std::span{&end, 1});
            }

            void AppendRing(const OGRLinearRing& source)
            {
                for (int index = 0; index < source.getNumPoints(); ++index)
                {
                    _coordinates.push_back({source.getX(index), source.getY(index)});
                }
                _ringEnds.push_back(_coordinates.size());
            }

            void AppendPolygon(const OGRPolygon& source)
            {
                if (source.IsEmpty())
                {
                    return;
                }
                // Without a usable exterior ring, a hole would otherwise become ring 0 and
                // be filled as if it were the polygon's exterior.
                const OGRLinearRing* exterior = source.getExteriorRing();
                if (!IsUsableRing(exterior))
                {
                    ++_scene.skippedGeometryCount;
                    return;
                }
                _coordinates.clear();
                _ringEnds.clear();
                AppendRing(*exterior);
                for (int index = 0; index < source.getNumInteriorRings(); ++index)
                {
                    if (const OGRLinearRing* ring = source.getInteriorRing(index); IsUsableRing(ring))
                    {
                        AppendRing(*ring);
                    }
                    else if (ring != nullptr && !ring->IsEmpty())
                    {
                        ++_scene.skippedGeometryCount;
                    }
                }
                _scene.polygons.AppendPolygon(_coordinates, _ringEnds);
            }

            VectorRenderScene& _scene;
            std::vector<Point> _coordinates;
            std::vector<std::size_t> _ringEnds;
        };
    }

    VectorRenderScene detail::BuildVectorRenderScene(
        const VectorLayer& layer,
        const VectorRenderSceneOptions& options)
    {
        return BuildVectorRenderScene(
            layer, options, LayerDrawingOptions{}, nullptr);
    }

    VectorRenderScene detail::BuildVectorRenderScene(
        const VectorLayer& layer,
        const VectorRenderSceneOptions& options,
        const LayerDrawingOptions& defaultDrawingOptions,
        const CategoryCollection* categories)
    {
        const diagnostics::PerformanceScope scope(
            diagnostics::PerformanceOperation::SceneBuild);
        detail::ValidateVectorRenderSceneOptions(options);

        VectorRenderScene scene;
        scene.styles.front() = defaultDrawingOptions;
        const bool supportsFastExtent =
            mwg::detail::VectorLayerAccess::HasFastExtent(layer);
        const bool hasFastExtent =
            !options.spatialFilter.has_value() && supportsFastExtent;
        bool readAttributes = false;
        if (categories != nullptr)
        {
            for (int position = 0;
                 position < categories->Count() && !readAttributes;
                 ++position)
            {
                readAttributes = categories->At(position).IsEnabled();
            }
        }
        if (hasFastExtent)
        {
            scene.extent = layer.GetExtent();
        }
        GeometryBuilder builder(scene);
        std::unordered_map<const Category*, std::size_t> categoryStyleIndexes;
        scene.sourceFeatureCount = mwg::detail::VectorLayerAccess::ForEachGeometry(
            layer,
            [&builder, &scene, categories, &categoryStyleIndexes](
                OGRFeature& feature, const OGRGeometry& geometry)
            {
                const diagnostics::PerformanceScope conversionScope(
                    diagnostics::PerformanceOperation::GeometryConversion);
                const std::size_t pointOffset = scene.points.size();
                const std::size_t polylineOffset = scene.polylines.size();
                const std::size_t polygonOffset = scene.polygons.size();
                std::size_t styleIndex = 0;
                bool usesDefaultStyle = true;
                if (categories != nullptr)
                {
                    if (const Category* category =
                            mwg::detail::CategoryCollectionAccess::Resolve(
                                *categories, feature);
                        category != nullptr)
                    {
                        const auto cached =
                            categoryStyleIndexes.find(category);
                        if (cached != categoryStyleIndexes.end())
                        {
                            styleIndex = cached->second;
                        }
                        else
                        {
                            const auto existing = std::find(
                                scene.styles.begin(),
                                scene.styles.end(),
                                category->DrawingOptions());
                            styleIndex = existing == scene.styles.end()
                                ? scene.styles.size()
                                : static_cast<std::size_t>(
                                    existing - scene.styles.begin());
                            if (existing == scene.styles.end())
                            {
                                scene.styles.push_back(
                                    category->DrawingOptions());
                            }
                            categoryStyleIndexes.emplace(
                                category, styleIndex);
                        }
                        usesDefaultStyle = false;
                    }
                }
                builder.AppendGeometry(geometry);
                scene.features.push_back({
                    {pointOffset, scene.points.size() - pointOffset},
                    {polylineOffset, scene.polylines.size() - polylineOffset},
                    {polygonOffset, scene.polygons.size() - polygonOffset},
                    styleIndex,
                    usesDefaultStyle});
            },
            hasFastExtent ? nullptr : &scene.extent,
            options.spatialFilter ? &*options.spatialFilter : nullptr,
            readAttributes);

        if (!scene.extent.IsValid())
        {
            scene.extent = RetainedGeometryExtent(scene);
        }

        if (!options.prepareFillMeshes)
        {
            return scene;
        }

        scene.fillMeshes.reserve(scene.polygons.size());
        for (std::size_t index = 0; index < scene.polygons.size(); ++index)
        {
            std::optional<TriangleMesh> mesh;
            try
            {
                mesh = TriangulatePolygon(scene.polygons[index]);
            }
            catch (const CoreError&)
            {
            }
            scene.fillMeshes.push_back(std::move(mesh));
        }
        return scene;
    }

    void detail::ValidateVectorRenderSceneOptions(
        const VectorRenderSceneOptions& options)
    {
        if (options.spatialFilter.has_value() && !options.spatialFilter->IsValid())
        {
            throw InvalidArgument("Vector scene spatial filter extent must be valid");
        }
    }

    VectorRenderScene CreateVectorRenderScene(const VectorLayer& layer)
    {
        return CreateVectorRenderScene(layer, {});
    }

    VectorRenderScene CreateVectorRenderScene(
        const VectorLayer& layer,
        const VectorRenderSceneOptions& options)
    {
        VectorRenderScene scene = detail::BuildVectorRenderScene(layer, options);
        if (scene.Empty())
        {
            throw CoreError("Vector layer contains no supported geometry to render");
        }
        return scene;
    }

    VectorRenderScene CreateVectorRenderScene(const VectorDataset& dataset)
    {
        return CreateVectorRenderScene(dataset, {});
    }

    VectorRenderScene CreateVectorRenderScene(
        const VectorDataset& dataset,
        const VectorRenderSceneOptions& options)
    {
        if (dataset.LayerCount() == 0)
        {
            throw CoreError("Vector dataset contains no layers");
        }

        return CreateVectorRenderScene(dataset.Layer(0), options);
    }
}
