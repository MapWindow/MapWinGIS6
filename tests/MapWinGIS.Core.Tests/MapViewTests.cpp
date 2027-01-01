// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapViewTests.cpp
 * @brief Tests the map view: shared viewport, scene invalidation, resizing,
 *        and programmatic navigation.
 *
 * Verifies that layers with different extents are shown through one
 * viewport, that map changes rebuild the render scene and report a redraw,
 * that resizing keeps the view stable, and that zoom-to-map, zoom-to-layer,
 * zoom in and out, anchored zoom, and pan work without a window or ActiveX.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ogrsf_frmts.h>

#include "TestData.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/map/MapView.h"
#include "mapwingis/vector/VectorDataset.h"

using namespace mwg;
using namespace mwg::test;

namespace
{
    constexpr double kTolerance = 1e-9;

    /// True when the extent lies within the viewport's visible extent.
    bool IsVisible(const Viewport& viewport, const Extent& extent)
    {
        const Extent visible = viewport.VisibleExtent();
        return visible.xMin <= extent.xMin && visible.yMin <= extent.yMin &&
               visible.xMax >= extent.xMax && visible.yMax >= extent.yMax;
    }

    class MapViewTest : public testing::Test
    {
    protected:
        std::shared_ptr<VectorDataset> OpenRectangles(const std::vector<Extent>& rectangles)
        {
            const std::string fileName = "layer-" + std::to_string(_datasetCount++) + ".gpkg";
            return VectorDataset::Open(
                MakeRectanglesDataset(_directory.Path(), fileName, rectangles));
        }

        std::shared_ptr<VectorDataset> OpenProjectedRectangles(
            const std::vector<Extent>& rectangles,
            const int epsg)
        {
            GdalEnvironment::Initialize();
            const std::filesystem::path path =
                _directory.Path() /
                ("projected-" + std::to_string(_datasetCount++) + ".gpkg");
            GDALDriver* driver = GetGDALDriverManager()->GetDriverByName("GPKG");
            if (driver == nullptr)
            {
                throw std::runtime_error("GPKG driver is not available");
            }
            GDALDatasetUniquePtr output(driver->Create(
                ToUtf8(path).c_str(), 0, 0, 0, GDT_Unknown, nullptr));
            if (output == nullptr)
            {
                throw std::runtime_error("Cannot create the projected rectangle dataset");
            }
            OGRSpatialReference reference;
            if (reference.importFromEPSG(epsg) != OGRERR_NONE)
            {
                throw std::runtime_error("Cannot create the rectangle projection");
            }
            OGRLayer* layer =
                output->CreateLayer("rectangles", &reference, wkbPolygon, nullptr);
            if (layer == nullptr)
            {
                throw std::runtime_error("Cannot create the rectangle layer");
            }
            for (const Extent& extent : rectangles)
            {
                OGRLinearRing ring;
                ring.addPoint(extent.xMin, extent.yMin);
                ring.addPoint(extent.xMax, extent.yMin);
                ring.addPoint(extent.xMax, extent.yMax);
                ring.addPoint(extent.xMin, extent.yMax);
                ring.closeRings();
                OGRPolygon polygon;
                polygon.addRing(&ring);
                OGRFeatureUniquePtr feature(
                    OGRFeature::CreateFeature(layer->GetLayerDefn()));
                if (feature->SetGeometry(&polygon) != OGRERR_NONE ||
                    layer->CreateFeature(feature.get()) != OGRERR_NONE)
                {
                    throw std::runtime_error("Cannot write a projected rectangle");
                }
            }
            output.reset();
            return VectorDataset::Open(path);
        }

        /// Opens a single-feature multipart layer whose first component is a
        /// concave L-shaped polygon and whose second is a rectangle with a
        /// square hole, so scene-lifetime checks cover triangulated complex
        /// geometry rather than rectangles only.
        std::shared_ptr<VectorDataset> OpenComplexPolygons()
        {
            GdalEnvironment::Initialize();
            const std::string fileName =
                "complex-" + std::to_string(_datasetCount++) + ".gpkg";
            const std::filesystem::path path = _directory.Path() / fileName;

            GDALDriver* driver = GetGDALDriverManager()->GetDriverByName("GPKG");
            if (driver == nullptr)
            {
                throw std::runtime_error("GPKG driver is not available");
            }
            const std::u8string utf8 = path.u8string();
            GDALDatasetUniquePtr dataset(driver->Create(
                reinterpret_cast<const char*>(utf8.c_str()), 0, 0, 0, GDT_Unknown, nullptr));
            if (dataset == nullptr)
            {
                throw std::runtime_error("Cannot create the complex polygon dataset");
            }
            OGRLayer* layer = dataset->CreateLayer("complex", nullptr, wkbMultiPolygon, nullptr);
            if (layer == nullptr)
            {
                throw std::runtime_error("Cannot create the complex polygon layer");
            }

            const char* wkt =
                "MULTIPOLYGON (((0 0, 10 0, 10 4, 4 4, 4 10, 0 10, 0 0)), "
                "((20 0, 30 0, 30 10, 20 10, 20 0), (23 3, 23 7, 27 7, 27 3, 23 3)))";
            OGRGeometry* geometry = nullptr;
            if (OGRGeometryFactory::createFromWkt(&wkt, nullptr, &geometry) != OGRERR_NONE ||
                geometry == nullptr)
            {
                throw std::runtime_error("Cannot parse the complex polygon WKT");
            }
            OGRFeatureUniquePtr feature(OGRFeature::CreateFeature(layer->GetLayerDefn()));
            const OGRErr geometryResult = feature->SetGeometry(geometry);
            OGRGeometryFactory::destroyGeometry(geometry);
            if (geometryResult != OGRERR_NONE || layer->CreateFeature(feature.get()) != OGRERR_NONE)
            {
                throw std::runtime_error("Cannot write the complex polygon feature");
            }

            dataset.reset();
            return VectorDataset::Open(path);
        }

        TempDirectory _directory;
        MapView _view;
        int _datasetCount = 0;
    };
}

TEST_F(MapViewTest, NewViewHasNoLayersSizeOrView)
{
    EXPECT_EQ(_view.GetMap().LayerCount(), 0);
    EXPECT_FALSE(_view.GetViewport().HasView());
    EXPECT_EQ(_view.GetViewport().Width(), 0);
    EXPECT_TRUE(_view.Scene().layers.empty());
    EXPECT_FALSE(_view.FitToMap());
}

TEST_F(MapViewTest, ProjectionCanBeSetPersistedAndCleared)
{
    EXPECT_THROW(
        _view.SetProjection(Projection{}),
        InvalidArgument);
    EXPECT_FALSE(_view.GetMap().Projection().has_value());

    _view.SetProjection(Projection::FromEpsg(4326));
    const LayerId layer = _view.AddLayer(
        VectorDataset::Open(MakeSampleShapefile(_directory.Path())));
    ASSERT_TRUE(_view.GetMap().Projection().has_value());
    EXPECT_EQ(_view.GetMap().Projection()->Epsg(), 4326);

    ASSERT_TRUE(_view.RemoveLayer(layer));
    ASSERT_TRUE(_view.GetMap().Projection().has_value());
    EXPECT_EQ(_view.GetMap().Projection()->Epsg(), 4326);

    _view.ClearProjection();
    _view.ClearProjection();
    EXPECT_FALSE(_view.GetMap().Projection().has_value());
}

TEST_F(MapViewTest, FirstLayerFitsTheViewWhenTheViewportHasASize)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));

    const Viewport& viewport = _view.GetViewport();
    ASSERT_TRUE(viewport.IsValid());
    EXPECT_NEAR(viewport.Center()->x, 5.0, kTolerance);
    EXPECT_NEAR(viewport.Center()->y, 2.5, kTolerance);
    EXPECT_TRUE(IsVisible(viewport, {0.0, 0.0, 10.0, 5.0}));
}

TEST_F(MapViewTest, LaterLayersKeepTheViewUntilFitToMap)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const MapPoint center = *_view.GetViewport().Center();
    const double resolution = *_view.GetViewport().Resolution();

    _view.AddLayer(OpenRectangles({{90.0, 40.0, 100.0, 50.0}}));

    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->x, center.x);
    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->y, center.y);
    EXPECT_DOUBLE_EQ(*_view.GetViewport().Resolution(), resolution);

    ASSERT_TRUE(_view.FitToMap());
    EXPECT_TRUE(IsVisible(_view.GetViewport(), {0.0, 0.0, 100.0, 50.0}));
}

TEST_F(MapViewTest, FitToMapShowsLayersWithDifferentExtentsInOneViewport)
{
    ASSERT_TRUE(_view.Resize(400, 300));
    const Extent small{-1.0, -1.0, 1.0, 1.0};
    const Extent large{500.0, 200.0, 1500.0, 900.0};
    _view.AddLayer(OpenRectangles({small}));
    _view.AddLayer(OpenRectangles({large}));

    ASSERT_TRUE(_view.FitToMap(MapView::kDefaultPadding));

    const Viewport& viewport = _view.GetViewport();
    EXPECT_TRUE(IsVisible(viewport, small));
    EXPECT_TRUE(IsVisible(viewport, large));
    // Both layers map through the same transformation: the screen distance
    // between them equals their map distance divided by the resolution.
    const auto first = viewport.MapToScreen({small.xMin, small.yMin});
    const auto second = viewport.MapToScreen({large.xMax, large.yMax});
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NEAR(second->x - first->x, (large.xMax - small.xMin) / *viewport.Resolution(), 1e-6);
    EXPECT_NEAR(first->y - second->y, (large.yMax - small.yMin) / *viewport.Resolution(), 1e-6);
}

TEST_F(MapViewTest, FitToMapIgnoresHiddenLayers)
{
    ASSERT_TRUE(_view.Resize(200, 200));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const LayerId distant = _view.AddLayer(OpenRectangles({{1000.0, 1000.0, 1010.0, 1010.0}}));
    ASSERT_TRUE(_view.SetLayerVisible(distant, false));

    ASSERT_TRUE(_view.FitToMap());

    EXPECT_NEAR(_view.GetViewport().Center()->x, 5.0, kTolerance);
    EXPECT_FALSE(IsVisible(_view.GetViewport(), {1000.0, 1000.0, 1010.0, 1010.0}));
}

TEST_F(MapViewTest, FitToMapRejectsInvalidPadding)
{
    EXPECT_THROW((void)_view.FitToMap(-1.0), InvalidArgument);
}

TEST_F(MapViewTest, LayerAddedBeforeTheViewportHasASizeIsFittedOnFirstResize)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    EXPECT_FALSE(_view.GetViewport().HasView());

    ASSERT_TRUE(_view.Resize(200, 100));

    ASSERT_TRUE(_view.GetViewport().IsValid());
    EXPECT_TRUE(IsVisible(_view.GetViewport(), {0.0, 0.0, 10.0, 5.0}));
}

TEST_F(MapViewTest, FitRequestedWhileMinimizedHappensOnRestore)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    _view.AddLayer(OpenRectangles({{100.0, 0.0, 110.0, 5.0}}));
    ASSERT_TRUE(_view.Resize(0, 0));

    EXPECT_FALSE(_view.FitToMap());
    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_TRUE(IsVisible(_view.GetViewport(), {0.0, 0.0, 110.0, 5.0}));
}

TEST_F(MapViewTest, ResizeKeepsTheCenterAndScale)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const MapPoint center = *_view.GetViewport().Center();
    const double resolution = *_view.GetViewport().Resolution();

    ASSERT_TRUE(_view.Resize(640, 80));

    EXPECT_EQ(_view.GetViewport().Width(), 640);
    EXPECT_EQ(_view.GetViewport().Height(), 80);
    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->x, center.x);
    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->y, center.y);
    EXPECT_DOUBLE_EQ(*_view.GetViewport().Resolution(), resolution);
    EXPECT_FALSE(_view.Resize(640, 80));
}

TEST_F(MapViewTest, ResizeHandlesTinyAndElongatedSizes)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const int sizes[][2] = {{1, 1}, {Viewport::kMaxDimension, 1}, {1, Viewport::kMaxDimension}, {3, 2}};
    for (const auto& size : sizes)
    {
        ASSERT_NO_THROW((void)_view.Resize(size[0], size[1]));
        ASSERT_TRUE(_view.FitToMap()) << size[0] << " x " << size[1];
        const Viewport& viewport = _view.GetViewport();
        EXPECT_TRUE(viewport.IsValid());
        // The resolution is the same on both axes, so the map is not distorted.
        const Extent visible = viewport.VisibleExtent();
        EXPECT_NEAR(visible.Width() / visible.Height(),
                    static_cast<double>(size[0]) / static_cast<double>(size[1]),
                    1e-9 * static_cast<double>(Viewport::kMaxDimension));
        EXPECT_TRUE(IsVisible(viewport, {0.0, 0.0, 10.0, 5.0}));
    }
    EXPECT_THROW((void)_view.Resize(Viewport::kMaxDimension + 1, 10), InvalidArgument);
}

TEST_F(MapViewTest, DegenerateExtentsCompleteTheInitialFit)
{
    const Extent extents[] = {
        {4.0, 2.0, 4.0, 8.0}, {2.0, 4.0, 8.0, 4.0}, {4.0, 4.0, 4.0, 4.0}};
    for (const Extent& extent : extents)
    {
        MapView view;
        view.AddLayer(OpenRectangles({extent}));
        EXPECT_FALSE(view.GetViewport().HasView());
        ASSERT_TRUE(view.Resize(200, 100));
        ASSERT_TRUE(view.GetViewport().IsValid());
        EXPECT_TRUE(IsVisible(view.GetViewport(), extent));
        const double resolution = *view.GetViewport().Resolution();
        EXPECT_FALSE(view.Resize(200, 100)) << "the initial fit must not remain pending";
        EXPECT_DOUBLE_EQ(*view.GetViewport().Resolution(), resolution);
        if (extent.Width() == 0.0 && extent.Height() == 0.0)
        {
            EXPECT_DOUBLE_EQ(resolution, Viewport::kDefaultPointResolution);
            ASSERT_TRUE(view.Resize(400, 200));
            ASSERT_TRUE(view.FitToMap());
            EXPECT_DOUBLE_EQ(*view.GetViewport().Resolution(), resolution);
        }
    }
}

TEST_F(MapViewTest, FailedInitialAddRestoresProjectionForTheNextLayer)
{
    VectorReadTestDriver driver;
    driver.projectionEpsg = 3857;
    driver.failExtent = true;
    MapView view;
    ASSERT_TRUE(view.Resize(200, 100));
    std::vector<MapLayerChange> changes;
    (void)view.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            changes.push_back(change);
        });

    const GdalEnvironment::QuietScope quiet;
    EXPECT_THROW(
        (void)view.AddLayer(
            VectorDataset::Open(VectorReadTestDriver::kPath)),
        CoreError);
    EXPECT_EQ(view.GetMap().LayerCount(), 0);
    EXPECT_FALSE(view.GetMap().Projection().has_value());
    EXPECT_TRUE(changes.empty());

    const std::shared_ptr<VectorDataset> projected =
        VectorDataset::Open(MakeSampleShapefile(_directory.Path()));
    (void)view.AddLayer(projected);
    ASSERT_TRUE(view.GetMap().Projection().has_value());
    EXPECT_EQ(view.GetMap().Projection()->Epsg(), 28992);
}

TEST_F(MapViewTest, MapChangesRebuildTheSceneAndReportARedraw)
{
    const LayerId first = _view.AddLayer(OpenRectangles({{0.0, 0.0, 1.0, 1.0}}));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);

    const LayerId second = _view.AddLayer(OpenRectangles({{2.0, 2.0, 3.0, 3.0}}));
    ASSERT_EQ(_view.Scene().layers.size(), 2U);
    EXPECT_EQ(_view.Scene().layers[1].layerId, second);

    EXPECT_TRUE(_view.SetLayerVisible(first, false));
    EXPECT_FALSE(_view.SetLayerVisible(first, false));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_EQ(_view.Scene().layers[0].layerId, second);

    EXPECT_TRUE(_view.SetLayerVisible(first, true));
    ASSERT_EQ(_view.Scene().layers.size(), 2U);
    EXPECT_EQ(_view.Scene().layers[0].layerId, first);

    EXPECT_TRUE(_view.RemoveLayer(first));
    EXPECT_FALSE(_view.RemoveLayer(first));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);

    EXPECT_TRUE(_view.ClearLayers());
    EXPECT_FALSE(_view.ClearLayers());
    EXPECT_TRUE(_view.Scene().layers.empty());
    EXPECT_FALSE(_view.SetLayerVisible(second, true));
}

TEST_F(MapViewTest, ChangingDisplayProjectionInvalidatesOnlyThatLayer)
{
    VectorReadTestDriver driver;
    driver.projectionEpsg = 28992;
    const std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(VectorReadTestDriver::kPath);
    const LayerId transformed = _view.AddLayer(dataset);
    const LayerId native = _view.AddLayer(dataset);
    const auto& scene = _view.Scene();
    ASSERT_EQ(scene.layers.size(), 2U);
    const auto nativeBefore = scene.layers[1].scene;
    const auto transformedBefore = scene.layers[0].scene;

    ASSERT_TRUE(_view.SetLayerDisplayProjection(
        transformed, Projection::FromEpsg(4326)));
    const auto& reprojected = _view.Scene();
    ASSERT_EQ(reprojected.layers.size(), 2U);
    EXPECT_NE(reprojected.layers[0].scene, transformedBefore);
    EXPECT_EQ(reprojected.layers[1].scene, nativeBefore);
    EXPECT_FALSE(_view.SetLayerDisplayProjection(
        transformed, Projection::FromEpsg(4326)));
    const std::shared_ptr<const rendering::VectorRenderScene> reprojectedScene =
        reprojected.layers[0].scene;

    ASSERT_TRUE(_view.ClearLayerDisplayProjection(transformed));
    const auto& restored = _view.Scene();
    ASSERT_EQ(restored.layers.size(), 2U);
    EXPECT_NE(restored.layers[0].scene, reprojectedScene);
    EXPECT_EQ(restored.layers[1].scene, nativeBefore);
    EXPECT_DOUBLE_EQ(restored.layers[0].scene->polygons.front().front()[0].x, 0.0);
    EXPECT_DOUBLE_EQ(restored.layers[0].scene->polygons.front().front()[0].y, 0.0);
    EXPECT_FALSE(_view.ClearLayerDisplayProjection(transformed));
}

TEST_F(MapViewTest, FitAndMixedSceneUseTransformedDisplayCoordinates)
{
    ASSERT_TRUE(_view.Resize(400, 200));
    const std::shared_ptr<VectorDataset> projected = VectorDataset::Open(
        MakeProvincesDataset(_directory.Path(), "mixed-projected.gpkg"));
    const std::shared_ptr<VectorDataset> wgs84 = VectorDataset::Open(
        MakeRfc7946GeoJson(_directory.Path(), "mixed-wgs84.geojson"));
    const LayerId transformed = _view.AddLayer(projected);
    const LayerId native = _view.AddLayer(wgs84);
    ASSERT_TRUE(_view.SetLayerDisplayProjection(
        transformed, Projection::FromEpsg(4326)));
    ASSERT_TRUE(_view.FitToMap(0.0));

    const Extent transformedExtent =
        _view.GetMap().FindLayer(transformed)->GetExtent();
    const Extent nativeExtent =
        _view.GetMap().FindLayer(native)->GetExtent();
    EXPECT_TRUE(transformedExtent.IsValid());
    EXPECT_TRUE(nativeExtent.IsValid());
    EXPECT_LT(std::abs(transformedExtent.CenterX()), 180.0);
    EXPECT_LT(std::abs(transformedExtent.CenterY()), 90.0);
    EXPECT_TRUE(IsVisible(_view.GetViewport(), transformedExtent));
    EXPECT_TRUE(IsVisible(_view.GetViewport(), nativeExtent));

    const auto& scene = _view.Scene();
    ASSERT_EQ(scene.layers.size(), 2U);
    for (const rendering::LayerRenderScene& layer : scene.layers)
    {
        ASSERT_TRUE(layer.scene->extent.IsValid());
        EXPECT_LT(std::abs(layer.scene->extent.CenterX()), 180.0);
        EXPECT_LT(std::abs(layer.scene->extent.CenterY()), 90.0);
    }

    ASSERT_TRUE(_view.ZoomToLayer(transformed, 0.0));
    EXPECT_TRUE(IsVisible(_view.GetViewport(), transformedExtent));
}

TEST_F(MapViewTest, MixedMapCombinesReprojectedNativeAndProjectionlessExtents)
{
    ASSERT_TRUE(_view.Resize(400, 200));
    const std::shared_ptr<VectorDataset> projected = VectorDataset::Open(
        MakeProvincesDataset(_directory.Path(), "mixed3-projected.gpkg"));
    const std::shared_ptr<VectorDataset> wgs84 = VectorDataset::Open(
        MakeRfc7946GeoJson(_directory.Path(), "mixed3-wgs84.geojson"));
    const Extent projectionlessSource{3.0, 50.0, 4.0, 51.0};
    const LayerId transformed = _view.AddLayer(projected);
    const LayerId native = _view.AddLayer(wgs84);
    const LayerId projectionless = _view.AddLayer(OpenRectangles({projectionlessSource}));
    ASSERT_TRUE(_view.GetMap().FindLayer(projectionless)->Source().Projection().IsEmpty());
    ASSERT_TRUE(_view.SetLayerDisplayProjection(
        transformed, Projection::FromEpsg(4326)));
    ASSERT_TRUE(_view.FitToMap(0.0));

    const Extent transformedExtent =
        _view.GetMap().FindLayer(transformed)->GetExtent();
    const Extent nativeExtent = _view.GetMap().FindLayer(native)->GetExtent();
    const Extent projectionlessExtent =
        _view.GetMap().FindLayer(projectionless)->GetExtent();
    ASSERT_TRUE(transformedExtent.IsValid());
    ASSERT_TRUE(nativeExtent.IsValid());
    EXPECT_DOUBLE_EQ(projectionlessExtent.xMin, projectionlessSource.xMin);
    EXPECT_DOUBLE_EQ(projectionlessExtent.yMin, projectionlessSource.yMin);
    EXPECT_DOUBLE_EQ(projectionlessExtent.xMax, projectionlessSource.xMax);
    EXPECT_DOUBLE_EQ(projectionlessExtent.yMax, projectionlessSource.yMax);

    const Extent combined = _view.GetMap().GetExtent();
    EXPECT_DOUBLE_EQ(combined.xMin, std::min({transformedExtent.xMin,
        nativeExtent.xMin, projectionlessExtent.xMin}));
    EXPECT_DOUBLE_EQ(combined.yMin, std::min({transformedExtent.yMin,
        nativeExtent.yMin, projectionlessExtent.yMin}));
    EXPECT_DOUBLE_EQ(combined.xMax, std::max({transformedExtent.xMax,
        nativeExtent.xMax, projectionlessExtent.xMax}));
    EXPECT_DOUBLE_EQ(combined.yMax, std::max({transformedExtent.yMax,
        nativeExtent.yMax, projectionlessExtent.yMax}));
    EXPECT_LT(std::abs(combined.CenterX()), 180.0);
    EXPECT_LT(std::abs(combined.CenterY()), 90.0);
    EXPECT_TRUE(IsVisible(_view.GetViewport(), combined));
    ASSERT_EQ(_view.Scene().layers.size(), 3U);
}

TEST_F(MapViewTest, ReprojectedLayerAlignsWithANativeLayerInTheMapProjection)
{
    const Projection rdNew = Projection::FromEpsg(28992);
    const Projection wgs84 = Projection::FromEpsg(4326);
    const Extent geographic{5.0, 52.0, 5.2, 52.2};
    Extent expected;
    ASSERT_TRUE(wgs84.TransformTo(rdNew).TransformBounds(geographic, expected));

    const LayerId native =
        _view.AddLayer(OpenProjectedRectangles({expected}, 28992));
    ASSERT_TRUE(_view.GetMap().Projection().has_value());
    ASSERT_EQ(_view.GetMap().Projection()->Epsg(), 28992);
    const LayerId reprojected =
        _view.AddLayer(OpenProjectedRectangles({geographic}, 4326));
    ASSERT_TRUE(_view.SetLayerDisplayProjection(
        reprojected, *_view.GetMap().Projection()));

    const Extent nativeExtent = _view.GetMap().FindLayer(native)->GetExtent();
    const Extent reprojectedExtent =
        _view.GetMap().FindLayer(reprojected)->GetExtent();
    constexpr double kMetreTolerance = 1e-3;
    EXPECT_NEAR(reprojectedExtent.xMin, nativeExtent.xMin, kMetreTolerance);
    EXPECT_NEAR(reprojectedExtent.yMin, nativeExtent.yMin, kMetreTolerance);
    EXPECT_NEAR(reprojectedExtent.xMax, nativeExtent.xMax, kMetreTolerance);
    EXPECT_NEAR(reprojectedExtent.yMax, nativeExtent.yMax, kMetreTolerance);

    const auto& scene = _view.Scene();
    ASSERT_EQ(scene.layers.size(), 2U);
    double cornerX = geographic.xMin;
    double cornerY = geographic.yMin;
    ASSERT_TRUE(wgs84.TransformTo(rdNew)(cornerX, cornerY));
    ASSERT_EQ(scene.layers[1].layerId, reprojected);
    const rendering::Point first = scene.layers[1].scene->polygons.front().front()[0];
    EXPECT_NEAR(first.x, cornerX, kMetreTolerance);
    EXPECT_NEAR(first.y, cornerY, kMetreTolerance);
    EXPECT_TRUE(nativeExtent.Contains(first.x, first.y));
}

TEST_F(MapViewTest, RebuildsCompleteSceneWhenLongitudeFilteringIsAmbiguous)
{
    ASSERT_TRUE(_view.Resize(400, 200));
    const std::shared_ptr<VectorDataset> dataset = OpenProjectedRectangles(
        std::vector<Extent>{
            {-100000.0, -100000.0, 100000.0, 100000.0},
            {18924313.0, -1000000.0, 21150790.0, 1000000.0}},
        3857);
    const LayerId layer = _view.AddLayer(dataset);
    ASSERT_TRUE(_view.SetLayerDisplayProjection(layer, Projection::FromEpsg(4326)));
    ASSERT_TRUE(_view.FitToMap(0.0));
    EXPECT_TRUE(_view.GetMap().FindLayer(layer)->GetExtent().IsValid());

    for (int zoom = 0; zoom < 4; ++zoom)
    {
        ASSERT_TRUE(_view.ZoomIn(4.0));
    }
    const auto& near = _view.Scene();
    ASSERT_EQ(near.layers.size(), 1U);
    ASSERT_TRUE(near.skippedLayers.empty());
    EXPECT_EQ(near.layers.front().scene->sourceFeatureCount, 2);
    ASSERT_EQ(near.layers.front().scene->polygons.size(), 3U);
    EXPECT_LT(std::abs(near.layers.front().scene->extent.CenterX()), 5.0);

    ASSERT_TRUE(_view.Pan(175.0, 0.0));
    const auto& distant = _view.Scene();
    ASSERT_EQ(distant.layers.size(), 1U);
    ASSERT_TRUE(distant.skippedLayers.empty());
    EXPECT_EQ(distant.layers.front().scene->sourceFeatureCount, 2);
    ASSERT_EQ(distant.layers.front().scene->polygons.size(), 3U);
    bool hasWesternLongitudeCoverage = false;
    for (std::size_t index = 0;
         index < distant.layers.front().scene->polygons.size();
         ++index)
    {
        for (const rendering::Point& point :
             distant.layers.front().scene->polygons[index].front())
        {
            hasWesternLongitudeCoverage |= std::abs(point.x) > 160.0;
        }
    }
    EXPECT_TRUE(hasWesternLongitudeCoverage);
}

TEST_F(MapViewTest, SceneIsReusedWhileViewportCoverageRemainsValid)
{
    ASSERT_TRUE(_view.Resize(300, 200));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 1.0, 1.0}}));
    const rendering::MapRenderScene& scene = _view.Scene();
    const std::shared_ptr<const rendering::VectorRenderScene> layerScene =
        scene.layers.front().scene;

    ASSERT_TRUE(_view.Pan(*_view.GetViewport().Resolution(), 0.0));
    EXPECT_EQ(_view.Scene().layers.front().scene, layerScene);

    EXPECT_TRUE(_view.InvalidateScene());
    EXPECT_EQ(&_view.Scene(), &scene);
    EXPECT_EQ(scene.layers.size(), 1U);
    EXPECT_NE(scene.layers.front().scene, layerScene);
}

TEST_F(MapViewTest, PreparedLayersRetainTheirGeometryUntilInvalidated)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    auto first = rendering::CreateVectorRenderScene(*dataset);
    auto second = rendering::CreateVectorRenderScene(*dataset);
    const std::size_t firstPolygonCoordinates =
        first.polygons.Coordinates().size();
    const std::size_t secondPolygonCoordinates =
        second.polygons.Coordinates().size();
    ASSERT_EQ(driver.readCalls, 8);

    const LayerId firstId = view.AddLayer(dataset, std::move(first));
    const LayerId secondId = view.AddLayer(dataset, std::move(second));
    ASSERT_TRUE(view.Resize(300, 200));
    ASSERT_TRUE(view.FitToMap());
    ASSERT_EQ(view.Scene().layers.size(), 2U);
    EXPECT_EQ(view.Scene().layers[0].layerId, firstId);
    EXPECT_EQ(view.Scene().layers[1].layerId, secondId);
    EXPECT_EQ(
        view.Scene().layers[0].scene->polygons.Coordinates().size(),
        firstPolygonCoordinates);
    EXPECT_EQ(
        view.Scene().layers[1].scene->polygons.Coordinates().size(),
        secondPolygonCoordinates);
    EXPECT_EQ(driver.readCalls, 8);

    EXPECT_TRUE(view.InvalidateScene());
    EXPECT_EQ(view.Scene().layers.size(), 2U);
    EXPECT_EQ(driver.readCalls, 16);
}

TEST_F(MapViewTest, SharedPreparedSceneIsStoredWithoutCopyAndOutlivesInvalidation)
{
    const auto dataset = OpenRectangles({{0.0, 0.0, 1.0, 1.0}});
    const auto prepared = std::make_shared<const rendering::VectorRenderScene>(
        rendering::CreateVectorRenderScene(*dataset));

    const LayerId id = _view.AddLayer(
        dataset, prepared, 0, prepared->styles.front());
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_EQ(_view.Scene().layers.front().layerId, id);
    EXPECT_EQ(_view.Scene().layers.front().scene, prepared);

    // A renderer holding the assembled layer scene keeps valid geometry after
    // the view drops it.
    const std::shared_ptr<const rendering::VectorRenderScene> held =
        _view.Scene().layers.front().scene;
    EXPECT_TRUE(_view.InvalidateScene());
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_NE(_view.Scene().layers.front().scene, held);
    EXPECT_TRUE(_view.RemoveLayer(id));
    ASSERT_EQ(held->polygons.size(), 1U);
    EXPECT_EQ(held->polygons.front().front().size(), 5U);
}

TEST_F(MapViewTest, PreparedLayersUseDestinationGeneratedDrawingOptions)
{
    const auto dataset = OpenRectangles({{0.0, 0.0, 1.0, 1.0}});
    const auto prepared = std::make_shared<const rendering::VectorRenderScene>(
        rendering::CreateVectorRenderScene(*dataset));

    const LayerId first = _view.AddLayer(dataset, prepared);
    const LayerId second = _view.AddLayer(dataset, prepared);

    const LayerDrawingOptions firstOptions =
        _view.GetMap().FindLayer(first)->DrawingOptions();
    const LayerDrawingOptions secondOptions =
        _view.GetMap().FindLayer(second)->DrawingOptions();
    EXPECT_NE(firstOptions.fillColor, prepared->styles.front().fillColor);
    EXPECT_NE(firstOptions.fillColor, secondOptions.fillColor);

    const auto& scene = _view.Scene();
    ASSERT_EQ(scene.layers.size(), 2U);
    EXPECT_EQ(scene.layers[0].drawingOptions, firstOptions);
    EXPECT_EQ(scene.layers[0].scene->styles.front(), firstOptions);
    EXPECT_EQ(scene.layers[1].drawingOptions, secondOptions);
    EXPECT_EQ(scene.layers[1].scene->styles.front(), secondOptions);
    EXPECT_EQ(prepared->styles.front(), LayerDrawingOptions{});
}

TEST_F(MapViewTest, PreparedLayersKeepExplicitDrawingOptionsInMapCacheAndScene)
{
    const auto dataset = OpenRectangles({{0.0, 0.0, 1.0, 1.0}});
    const auto prepared = std::make_shared<const rendering::VectorRenderScene>(
        rendering::CreateVectorRenderScene(*dataset));
    const LayerDrawingOptions options{
        .fillColor = {200, 90, 40},
        .fillTransparency = 37,
        .fillVisible = true,
        .outlineColor = {70, 20, 10},
        .outlineTransparency = 62,
        .outlineWidth = 7,
        .outlineVisible = true,
        .lineWidth = 5,
        .lineVisible = true,
        .pointDiameter = 14,
        .pointOutlineWidth = 3,
        .pointVisible = true};

    const LayerId id = _view.AddLayer(dataset, prepared, 0, options);
    const MapLayer* mapLayer = _view.GetMap().FindLayer(id);
    ASSERT_NE(mapLayer, nullptr);
    EXPECT_EQ(mapLayer->DrawingOptions(), options);

    const auto& firstScene = _view.Scene();
    ASSERT_EQ(firstScene.layers.size(), 1U);
    EXPECT_NE(firstScene.layers.front().scene, prepared);
    EXPECT_EQ(firstScene.layers.front().drawingOptions, options);
    ASSERT_FALSE(firstScene.layers.front().scene->styles.empty());
    EXPECT_EQ(firstScene.layers.front().scene->styles.front(), options);
    EXPECT_EQ(
        prepared->styles.front(),
        LayerDrawingOptions{});

    const auto& cachedScene = _view.Scene();
    ASSERT_EQ(cachedScene.layers.size(), 1U);
    EXPECT_EQ(
        cachedScene.layers.front().scene,
        firstScene.layers.front().scene);
    EXPECT_EQ(cachedScene.layers.front().drawingOptions, options);
}

TEST_F(MapViewTest, DrawingOptionsChangeKeepsGeometryAndSceneSnapshotsCoherent)
{
    VectorReadTestDriver driver;
    const std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(VectorReadTestDriver::kPath);
    rendering::VectorRenderSceneOptions sceneOptions;
    sceneOptions.prepareFillMeshes = true;
    const auto prepared = std::make_shared<const rendering::VectorRenderScene>(
        rendering::CreateVectorRenderScene(*dataset, sceneOptions));
    const LayerId id = _view.AddLayer(dataset, prepared);
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    const std::shared_ptr<const rendering::VectorRenderScene> geometry =
        _view.Scene().layers.front().scene;
    const LayerDrawingOptions originalStyle =
        geometry->styles.front();
    ASSERT_FALSE(geometry->fillMeshes.empty());
    const std::size_t meshCount = geometry->fillMeshes.size();
    const std::int64_t sourceFeatureCount = geometry->sourceFeatureCount;
    const Extent extent = geometry->extent;
    const int readsAfterBuild = driver.readCalls;

    LayerDrawingOptions updated =
        _view.GetMap().FindLayer(id)->DrawingOptions();
    updated.fillColor = {245, 40, 25};
    updated.fillTransparency = 51;
    updated.outlineColor = {70, 10, 5};
    updated.outlineTransparency = 102;
    updated.outlineWidth = 5;

    bool observed = false;
    (void)_view.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            if (change.type != MapLayerChangeType::DrawingOptionsChanged)
            {
                return;
            }
            observed = true;
            ASSERT_EQ(change.layerId, id);
            ASSERT_NE(_view.GetMap().FindLayer(id), nullptr);
            EXPECT_EQ(_view.GetMap().FindLayer(id)->DrawingOptions(), updated);
            ASSERT_EQ(_view.Scene().layers.size(), 1U);
            EXPECT_NE(_view.Scene().layers.front().scene, geometry);
            EXPECT_EQ(
                _view.Scene().layers.front().scene->styles.front(),
                updated);
            EXPECT_EQ(
                _view.Scene().layers.front().drawingOptions,
                updated);
            EXPECT_EQ(driver.readCalls, readsAfterBuild);
        });

    ASSERT_TRUE(_view.SetLayerDrawingOptions(id, updated));
    EXPECT_TRUE(observed);
    EXPECT_EQ(_view.GetMap().FindLayer(id)->DrawingOptions(), updated);
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_NE(_view.Scene().layers.front().scene, geometry);
    EXPECT_EQ(_view.Scene().layers.front().drawingOptions, updated);
    EXPECT_EQ(_view.Scene().layers.front().scene->fillMeshes.size(), meshCount);
    EXPECT_EQ(
        _view.Scene().layers.front().scene->sourceFeatureCount,
        sourceFeatureCount);
    EXPECT_DOUBLE_EQ(
        _view.Scene().layers.front().scene->extent.xMin, extent.xMin);
    EXPECT_DOUBLE_EQ(
        _view.Scene().layers.front().scene->extent.yMin, extent.yMin);
    EXPECT_DOUBLE_EQ(
        _view.Scene().layers.front().scene->extent.xMax, extent.xMax);
    EXPECT_DOUBLE_EQ(
        _view.Scene().layers.front().scene->extent.yMax, extent.yMax);
    EXPECT_EQ(driver.readCalls, readsAfterBuild);
    EXPECT_EQ(geometry->styles.front(), originalStyle);
}

TEST_F(MapViewTest, DrawingOptionsChangePreservesCategoryStyleAfterDeduplication)
{
    const auto dataset = OpenRectangles({
        {0.0, 0.0, 1.0, 1.0},
        {2.0, 2.0, 3.0, 3.0}});
    LayerDrawingOptions originalDefault;
    originalDefault.fillColor = {10, 20, 30};
    LayerDrawingOptions categoryStyle;
    categoryStyle.fillColor = {40, 50, 60};
    LayerDrawingOptions replacementDefault;
    replacementDefault.fillColor = {70, 80, 90};

    rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(*dataset);
    ASSERT_EQ(scene.features.size(), 2U);
    scene.styles = {originalDefault, categoryStyle};
    scene.features[0].styleIndex = 0;
    scene.features[0].usesDefaultStyle = true;
    scene.features[1].styleIndex = 1;
    scene.features[1].usesDefaultStyle = false;
    auto prepared =
        std::make_shared<const rendering::VectorRenderScene>(std::move(scene));
    const LayerId id =
        _view.AddLayer(dataset, prepared, 0, originalDefault);
    const LayerDrawingOptions& borrowedCategoryStyle =
        _view.Scene().layers.front().scene->styles[1];
    prepared.reset();

    ASSERT_TRUE(_view.SetLayerDrawingOptions(id, borrowedCategoryStyle));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    const rendering::VectorRenderScene& deduplicated =
        *_view.Scene().layers.front().scene;
    ASSERT_EQ(deduplicated.styles.size(), 1U);
    EXPECT_TRUE(deduplicated.features[0].usesDefaultStyle);
    EXPECT_FALSE(deduplicated.features[1].usesDefaultStyle);

    ASSERT_TRUE(_view.SetLayerDrawingOptions(id, replacementDefault));
    const rendering::VectorRenderScene& updated =
        *_view.Scene().layers.front().scene;
    ASSERT_EQ(updated.features.size(), 2U);
    EXPECT_EQ(
        updated.styles[updated.features[0].styleIndex],
        replacementDefault);
    EXPECT_EQ(
        updated.styles[updated.features[1].styleIndex],
        categoryStyle);
}

TEST_F(MapViewTest, DrawingOptionsChangePreservesInitiallyEqualCategoryStyle)
{
    const auto dataset = OpenRectangles({
        {0.0, 0.0, 1.0, 1.0},
        {2.0, 2.0, 3.0, 3.0}});
    LayerDrawingOptions originalStyle;
    originalStyle.fillColor = {10, 20, 30};
    LayerDrawingOptions replacementDefault;
    replacementDefault.fillColor = {40, 50, 60};

    rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(*dataset);
    ASSERT_EQ(scene.features.size(), 2U);
    scene.styles = {originalStyle};
    scene.features[0].usesDefaultStyle = true;
    scene.features[1].usesDefaultStyle = false;
    const auto prepared =
        std::make_shared<const rendering::VectorRenderScene>(std::move(scene));
    const LayerId id =
        _view.AddLayer(dataset, prepared, 0, originalStyle);

    ASSERT_TRUE(_view.SetLayerDrawingOptions(id, replacementDefault));
    const rendering::VectorRenderScene& updated =
        *_view.Scene().layers.front().scene;
    ASSERT_EQ(updated.features.size(), 2U);
    EXPECT_EQ(
        updated.styles[updated.features[0].styleIndex],
        replacementDefault);
    EXPECT_EQ(
        updated.styles[updated.features[1].styleIndex],
        originalStyle);
}

TEST_F(MapViewTest, NullPreparedSceneIsRejectedBeforeTheMapChanges)
{
    const auto dataset = OpenRectangles({{0.0, 0.0, 1.0, 1.0}});
    EXPECT_THROW(
        (void)_view.AddLayer(dataset, std::shared_ptr<const rendering::VectorRenderScene>{}),
        InvalidArgument);
    EXPECT_EQ(_view.GetMap().LayerCount(), 0);
    EXPECT_FALSE(_view.GetViewport().HasView());
}

TEST_F(MapViewTest, VisibilityChangesReuseCachedLayerScenes)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    const LayerId id = view.AddLayer(dataset);

    ASSERT_EQ(view.Scene().layers.size(), 1U);
    const int readsAfterBuild = driver.readCalls;
    ASSERT_GT(readsAfterBuild, 0);

    EXPECT_TRUE(view.SetLayerVisible(id, false));
    EXPECT_TRUE(view.Scene().layers.empty());
    EXPECT_EQ(driver.readCalls, readsAfterBuild);

    EXPECT_TRUE(view.SetLayerVisible(id, true));
    ASSERT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_EQ(driver.readCalls, readsAfterBuild);
}

TEST_F(MapViewTest, MovingLayersImmediatelyChangesRenderOrder)
{
    const auto dataset = OpenRectangles({{0, 0, 1, 1}});
    const LayerId first = _view.AddLayer(dataset);
    const LayerId second = _view.AddLayer(dataset);

    ASSERT_EQ(_view.Scene().layers.size(), 2U);
    EXPECT_EQ(_view.Scene().layers[0].layerId, first);
    EXPECT_EQ(_view.Scene().layers[1].layerId, second);

    ASSERT_TRUE(_view.MoveLayer(first, 1));
    ASSERT_EQ(_view.Scene().layers.size(), 2U);
    EXPECT_EQ(_view.Scene().layers[0].layerId, second);
    EXPECT_EQ(_view.Scene().layers[1].layerId, first);
}

TEST_F(MapViewTest, PublishesLayerChangesAfterRenderSceneStateIsCoherent)
{
    const auto dataset = OpenRectangles({{0, 0, 1, 1}});
    const auto prepared = std::make_shared<const rendering::VectorRenderScene>(
        rendering::CreateVectorRenderScene(*dataset));
    std::vector<std::vector<LayerId>> observedOrders;
    (void)_view.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            if (change.type != MapLayerChangeType::Added &&
                change.type != MapLayerChangeType::Moved &&
                change.type != MapLayerChangeType::VisibilityChanged &&
                change.type != MapLayerChangeType::Removed &&
                change.type != MapLayerChangeType::Cleared)
            {
                return;
            }
            std::vector<LayerId> order;
            for (const auto& layer : _view.Scene().layers)
            {
                order.push_back(layer.layerId);
            }
            observedOrders.push_back(std::move(order));
        });

    const LayerId first = _view.AddLayer(dataset, prepared);
    const LayerId second = _view.AddLayer(dataset);
    ASSERT_TRUE(_view.MoveLayer(first, 1));
    ASSERT_TRUE(_view.SetLayerVisible(first, false));
    ASSERT_TRUE(_view.RemoveLayer(second));
    ASSERT_TRUE(_view.ClearLayers());

    ASSERT_EQ(observedOrders.size(), 6U);
    EXPECT_EQ(observedOrders[0], (std::vector<LayerId>{first}));
    EXPECT_EQ(
        observedOrders[1],
        (std::vector<LayerId>{first, second}));
    EXPECT_EQ(
        observedOrders[2],
        (std::vector<LayerId>{second, first}));
    EXPECT_EQ(observedOrders[3], (std::vector<LayerId>{second}));
    EXPECT_TRUE(observedOrders[4].empty());
    EXPECT_TRUE(observedOrders[5].empty());
}

TEST_F(MapViewTest, HiddenLayerIsBuiltOnlyWhenFirstShown)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    const LayerId id = view.AddLayer(dataset);
    const int readsAfterAdd = driver.readCalls;
    ASSERT_TRUE(view.SetLayerVisible(id, false));

    EXPECT_TRUE(view.Scene().layers.empty());
    EXPECT_EQ(driver.readCalls, readsAfterAdd);

    ASSERT_TRUE(view.SetLayerVisible(id, true));
    ASSERT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_GT(driver.readCalls, readsAfterAdd);
    const int readsAfterBuild = driver.readCalls;

    EXPECT_TRUE(view.SetLayerVisible(id, false));
    EXPECT_TRUE(view.SetLayerVisible(id, true));
    EXPECT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_EQ(driver.readCalls, readsAfterBuild);
}

TEST_F(MapViewTest, InvalidatingOneLayerRebuildsOnlyThatLayer)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    const LayerId first = view.AddLayer(dataset);
    const LayerId second = view.AddLayer(dataset);

    ASSERT_EQ(view.Scene().layers.size(), 2U);
    const int readsAfterBuild = driver.readCalls;
    ASSERT_GT(readsAfterBuild, 0);

    EXPECT_FALSE(view.InvalidateLayerScene(LayerId{}));
    EXPECT_TRUE(view.InvalidateLayerScene(first));
    ASSERT_EQ(view.Scene().layers.size(), 2U);
    const int readsForOneLayer = driver.readCalls - readsAfterBuild;
    EXPECT_GT(readsForOneLayer, 0);
    EXPECT_LT(readsForOneLayer, readsAfterBuild);
    EXPECT_EQ(view.Scene().layers[0].layerId, first);
    EXPECT_EQ(view.Scene().layers[1].layerId, second);
}

TEST_F(MapViewTest, CategoryMutationsInvalidateOnlyTheAffectedLayer)
{
    const auto dataset = OpenRectangles({
        {0.0, 0.0, 1.0, 1.0},
        {2.0, 2.0, 3.0, 3.0}});
    const LayerId first = _view.AddLayer(dataset);
    const LayerId second = _view.AddLayer(dataset);
    ASSERT_EQ(_view.Scene().layers.size(), 2U);
    const std::shared_ptr<const rendering::VectorRenderScene>
        unaffected = _view.Scene().layers[1].scene;
    std::int64_t notifications = 0;
    (void)_view.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            if (change.type == MapLayerChangeType::CategoriesChanged)
            {
                EXPECT_EQ(change.layerId, first);
                ++notifications;
            }
        });

    const auto mutateAndExpectRebuild = [&](const auto& mutation)
    {
        const std::shared_ptr<const rendering::VectorRenderScene> previous =
            _view.Scene().layers[0].scene;
        ASSERT_TRUE(mutation());
        const auto& updated = _view.Scene();
        ASSERT_EQ(updated.layers.size(), 2U);
        EXPECT_NE(updated.layers[0].scene, previous);
        EXPECT_EQ(updated.layers[1].scene, unaffected);
    };
    const auto mutateAndExpectRetention = [&](const auto& mutation)
    {
        const std::shared_ptr<const rendering::VectorRenderScene> previous =
            _view.Scene().layers[0].scene;
        ASSERT_TRUE(mutation());
        const auto& updated = _view.Scene();
        ASSERT_EQ(updated.layers.size(), 2U);
        EXPECT_EQ(updated.layers[0].scene, previous);
        EXPECT_EQ(updated.layers[1].scene, unaffected);
    };

    LayerDrawingOptions style;
    style.fillColor = {190, 30, 70};
    std::optional<CategoryId> firstCategory;
    mutateAndExpectRebuild(
        [&]
        {
            firstCategory = _view.AddCategory(
                first, "First", "1 = 1", style);
            return firstCategory.has_value();
        });
    std::optional<CategoryId> secondCategory;
    mutateAndExpectRebuild(
        [&]
        {
            secondCategory = _view.AddCategory(
                first, "Second", "1 = 2", style);
            return secondCategory.has_value();
        });
    mutateAndExpectRebuild(
        [&]
        {
            return _view.MoveCategory(
                first, *secondCategory, 0);
        });
    mutateAndExpectRetention(
        [&]
        {
            return _view.SetCategoryName(
                first, *firstCategory, "Renamed");
        });
    mutateAndExpectRebuild(
        [&]
        {
            return _view.SetCategoryExpression(
                first, *firstCategory, "1 = 0");
        });
    LayerDrawingOptions updatedStyle = style;
    updatedStyle.fillColor = {20, 120, 210};
    mutateAndExpectRebuild(
        [&]
        {
            return _view.SetCategoryDrawingOptions(
                first, *firstCategory, updatedStyle);
        });
    mutateAndExpectRebuild(
        [&]
        {
            return _view.SetCategoryEnabled(
                first, *secondCategory, false);
        });
    mutateAndExpectRebuild(
        [&]
        {
            return _view.RemoveCategory(first, *firstCategory);
        });
    mutateAndExpectRebuild(
        [&]
        {
            return _view.ClearCategories(first);
        });

    EXPECT_EQ(notifications, 9);
    EXPECT_EQ(_view.GetMap().FindLayer(first)->Categories().Count(), 0);
}

TEST_F(MapViewTest, RemovingOrClearingLayersDoesNotRebuildSurvivingScenes)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    const LayerId first = view.AddLayer(dataset);
    const LayerId second = view.AddLayer(dataset);
    const LayerId third = view.AddLayer(dataset);
    ASSERT_EQ(view.Scene().layers.size(), 3U);
    const int readsAfterBuild = driver.readCalls;

    ASSERT_TRUE(view.SetLayerVisible(second, false));
    ASSERT_TRUE(view.RemoveLayer(first));
    ASSERT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_EQ(view.Scene().layers.front().layerId, third);
    EXPECT_EQ(driver.readCalls, readsAfterBuild);
    EXPECT_FALSE(view.InvalidateLayerScene(first));
    ASSERT_TRUE(view.SetLayerVisible(second, true));
    ASSERT_EQ(view.Scene().layers.size(), 2U);
    EXPECT_EQ(view.Scene().layers[0].layerId, second);
    EXPECT_EQ(view.Scene().layers[1].layerId, third);
    EXPECT_EQ(driver.readCalls, readsAfterBuild);

    ASSERT_TRUE(view.ClearLayers());
    EXPECT_TRUE(view.Scene().layers.empty());
    EXPECT_TRUE(view.Scene().skippedLayers.empty());
    const LayerId replacement = view.AddLayer(dataset);
    ASSERT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_EQ(view.Scene().layers.front().layerId, replacement);
    EXPECT_EQ(driver.readCalls - readsAfterBuild, readsAfterBuild / 3);
}

TEST_F(MapViewTest, InvalidatingAHiddenLayerDefersItsRebuildUntilShown)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    const LayerId id = view.AddLayer(dataset);
    ASSERT_EQ(view.Scene().layers.size(), 1U);
    const int readsAfterBuild = driver.readCalls;

    ASSERT_TRUE(view.SetLayerVisible(id, false));
    ASSERT_TRUE(view.InvalidateLayerScene(id));
    EXPECT_TRUE(view.Scene().layers.empty());
    EXPECT_EQ(driver.readCalls, readsAfterBuild);
    ASSERT_TRUE(view.SetLayerVisible(id, true));
    EXPECT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_EQ(driver.readCalls, 2 * readsAfterBuild);
}

TEST_F(MapViewTest, FailedLayerIsRetriedWithoutRebuildingTheOtherLayers)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    ASSERT_TRUE(view.Resize(300, 200));
    const LayerId first = view.AddLayer(dataset);
    ASSERT_EQ(view.Scene().layers.size(), 1U);
    const LayerId second = view.AddLayer(dataset);
    driver.failOnSecondRead = true;
    const GdalEnvironment::QuietScope quiet;

    ASSERT_EQ(view.Scene().layers.size(), 1U);
    EXPECT_EQ(view.Scene().layers.front().layerId, first);
    ASSERT_EQ(view.Scene().skippedLayers.size(), 1U);
    EXPECT_EQ(view.Scene().skippedLayers.front().layerId, second);
    EXPECT_EQ(view.Scene().skippedLayers.front().reason, rendering::LayerSkipReason::Failed);
    EXPECT_NE(view.Scene().skippedLayers.front().message.find("Simulated feature read failure"),
              std::string::npos);
    const int readsAfterFailure = driver.readCalls;

    driver.failOnSecondRead = false;
    ASSERT_TRUE(view.InvalidateLayerScene(second));
    ASSERT_EQ(view.Scene().layers.size(), 2U);
    EXPECT_EQ(view.Scene().layers[0].layerId, first);
    EXPECT_EQ(view.Scene().layers[1].layerId, second);
    EXPECT_TRUE(view.Scene().skippedLayers.empty());
    EXPECT_EQ(driver.readCalls - readsAfterFailure, 4);
}

TEST_F(MapViewTest, AllocationFailurePreservesThePublishedSceneAndAllowsRetry)
{
    VectorReadTestDriver driver;
    std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    ASSERT_TRUE(view.Resize(300, 200));
    const LayerId first = view.AddLayer(dataset);
    const auto& scene = view.Scene();
    ASSERT_EQ(scene.layers.size(), 1U);
    const auto* coordinates = scene.layers.front().scene->polygons.Coordinates().data();
    const LayerId second = view.AddLayer(dataset);
    driver.failExtentCapabilityAllocation = true;

    EXPECT_THROW((void)view.Scene(), std::bad_alloc);
    ASSERT_EQ(scene.layers.size(), 1U);
    EXPECT_EQ(scene.layers.front().layerId, first);
    EXPECT_EQ(scene.layers.front().scene->polygons.Coordinates().data(), coordinates);
    EXPECT_TRUE(scene.skippedLayers.empty());

    driver.failExtentCapabilityAllocation = false;
    ASSERT_EQ(view.Scene().layers.size(), 2U);
    EXPECT_EQ(scene.layers[0].layerId, first);
    EXPECT_EQ(scene.layers[1].layerId, second);
}

TEST_F(MapViewTest, InterruptedViewportRefreshPreservesThePublishedSceneAndRetries)
{
    VectorReadTestDriver driver;
    driver.fastSpatialFilter = true;
    std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(VectorReadTestDriver::kPath);
    MapView view;
    ASSERT_TRUE(view.Resize(300, 200));
    const LayerId layer = view.AddLayer(dataset);
    const auto& published = view.Scene();
    ASSERT_EQ(published.layers.size(), 1U);
    EXPECT_EQ(published.layers.front().layerId, layer);
    const std::shared_ptr<const rendering::VectorRenderScene> original =
        published.layers.front().scene;

    ASSERT_TRUE(view.Pan(1000.0, 0.0));
    driver.failExtentCapabilityAllocation = true;

    EXPECT_THROW((void)view.Scene(), std::bad_alloc);
    EXPECT_EQ(published.layers.front().scene, original);

    driver.failExtentCapabilityAllocation = false;
    const auto& refreshed = view.Scene();
    ASSERT_EQ(refreshed.layers.size(), 1U);
    EXPECT_EQ(refreshed.layers.front().layerId, layer);
    EXPECT_NE(refreshed.layers.front().scene, original);
    EXPECT_TRUE(refreshed.skippedLayers.empty());
}

TEST_F(MapViewTest, ComplexSceneMeshesSurviveViewportChanges)
{
    const std::shared_ptr<VectorDataset> dataset = OpenComplexPolygons();
    _view.AddLayer(
        dataset,
        rendering::CreateVectorRenderScene(
            *dataset,
            rendering::VectorRenderSceneOptions{.prepareFillMeshes = true}));
    ASSERT_TRUE(_view.Resize(300, 200));

    const rendering::MapRenderScene& scene = _view.Scene();
    ASSERT_EQ(scene.layers.size(), 1U);
    const rendering::VectorRenderScene& layerScene = *scene.layers.front().scene;
    ASSERT_EQ(layerScene.polygons.size(), 2U);
    ASSERT_EQ(layerScene.fillMeshes.size(), 2U);
    // Both the concave component and the holed component are triangulated.
    ASSERT_TRUE(layerScene.fillMeshes[0].has_value());
    ASSERT_TRUE(layerScene.fillMeshes[1].has_value());
    const void* meshStorage = layerScene.fillMeshes.data();
    const void* holedMeshVertices = layerScene.fillMeshes[1]->vertices.data();
    const std::size_t holedMeshIndices = layerScene.fillMeshes[1]->indices.size();
    const std::size_t holedPolygonRings = layerScene.polygons[1].size();
    ASSERT_EQ(holedPolygonRings, 2U);

    // Resizing, zooming, and panning change the viewport only: the scene and
    // its triangulated meshes stay alive and are not rebuilt.
    ASSERT_TRUE(_view.Resize(640, 480));
    EXPECT_EQ(&_view.Scene(), &scene);
    EXPECT_EQ(_view.Scene().layers.front().scene->fillMeshes.data(), meshStorage);
    EXPECT_EQ(_view.Scene().layers.front().scene->fillMeshes[1]->vertices.data(),
              holedMeshVertices);

    ASSERT_TRUE(_view.ZoomIn());
    ASSERT_TRUE(_view.ZoomOut());
    ASSERT_TRUE(_view.ZoomAt(ScreenPoint{150.0, 100.0}, 2.0));
    ASSERT_TRUE(_view.Pan(1.0, -0.5));
    EXPECT_EQ(&_view.Scene(), &scene);
    const rendering::VectorRenderScene& navigated = *_view.Scene().layers.front().scene;
    EXPECT_EQ(navigated.fillMeshes[1]->vertices.data(), holedMeshVertices);
    EXPECT_EQ(navigated.fillMeshes[1]->indices.size(), holedMeshIndices);
    EXPECT_EQ(navigated.polygons[1].size(), holedPolygonRings);

    // Reassembly keeps complete prepared meshes and original rings for
    // outlines and GDI, even when that scene lies outside the current view.
    const auto secondDataset = OpenRectangles({{100.0, 0.0, 110.0, 10.0}});
    const LayerId second = _view.AddLayer(
        secondDataset, rendering::CreateVectorRenderScene(*secondDataset));
    ASSERT_EQ(_view.Scene().layers.size(), 2U);
    const rendering::VectorRenderScene& rebuilt = *_view.Scene().layers.front().scene;
    ASSERT_EQ(rebuilt.polygons.size(), 2U);
    ASSERT_EQ(rebuilt.fillMeshes.size(), 2U);
    EXPECT_TRUE(rebuilt.fillMeshes[0].has_value());
    EXPECT_TRUE(rebuilt.fillMeshes[1].has_value());
    EXPECT_EQ(rebuilt.polygons[1].size(), holedPolygonRings);

    EXPECT_TRUE(_view.RemoveLayer(second));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_TRUE(_view.Scene().layers.front().scene->fillMeshes[1].has_value());
}

TEST_F(MapViewTest, FiltersAutomaticScenesToThePaddedViewportAndReusesSmallPans)
{
    ASSERT_TRUE(_view.Resize(100, 100));
    const auto nearDataset = OpenRectangles({{0.0, 0.0, 10.0, 10.0}});
    const auto farDataset = OpenRectangles({{1000.0, 0.0, 1010.0, 10.0}});
    const LayerId near = _view.AddLayer(nearDataset);
    const LayerId far = _view.AddLayer(farDataset);

    const rendering::MapRenderScene& firstScene = _view.Scene();
    ASSERT_EQ(firstScene.layers.size(), 1U);
    EXPECT_EQ(firstScene.layers.front().layerId, near);
    ASSERT_EQ(firstScene.skippedLayers.size(), 1U);
    EXPECT_EQ(firstScene.skippedLayers.front().layerId, far);
    EXPECT_EQ(firstScene.skippedLayers.front().reason,
              rendering::LayerSkipReason::OutsideViewport);
    const void* coordinates = firstScene.layers.front().scene->polygons.Coordinates().data();

    ASSERT_TRUE(_view.Pan(1.0, 0.0));
    EXPECT_EQ(&_view.Scene(), &firstScene);
    EXPECT_EQ(_view.Scene().layers.front().scene->polygons.Coordinates().data(),
              coordinates);

    ASSERT_TRUE(_view.Pan(1000.0, 0.0));
    const rendering::MapRenderScene& movedScene = _view.Scene();
    ASSERT_EQ(movedScene.layers.size(), 1U);
    EXPECT_EQ(movedScene.layers.front().layerId, far);
    ASSERT_EQ(movedScene.skippedLayers.size(), 1U);
    EXPECT_EQ(movedScene.skippedLayers.front().layerId, near);
}

TEST_F(MapViewTest, ReusesGeometryThatBecomesVisibleInsideTheProcessingMargin)
{
    ASSERT_TRUE(_view.Resize(100, 100));
    const LayerId near = _view.AddLayer(
        OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);

    const Viewport& viewport = _view.GetViewport();
    const Extent visible = viewport.VisibleExtent();
    const double resolution = *viewport.Resolution();
    const Extent marginFeature{
        visible.xMax + resolution,
        visible.yMin,
        visible.xMax + 2.0 * resolution,
        visible.yMin + 2.0 * resolution};
    const LayerId margin = _view.AddLayer(OpenRectangles({marginFeature}));

    const auto& prepared = _view.Scene();
    ASSERT_EQ(prepared.layers.size(), 2U);
    EXPECT_EQ(prepared.layers[0].layerId, near);
    EXPECT_EQ(prepared.layers[1].layerId, margin);
    const std::shared_ptr<const rendering::VectorRenderScene> marginScene =
        prepared.layers[1].scene;
    EXPECT_FALSE(IsVisible(viewport, marginFeature));

    ASSERT_TRUE(_view.Pan(3.0 * resolution, 0.0));
    const auto& panned = _view.Scene();
    EXPECT_EQ(panned.layers[1].scene, marginScene);
    EXPECT_TRUE(IsVisible(_view.GetViewport(), marginFeature));
}

TEST_F(MapViewTest, RebuildsFilteredScenesWhenTheViewportGrowsOrZoomsOut)
{
    ASSERT_TRUE(_view.Resize(100, 100));
    const LayerId layer = _view.AddLayer(
        OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const auto& initial = _view.Scene();
    ASSERT_EQ(initial.layers.size(), 1U);
    EXPECT_EQ(initial.layers.front().layerId, layer);
    const std::shared_ptr<const rendering::VectorRenderScene> initialScene =
        initial.layers.front().scene;

    ASSERT_TRUE(_view.Resize(400, 400));
    const auto& resized = _view.Scene();
    ASSERT_EQ(resized.layers.size(), 1U);
    EXPECT_NE(resized.layers.front().scene, initialScene);
    const std::shared_ptr<const rendering::VectorRenderScene> resizedScene =
        resized.layers.front().scene;

    ASSERT_TRUE(_view.ZoomOut(4.0));
    const auto& zoomed = _view.Scene();
    ASSERT_EQ(zoomed.layers.size(), 1U);
    EXPECT_NE(zoomed.layers.front().scene, resizedScene);
}

TEST_F(MapViewTest, AwaitingViewportSceneIsRefilteredAfterResize)
{
    MapView view;
    view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 10.0},
                                  {20.0, 20.0, 30.0, 30.0}}));
    const auto& withoutViewport = view.Scene();
    ASSERT_EQ(withoutViewport.layers.size(), 1U);
    ASSERT_EQ(withoutViewport.layers.front().scene->polygons.size(), 2U);
    const std::shared_ptr<const rendering::VectorRenderScene> complete =
        withoutViewport.layers.front().scene;

    ASSERT_TRUE(view.Resize(100, 100));
    const auto& resized = view.Scene();
    ASSERT_EQ(resized.layers.size(), 1U);
    EXPECT_NE(resized.layers.front().scene, complete);
}

TEST_F(MapViewTest, DriverWithoutFastSpatialFilterKeepsItsCompleteScene)
{
    VectorReadTestDriver driver;
    driver.fastExtent = true;
    MapView view;
    ASSERT_TRUE(view.Resize(100, 100));
    const LayerId layer = view.AddLayer(
        VectorDataset::Open(VectorReadTestDriver::kPath));
    const auto& initial = view.Scene();
    ASSERT_EQ(initial.layers.size(), 1U);
    EXPECT_EQ(initial.layers.front().layerId, layer);
    const std::shared_ptr<const rendering::VectorRenderScene> complete =
        initial.layers.front().scene;

    ASSERT_TRUE(view.Pan(1000.0, 0.0));
    const auto& panned = view.Scene();
    ASSERT_EQ(panned.layers.size(), 1U);
    EXPECT_EQ(panned.layers.front().scene, complete);
    EXPECT_EQ(panned.layers.front().scene->sourceFeatureCount, 3);
    EXPECT_EQ(driver.readCalls, 4);
}

TEST_F(MapViewTest, SpatialFilterFailureFallsBackToACompleteScene)
{
    VectorReadTestDriver driver;
    driver.fastExtent = true;
    driver.fastSpatialFilter = true;
    driver.failSpatialFilter = true;
    MapView view;
    ASSERT_TRUE(view.Resize(100, 100));
    const LayerId layer = view.AddLayer(
        VectorDataset::Open(VectorReadTestDriver::kPath));
    const GdalEnvironment::QuietScope quiet;

    const auto& scene = view.Scene();
    ASSERT_EQ(scene.layers.size(), 1U);
    EXPECT_EQ(scene.layers.front().layerId, layer);
    EXPECT_EQ(scene.layers.front().scene->sourceFeatureCount, 3);
    EXPECT_TRUE(scene.skippedLayers.empty());
    EXPECT_GE(driver.spatialFilterCalls, 2);

    const std::shared_ptr<const rendering::VectorRenderScene> complete =
        scene.layers.front().scene;
    ASSERT_TRUE(view.Pan(1000.0, 0.0));
    EXPECT_EQ(view.Scene().layers.front().scene, complete);
}

TEST_F(MapViewTest, PreparedSceneRemainsCompleteAfterALargePan)
{
    ASSERT_TRUE(_view.Resize(100, 100));
    const auto dataset = OpenRectangles({{0.0, 0.0, 10.0, 10.0}});
    const LayerId layer = _view.AddLayer(
        dataset, rendering::CreateVectorRenderScene(*dataset));
    const auto& initial = _view.Scene();
    ASSERT_EQ(initial.layers.size(), 1U);
    EXPECT_EQ(initial.layers.front().layerId, layer);
    const std::shared_ptr<const rendering::VectorRenderScene> complete =
        initial.layers.front().scene;

    ASSERT_TRUE(_view.Pan(1000.0, 0.0));
    const auto& panned = _view.Scene();
    ASSERT_EQ(panned.layers.size(), 1U);
    EXPECT_EQ(panned.layers.front().scene, complete);
}

TEST_F(MapViewTest, ShowingALayerAfterPanRebuildsItsFilteredSelection)
{
    ASSERT_TRUE(_view.Resize(100, 100));
    const LayerId near = _view.AddLayer(
        OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const LayerId far = _view.AddLayer(
        OpenRectangles({{1000.0, 0.0, 1010.0, 10.0}}));
    const auto& initial = _view.Scene();
    ASSERT_EQ(initial.layers.size(), 1U);
    const std::shared_ptr<const rendering::VectorRenderScene> nearScene =
        initial.layers.front().scene;

    ASSERT_TRUE(_view.SetLayerVisible(near, false));
    ASSERT_EQ(_view.Scene().skippedLayers.size(), 2U);
    ASSERT_TRUE(_view.Pan(1000.0, 0.0));
    ASSERT_TRUE(_view.SetLayerVisible(near, true));
    const auto& shown = _view.Scene();
    ASSERT_EQ(shown.layers.size(), 1U);
    EXPECT_EQ(shown.layers.front().layerId, far);
    ASSERT_TRUE(_view.Pan(-1000.0, 0.0));
    const auto& returned = _view.Scene();
    ASSERT_EQ(returned.layers.size(), 1U);
    EXPECT_EQ(returned.layers.front().layerId, near);
    EXPECT_NE(returned.layers.front().scene, nearScene);
}

TEST_F(MapViewTest, PreparedEmptyLayerPreservesExistingAndStaleScenes)
{
    const LayerId first = _view.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    auto empty = OpenRectangles({});
    const LayerId emptyId = _view.AddLayer(empty, rendering::VectorRenderScene{});
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_EQ(_view.Scene().layers.front().layerId, first);
    ASSERT_EQ(_view.Scene().skippedLayers.size(), 1U);
    EXPECT_EQ(_view.Scene().skippedLayers.front().layerId, emptyId);
    EXPECT_EQ(_view.Scene().skippedLayers.front().reason,
              rendering::LayerSkipReason::NoGeometry);

    EXPECT_TRUE(_view.SetLayerVisible(first, false));
    const auto dataset = OpenRectangles({{2, 2, 3, 3}});
    const LayerId last = _view.AddLayer(
        dataset, rendering::CreateVectorRenderScene(*dataset));
    ASSERT_EQ(_view.Scene().layers.size(), 1U);
    EXPECT_EQ(_view.Scene().layers.front().layerId, last);
    ASSERT_EQ(_view.Scene().skippedLayers.size(), 2U);
    EXPECT_EQ(_view.Scene().skippedLayers.front().reason,
              rendering::LayerSkipReason::Hidden);
}

TEST_F(MapViewTest, ClearingLayersKeepsTheView)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const MapPoint center = *_view.GetViewport().Center();

    ASSERT_TRUE(_view.ClearLayers());

    ASSERT_TRUE(_view.GetViewport().HasView());
    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->x, center.x);
    EXPECT_FALSE(_view.FitToMap());
}

TEST_F(MapViewTest, ZoomToMapWithOneLayerCentersAndFitsIt)
{
    ASSERT_TRUE(_view.Resize(201, 101));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    ASSERT_TRUE(_view.ZoomIn(8.0));
    ASSERT_TRUE(_view.Pan(100.0, 100.0));

    ASSERT_TRUE(_view.FitToMap(0.0));

    const Viewport& viewport = _view.GetViewport();
    EXPECT_NEAR(viewport.Center()->x, 5.0, kTolerance);
    EXPECT_NEAR(viewport.Center()->y, 2.5, kTolerance);
    // 10 x 5 map units over 200 x 100 pixel-center spans: both axes fit exactly.
    EXPECT_NEAR(*viewport.Resolution(), 0.05, kTolerance);
}

TEST_F(MapViewTest, ZoomToMapWithMultipleLayersShowsAllOfThem)
{
    ASSERT_TRUE(_view.Resize(300, 300));
    const Extent first{0.0, 0.0, 10.0, 10.0};
    const Extent second{-50.0, 20.0, -40.0, 30.0};
    const Extent third{200.0, -100.0, 210.0, -90.0};
    _view.AddLayer(OpenRectangles({first}));
    _view.AddLayer(OpenRectangles({second}));
    _view.AddLayer(OpenRectangles({third}));

    ASSERT_TRUE(_view.FitToMap());

    const Viewport& viewport = _view.GetViewport();
    for (const Extent& extent : {first, second, third})
    {
        EXPECT_TRUE(IsVisible(viewport, extent));
    }
    EXPECT_NEAR(viewport.Center()->x, 80.0, kTolerance);
    EXPECT_NEAR(viewport.Center()->y, -35.0, kTolerance);
}

TEST_F(MapViewTest, ZoomToMapOnAnEmptyMapKeepsTheView)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    EXPECT_FALSE(_view.FitToMap());
    EXPECT_FALSE(_view.GetViewport().HasView());

    const LayerId id = _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    ASSERT_TRUE(_view.SetLayerVisible(id, false));
    const MapPoint center = *_view.GetViewport().Center();

    // Only hidden layers: no visible extent, so the view stays.
    EXPECT_FALSE(_view.FitToMap());
    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->x, center.x);
}

TEST_F(MapViewTest, ZoomToLayerFitsLargeAndSmallLayers)
{
    ASSERT_TRUE(_view.Resize(400, 200));
    const Extent large{-1000.0, -500.0, 1000.0, 500.0};
    const Extent small{10.0, 10.0, 10.5, 10.25};
    const LayerId largeId = _view.AddLayer(OpenRectangles({large}));
    const LayerId smallId = _view.AddLayer(OpenRectangles({small}));

    ASSERT_TRUE(_view.ZoomToLayer(smallId, 0.0));
    const Viewport& viewport = _view.GetViewport();
    EXPECT_NEAR(viewport.Center()->x, 10.25, kTolerance);
    EXPECT_NEAR(viewport.Center()->y, 10.125, kTolerance);
    EXPECT_TRUE(IsVisible(viewport, small));
    EXPECT_FALSE(IsVisible(viewport, large));
    const double smallResolution = *viewport.Resolution();

    ASSERT_TRUE(_view.ZoomToLayer(largeId, 0.0));
    EXPECT_NEAR(viewport.Center()->x, 0.0, kTolerance);
    EXPECT_NEAR(viewport.Center()->y, 0.0, kTolerance);
    EXPECT_TRUE(IsVisible(viewport, large));
    EXPECT_NEAR(*viewport.Resolution() / smallResolution, 4000.0, 1e-6);
}

TEST_F(MapViewTest, ZoomToLayerAppliesPaddingAndFitsHiddenLayers)
{
    ASSERT_TRUE(_view.Resize(201, 201));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const LayerId hidden = _view.AddLayer(OpenRectangles({{100.0, 100.0, 120.0, 120.0}}));
    ASSERT_TRUE(_view.SetLayerVisible(hidden, false));

    ASSERT_TRUE(_view.ZoomToLayer(hidden, 50.0));

    const Viewport& viewport = _view.GetViewport();
    EXPECT_NEAR(viewport.Center()->x, 110.0, kTolerance);
    // 20 map units over 200 - 2 * 50 pixels between the outer pixel centers.
    EXPECT_NEAR(*viewport.Resolution(), 0.2, kTolerance);
    EXPECT_THROW((void)_view.ZoomToLayer(hidden, -1.0), InvalidArgument);
}

TEST_F(MapViewTest, ZoomToMissingOrEmptyLayerKeepsTheView)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    const LayerId id = _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const LayerId empty = _view.AddLayer(OpenRectangles({}));
    const MapPoint center = *_view.GetViewport().Center();
    const double resolution = *_view.GetViewport().Resolution();

    EXPECT_FALSE(_view.ZoomToLayer(empty));
    ASSERT_TRUE(_view.RemoveLayer(id));
    EXPECT_FALSE(_view.ZoomToLayer(id));
    EXPECT_FALSE(_view.ZoomToLayer(LayerId{}));

    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->x, center.x);
    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->y, center.y);
    EXPECT_DOUBLE_EQ(*_view.GetViewport().Resolution(), resolution);
}

TEST_F(MapViewTest, ZoomToLayerBeforeTheViewportHasASizeHappensOnFirstResize)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 100.0, 100.0}}));
    const LayerId target = _view.AddLayer(OpenRectangles({{50.0, 50.0, 51.0, 51.0}}));

    EXPECT_FALSE(_view.FitToMap(20.0));
    EXPECT_FALSE(_view.ZoomToLayer(target, 0.0));
    ASSERT_TRUE(_view.Resize(101, 101));

    EXPECT_NEAR(_view.GetViewport().Center()->x, 50.5, kTolerance);
    EXPECT_NEAR(*_view.GetViewport().Resolution(), 0.01, kTolerance);
}

TEST_F(MapViewTest, FitToMapReplacesAPendingZoomToLayer)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 100.0, 100.0}}));
    const LayerId target = _view.AddLayer(OpenRectangles({{50.0, 50.0, 51.0, 51.0}}));
    EXPECT_FALSE(_view.ZoomToLayer(target, 20.0));
    EXPECT_FALSE(_view.FitToMap(0.0));

    ASSERT_TRUE(_view.Resize(101, 101));

    EXPECT_NEAR(_view.GetViewport().Center()->x, 50.0, kTolerance);
    EXPECT_NEAR(_view.GetViewport().Center()->y, 50.0, kTolerance);
    EXPECT_NEAR(*_view.GetViewport().Resolution(), 1.0, kTolerance);
}

TEST_F(MapViewTest, ZoomToMissingLayerCancelsAPendingMapFit)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const LayerId removed = _view.AddLayer(OpenRectangles({{50.0, 50.0, 51.0, 51.0}}));
    ASSERT_TRUE(_view.RemoveLayer(removed));
    EXPECT_FALSE(_view.FitToMap());
    EXPECT_FALSE(_view.ZoomToLayer(removed));

    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_FALSE(_view.GetViewport().HasView());
    EXPECT_FALSE(_view.Resize(200, 100));
}

TEST_F(MapViewTest, ZoomToEmptyLayerCancelsAPendingMapFit)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const LayerId empty = _view.AddLayer(OpenRectangles({}));
    EXPECT_FALSE(_view.FitToMap());
    EXPECT_FALSE(_view.ZoomToLayer(empty));

    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_FALSE(_view.GetViewport().HasView());
}

TEST_F(MapViewTest, PendingZoomToRemovedLayerIsDropped)
{
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 10.0}}));
    const LayerId target = _view.AddLayer(OpenRectangles({{50.0, 50.0, 51.0, 51.0}}));
    EXPECT_FALSE(_view.ZoomToLayer(target));
    ASSERT_TRUE(_view.RemoveLayer(target));

    ASSERT_TRUE(_view.Resize(200, 100));

    // The removed layer cannot be fitted, and no fit stays pending.
    EXPECT_FALSE(_view.GetViewport().HasView());
    ASSERT_TRUE(_view.Resize(0, 0));
    EXPECT_TRUE(_view.Resize(200, 100));
    EXPECT_FALSE(_view.GetViewport().HasView());
}

TEST_F(MapViewTest, ZoomInAndOutUseTheFactorAndKeepTheCenter)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const Viewport& viewport = _view.GetViewport();
    const MapPoint center = *viewport.Center();
    const double resolution = *viewport.Resolution();

    ASSERT_TRUE(_view.ZoomIn());
    EXPECT_DOUBLE_EQ(*viewport.Resolution(), resolution / MapView::kDefaultZoomFactor);
    ASSERT_TRUE(_view.ZoomIn(4.0));
    EXPECT_DOUBLE_EQ(*viewport.Resolution(), resolution / 8.0);
    ASSERT_TRUE(_view.ZoomOut(1.5));
    EXPECT_DOUBLE_EQ(*viewport.Resolution(), resolution / 8.0 * 1.5);
    ASSERT_TRUE(_view.ZoomOut());
    EXPECT_DOUBLE_EQ(*viewport.Resolution(), resolution / 8.0 * 1.5 * 2.0);

    EXPECT_DOUBLE_EQ(viewport.Center()->x, center.x);
    EXPECT_DOUBLE_EQ(viewport.Center()->y, center.y);
}

TEST_F(MapViewTest, ZoomInAndOutRejectFactorsThatDoNotZoom)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const double resolution = *_view.GetViewport().Resolution();

    for (const double factor : {1.0, 0.5, 0.0, -2.0, std::numeric_limits<double>::quiet_NaN(),
                                std::numeric_limits<double>::infinity()})
    {
        EXPECT_THROW((void)_view.ZoomIn(factor), InvalidArgument) << factor;
        EXPECT_THROW((void)_view.ZoomOut(factor), InvalidArgument) << factor;
    }
    EXPECT_DOUBLE_EQ(*_view.GetViewport().Resolution(), resolution);
}

TEST_F(MapViewTest, ZoomOutMultipliesWithoutTakingAReciprocal)
{
    ASSERT_TRUE(_view.Resize(101, 101));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 30.0, 30.0}}));
    ASSERT_TRUE(_view.FitToMap(0.0));
    const double resolution = *_view.GetViewport().Resolution();

    ASSERT_TRUE(_view.ZoomOut(3.0));

    EXPECT_EQ(*_view.GetViewport().Resolution(), resolution * 3.0);
}

TEST_F(MapViewTest, ZoomInStopsAtTheLimitAndReportsNoRedraw)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));

    int steps = 0;
    while (_view.ZoomIn(1.0e6))
    {
        ASSERT_LT(++steps, 100);
    }
    EXPECT_DOUBLE_EQ(*_view.GetViewport().Resolution(),
                     Viewport::MinResolution(*_view.GetViewport().Center()));
    EXPECT_FALSE(_view.ZoomIn());
    EXPECT_TRUE(_view.ZoomOut());
}

TEST_F(MapViewTest, NavigationWithoutAViewReportsNoChange)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    EXPECT_FALSE(_view.ZoomIn());
    EXPECT_FALSE(_view.ZoomOut());
    EXPECT_FALSE(_view.ZoomAt({10.0, 10.0}, 2.0));
    EXPECT_FALSE(_view.Pan(1.0, 1.0));
    EXPECT_FALSE(_view.GetViewport().HasView());
}

TEST_F(MapViewTest, ZoomAtKeepsTheMapCoordinateUnderTheCursor)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const Viewport& viewport = _view.GetViewport();
    const ScreenPoint cursor{37.5, 81.25};
    const MapPoint before = *viewport.ScreenToMap(cursor);
    const double resolution = *viewport.Resolution();

    ASSERT_TRUE(_view.ZoomAt(cursor, 2.0));
    EXPECT_NEAR(*viewport.Resolution(), resolution / 2.0, kTolerance);
    EXPECT_NEAR(viewport.ScreenToMap(cursor)->x, before.x, kTolerance);
    EXPECT_NEAR(viewport.ScreenToMap(cursor)->y, before.y, kTolerance);

    ASSERT_TRUE(_view.ZoomAt(cursor, 0.25));
    EXPECT_NEAR(*viewport.Resolution(), resolution * 2.0, kTolerance);
    EXPECT_NEAR(viewport.ScreenToMap(cursor)->x, before.x, kTolerance);
    EXPECT_NEAR(viewport.ScreenToMap(cursor)->y, before.y, kTolerance);
}

TEST_F(MapViewTest, PanMovesTheViewByTheMapDelta)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    const Viewport& viewport = _view.GetViewport();
    const Extent before = viewport.VisibleExtent();
    const ScreenPoint origin = *viewport.MapToScreen({0.0, 0.0});
    const double resolution = *viewport.Resolution();

    ASSERT_TRUE(_view.Pan(-3.0, 2.0));

    const Extent after = viewport.VisibleExtent();
    EXPECT_NEAR(after.xMin, before.xMin - 3.0, kTolerance);
    EXPECT_NEAR(after.yMax, before.yMax + 2.0, kTolerance);
    EXPECT_DOUBLE_EQ(*viewport.Resolution(), resolution);
    // Panning west moves geometry right; panning north moves it down.
    const ScreenPoint moved = *viewport.MapToScreen({0.0, 0.0});
    EXPECT_NEAR(moved.x - origin.x, 3.0 / resolution, 1e-6);
    EXPECT_NEAR(moved.y - origin.y, 2.0 / resolution, 1e-6);
    EXPECT_FALSE(_view.Pan(0.0, 0.0));
    EXPECT_THROW((void)_view.Pan(std::numeric_limits<double>::quiet_NaN(), 0.0), InvalidArgument);
}

TEST_F(MapViewTest, NavigationCancelsAPendingFit)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    _view.AddLayer(OpenRectangles({{100.0, 0.0, 110.0, 5.0}}));
    ASSERT_TRUE(_view.Resize(0, 0));
    EXPECT_FALSE(_view.FitToMap());

    ASSERT_TRUE(_view.Pan(1.0, 0.0));
    const MapPoint center = *_view.GetViewport().Center();
    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_DOUBLE_EQ(_view.GetViewport().Center()->x, center.x);
    EXPECT_FALSE(IsVisible(_view.GetViewport(), {0.0, 0.0, 110.0, 5.0}));
}

TEST_F(MapViewTest, ZoomInCancelsAPendingFit)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    _view.AddLayer(OpenRectangles({{100.0, 0.0, 110.0, 5.0}}));
    ASSERT_TRUE(_view.Resize(0, 0));
    EXPECT_FALSE(_view.FitToMap());

    ASSERT_TRUE(_view.ZoomIn());
    const Viewport before = _view.GetViewport();
    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_EQ(_view.GetViewport().Center()->x, before.Center()->x);
    EXPECT_EQ(_view.GetViewport().Center()->y, before.Center()->y);
    EXPECT_EQ(_view.GetViewport().Resolution(), before.Resolution());
}

TEST_F(MapViewTest, ZoomOutCancelsAPendingFit)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    _view.AddLayer(OpenRectangles({{100.0, 0.0, 110.0, 5.0}}));
    ASSERT_TRUE(_view.Resize(0, 0));
    EXPECT_FALSE(_view.FitToMap());

    ASSERT_TRUE(_view.ZoomOut());
    const Viewport before = _view.GetViewport();
    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_EQ(_view.GetViewport().Center()->x, before.Center()->x);
    EXPECT_EQ(_view.GetViewport().Center()->y, before.Center()->y);
    EXPECT_EQ(_view.GetViewport().Resolution(), before.Resolution());
}

TEST_F(MapViewTest, ZoomAtOnAZeroSizedViewportKeepsAPendingFit)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    _view.AddLayer(OpenRectangles({{100.0, 0.0, 110.0, 5.0}}));
    ASSERT_TRUE(_view.Resize(0, 0));
    EXPECT_FALSE(_view.FitToMap(0.0));
    const Viewport before = _view.GetViewport();

    EXPECT_FALSE(_view.ZoomAt({37.5, 81.25}, 2.0));
    EXPECT_EQ(_view.GetViewport().Center()->x, before.Center()->x);
    EXPECT_EQ(_view.GetViewport().Center()->y, before.Center()->y);
    EXPECT_EQ(_view.GetViewport().Resolution(), before.Resolution());
    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_NEAR(_view.GetViewport().Center()->x, 55.0, kTolerance);
    EXPECT_TRUE(IsVisible(_view.GetViewport(), {0.0, 0.0, 110.0, 5.0}));
}

TEST_F(MapViewTest, CenterZoomAtAResolutionLimitKeepsAPendingFit)
{
    ASSERT_TRUE(_view.Resize(200, 100));
    _view.AddLayer(OpenRectangles({{0.0, 0.0, 10.0, 5.0}}));
    _view.AddLayer(OpenRectangles({{100.0, 0.0, 110.0, 5.0}}));
    ASSERT_TRUE(_view.ZoomOut(1.0e300));
    ASSERT_TRUE(_view.Resize(0, 0));
    EXPECT_FALSE(_view.FitToMap(0.0));

    EXPECT_FALSE(_view.ZoomOut());
    EXPECT_EQ(*_view.GetViewport().Resolution(), Viewport::kMaxResolution);
    ASSERT_TRUE(_view.Resize(200, 100));

    EXPECT_NEAR(_view.GetViewport().Center()->x, 55.0, kTolerance);
    EXPECT_TRUE(IsVisible(_view.GetViewport(), {0.0, 0.0, 110.0, 5.0}));
    EXPECT_LT(*_view.GetViewport().Resolution(), Viewport::kMaxResolution);
}

TEST_F(MapViewTest, InvalidLayerIndexLeavesTheMapUnchanged)
{
    EXPECT_THROW((void)_view.AddLayer(OpenRectangles({{0.0, 0.0, 1.0, 1.0}}), 1), InvalidArgument);
    EXPECT_THROW((void)_view.AddLayer(nullptr), InvalidArgument);
    EXPECT_EQ(_view.GetMap().LayerCount(), 0);
    EXPECT_TRUE(_view.Scene().layers.empty());
}
