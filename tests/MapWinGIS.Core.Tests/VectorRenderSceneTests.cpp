// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorRenderSceneTests.cpp
 * @brief Tests backend-neutral scene creation from vector layers.
 *
 * Verifies that generated geometry and default style metadata become owned
 * scene data with feature boundaries, source extents, and coordinates preserved.
 */
#include <gtest/gtest.h>

#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <tuple>

#include <cpl_error.h>
#include <gdal_priv.h>
#include <ogrsf_frmts.h>

#include "TestData.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/rendering/VectorRenderScene.h"
#include "mapwingis/vector/VectorDataset.h"

using namespace mwg;
using namespace mwg::test;

namespace
{
    std::string ToUtf8(const std::filesystem::path& path)
    {
        const std::u8string utf8 = path.u8string();
        return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
    }

    std::filesystem::path MakeGeometryDataset(
        const std::filesystem::path& directory,
        const char* fileName,
        const OGRwkbGeometryType geometryType,
        const char* geometryWkt)
    {
        GdalEnvironment::Initialize();
        const std::filesystem::path path = directory / fileName;
        GDALDriver* driver = GetGDALDriverManager()->GetDriverByName("GPKG");
        if (driver == nullptr)
        {
            throw std::runtime_error("GPKG driver is not available");
        }

        GDALDatasetUniquePtr output(
            driver->Create(ToUtf8(path).c_str(), 0, 0, 0, GDT_Unknown, nullptr));
        if (output == nullptr)
        {
            throw std::runtime_error("Cannot create geometry dataset");
        }

        OGRLayer* layer = output->CreateLayer("geometry", nullptr, geometryType, nullptr);
        if (layer == nullptr)
        {
            throw std::runtime_error("Cannot create geometry layer");
        }

        const char* text = geometryWkt;
        OGRGeometry* geometry = nullptr;
        if (OGRGeometryFactory::createFromWkt(&text, nullptr, &geometry) != OGRERR_NONE ||
            geometry == nullptr)
        {
            throw std::runtime_error("Cannot parse geometry");
        }

        OGRFeatureUniquePtr feature(OGRFeature::CreateFeature(layer->GetLayerDefn()));
        const OGRErr geometryResult = feature->SetGeometry(geometry);
        OGRGeometryFactory::destroyGeometry(geometry);
        if (geometryResult != OGRERR_NONE || layer->CreateFeature(feature.get()) != OGRERR_NONE)
        {
            throw std::runtime_error("Cannot write geometry feature");
        }

        output.reset();
        return path;
    }

    std::filesystem::path MakeTwoLayerDataset(
        const std::filesystem::path& directory,
        const char* fileName,
        const OGRwkbGeometryType firstType,
        const char* firstWkt,
        const OGRwkbGeometryType secondType,
        const char* secondWkt)
    {
        GdalEnvironment::Initialize();
        const std::filesystem::path path = directory / fileName;
        GDALDriver* driver = GetGDALDriverManager()->GetDriverByName("GPKG");
        if (driver == nullptr)
        {
            throw std::runtime_error("GPKG driver is not available");
        }

        GDALDatasetUniquePtr output(
            driver->Create(ToUtf8(path).c_str(), 0, 0, 0, GDT_Unknown, nullptr));
        if (output == nullptr)
        {
            throw std::runtime_error("Cannot create multi-layer dataset");
        }

        const std::tuple<const char*, OGRwkbGeometryType, const char*> layers[] = {
            {"first", firstType, firstWkt},
            {"second", secondType, secondWkt}};
        for (const auto& [name, type, geometryWkt] : layers)
        {
            OGRLayer* layer = output->CreateLayer(name, nullptr, type, nullptr);
            if (layer == nullptr)
            {
                throw std::runtime_error("Cannot create multi-layer feature layer");
            }

            const char* text = geometryWkt;
            OGRGeometry* geometry = nullptr;
            if (OGRGeometryFactory::createFromWkt(
                    &text,
                    nullptr,
                    &geometry) != OGRERR_NONE ||
                geometry == nullptr)
            {
                throw std::runtime_error("Cannot parse multi-layer geometry");
            }

            OGRFeatureUniquePtr feature(
                OGRFeature::CreateFeature(layer->GetLayerDefn()));
            const OGRErr geometryResult = feature->SetGeometry(geometry);
            OGRGeometryFactory::destroyGeometry(geometry);
            if (geometryResult != OGRERR_NONE ||
                layer->CreateFeature(feature.get()) != OGRERR_NONE)
            {
                throw std::runtime_error("Cannot write multi-layer feature");
            }
        }

        output.reset();
        return path;
    }

    std::filesystem::path MakeMultiFeatureLineDataset(
        const std::filesystem::path& directory)
    {
        GdalEnvironment::Initialize();
        const std::filesystem::path path =
            directory / "multi-feature-lines.gpkg";
        GDALDriver* driver =
            GetGDALDriverManager()->GetDriverByName("GPKG");
        if (driver == nullptr)
        {
            throw std::runtime_error("GPKG driver is not available");
        }

        GDALDatasetUniquePtr output(
            driver->Create(ToUtf8(path).c_str(), 0, 0, 0, GDT_Unknown, nullptr));
        if (output == nullptr)
        {
            throw std::runtime_error("Cannot create line dataset");
        }
        OGRLayer* layer =
            output->CreateLayer("lines", nullptr, wkbLineString, nullptr);
        if (layer == nullptr)
        {
            throw std::runtime_error("Cannot create line layer");
        }

        OGRLineString lines[] = {
            OGRLineString(),
            OGRLineString()};
        lines[0].addPoint(0.0, 0.0);
        lines[0].addPoint(1.0, 1.0);
        lines[1].addPoint(10.0, 10.0);
        lines[1].addPoint(12.0, 10.0);
        for (const OGRLineString& line : lines)
        {
            OGRFeatureUniquePtr feature(
                OGRFeature::CreateFeature(layer->GetLayerDefn()));
            if (feature->SetGeometry(&line) != OGRERR_NONE ||
                layer->CreateFeature(feature.get()) != OGRERR_NONE)
            {
                throw std::runtime_error("Cannot write line feature");
            }
        }
        return path;
    }

    void ExpectSameScene(
        const rendering::VectorRenderScene& actual,
        const rendering::VectorRenderScene& expected)
    {
        EXPECT_DOUBLE_EQ(actual.extent.xMin, expected.extent.xMin);
        EXPECT_DOUBLE_EQ(actual.extent.yMin, expected.extent.yMin);
        EXPECT_DOUBLE_EQ(actual.extent.xMax, expected.extent.xMax);
        EXPECT_DOUBLE_EQ(actual.extent.yMax, expected.extent.yMax);
        EXPECT_EQ(actual.sourceFeatureCount, expected.sourceFeatureCount);
        ASSERT_EQ(actual.polygons.size(), expected.polygons.size());
        for (std::size_t polygon = 0; polygon < actual.polygons.size(); ++polygon)
        {
            ASSERT_EQ(
                actual.polygons[polygon].size(),
                expected.polygons[polygon].size());
            for (std::size_t ring = 0; ring < actual.polygons[polygon].size(); ++ring)
            {
                ASSERT_EQ(
                    actual.polygons[polygon][ring].size(),
                    expected.polygons[polygon][ring].size());
                for (std::size_t point = 0;
                     point < actual.polygons[polygon][ring].size();
                     ++point)
                {
                    EXPECT_DOUBLE_EQ(
                        actual.polygons[polygon][ring][point].x,
                        expected.polygons[polygon][ring][point].x);
                    EXPECT_DOUBLE_EQ(
                        actual.polygons[polygon][ring][point].y,
                        expected.polygons[polygon][ring][point].y);
                }
            }
        }
    }

    class MidStreamFailureLayer final : public OGRLayer
    {
    public:
        MidStreamFailureLayer()
            : _definition(OGRFeatureDefn::CreateFeatureDefn("features"))
        {
            _definition->Reference();
            _definition->SetGeomType(wkbPolygon);
        }

        ~MidStreamFailureLayer() override
        {
            _definition->Release();
        }

        void ResetReading() override
        {
            _firstFeatureReturned = false;
        }

        OGRFeature* GetNextFeature() override
        {
            if (!_firstFeatureReturned)
            {
                _firstFeatureReturned = true;
                OGRFeatureUniquePtr feature(
                    OGRFeature::CreateFeature(_definition));
                auto* polygon = new OGRPolygon();
                auto* ring = new OGRLinearRing();
                ring->addPoint(0.0, 0.0);
                ring->addPoint(1.0, 0.0);
                ring->addPoint(1.0, 1.0);
                ring->addPoint(0.0, 1.0);
                ring->addPoint(0.0, 0.0);
                polygon->addRingDirectly(ring);
                if (feature->SetGeometryDirectly(polygon) != OGRERR_NONE)
                {
                    OGRGeometryFactory::destroyGeometry(polygon);
                    return nullptr;
                }
                return feature.release();
            }

            CPLError(
                CE_Failure,
                CPLE_AppDefined,
                "%s",
                "Simulated mid-stream feature read failure");
            return nullptr;
        }

        const OGRFeatureDefn* GetLayerDefn() const override
        {
            return _definition;
        }

        int TestCapability(const char*) const override
        {
            return FALSE;
        }

    protected:
        OGRErr IGetExtent(
            int,
            OGREnvelope* extent,
            bool) override
        {
            extent->MinX = 0.0;
            extent->MinY = 0.0;
            extent->MaxX = 1.0;
            extent->MaxY = 1.0;
            return OGRERR_NONE;
        }

    private:
        OGRFeatureDefn* _definition;
        bool _firstFeatureReturned = false;
    };

    class MidStreamFailureDataset final : public GDALDataset
    {
    public:
        int GetLayerCount() const override
        {
            return 1;
        }

        const OGRLayer* GetLayer(int index) const override
        {
            return index == 0 ? &_layer : nullptr;
        }

    private:
        MidStreamFailureLayer _layer;
    };

    class EmptyVectorDataset final : public GDALDataset
    {
    public:
        int GetLayerCount() const override
        {
            return 0;
        }

        const OGRLayer* GetLayer(int) const override
        {
            return nullptr;
        }
    };

    class NonFiniteGeometryLayer final : public OGRLayer
    {
    public:
        NonFiniteGeometryLayer(
            const bool lineGeometry,
            const bool fastExtent)
            : _lineGeometry(lineGeometry),
              _fastExtent(fastExtent),
              _definition(OGRFeatureDefn::CreateFeatureDefn("non-finite"))
        {
            _definition->Reference();
            _definition->SetGeomType(
                lineGeometry ? wkbLineString : wkbPoint);
        }

        ~NonFiniteGeometryLayer() override
        {
            _definition->Release();
        }

        void ResetReading() override
        {
            _nextFeature = 0;
        }

        OGRFeature* GetNextFeature() override
        {
            if (_nextFeature >= 2)
            {
                return nullptr;
            }

            OGRFeatureUniquePtr feature(
                OGRFeature::CreateFeature(_definition));
            std::unique_ptr<OGRGeometry> geometry;
            if (_lineGeometry)
            {
                auto line = std::make_unique<OGRLineString>();
                line->addPoint(1.0, 2.0);
                line->addPoint(
                    _nextFeature == 0 ? 4.0 : 10.0,
                    _nextFeature == 0
                        ? 5.0
                        : std::numeric_limits<double>::infinity());
                geometry = std::move(line);
            }
            else
            {
                geometry = std::make_unique<OGRPoint>(
                    _nextFeature == 0 ? 1.0 : 3.0,
                    _nextFeature == 0
                        ? 2.0
                        : std::numeric_limits<double>::infinity());
            }
            ++_nextFeature;
            feature->SetGeometryDirectly(geometry.release());
            return feature.release();
        }

        const OGRFeatureDefn* GetLayerDefn() const override
        {
            return _definition;
        }

        int TestCapability(const char* capability) const override
        {
            return capability != nullptr &&
                    std::string_view(capability) == OLCFastGetExtent &&
                    _fastExtent
                ? TRUE
                : FALSE;
        }

    protected:
        OGRErr IGetExtent(
            int,
            OGREnvelope* extent,
            bool) override
        {
            extent->MinX = 1.0;
            extent->MinY = 2.0;
            extent->MaxX = 10.0;
            extent->MaxY =
                std::numeric_limits<double>::infinity();
            return OGRERR_NONE;
        }

    private:
        bool _lineGeometry;
        bool _fastExtent;
        OGRFeatureDefn* _definition;
        int _nextFeature = 0;
    };

    class NonFiniteGeometryDataset final : public GDALDataset
    {
    public:
        NonFiniteGeometryDataset(
            const bool lineGeometry,
            const bool fastExtent)
            : _layer(lineGeometry, fastExtent)
        {
        }

        int GetLayerCount() const override
        {
            return 1;
        }

        const OGRLayer* GetLayer(const int index) const override
        {
            return index == 0 ? &_layer : nullptr;
        }

    private:
        NonFiniteGeometryLayer _layer;
    };

    class VectorRenderSceneTest : public testing::TestWithParam<const char*>
    {
    protected:
        void SetUp() override
        {
            _dataset = VectorDataset::Open(MakeProvincesDataset(_directory.Path(), GetParam()));
            ASSERT_GT(_dataset->LayerCount(), 0);
            _layer = &_dataset->Layer(0);
        }

        TempDirectory _directory;
        std::unique_ptr<VectorDataset> _dataset;
        VectorLayer* _layer = nullptr;
    };
}

INSTANTIATE_TEST_SUITE_P(Formats, VectorRenderSceneTest,
                         testing::Values("scene.shp", "scene.gpkg"),
                         [](const testing::TestParamInfo<const char*>& info)
                         {
                             return std::string(info.param).find("gpkg") != std::string::npos
                                        ? "GeoPackage"
                                        : "Shapefile";
                         });

TEST_P(VectorRenderSceneTest, CopiesPolygonCoordinatesAndExtent)
{
    const rendering::VectorRenderScene scene = rendering::CreateVectorRenderScene(*_layer);

    ASSERT_EQ(scene.polygons.size(), static_cast<std::size_t>(Provinces::kFeatureCount));
    EXPECT_TRUE(scene.fillMeshes.empty());
    EXPECT_EQ(scene.sourceFeatureCount, _layer->FeatureCount());
    ASSERT_EQ(scene.polygons.front().size(), 1u);
    ASSERT_EQ(scene.polygons.front().front().size(), 5u);
    EXPECT_DOUBLE_EQ(scene.extent.xMin, Provinces::kMinX);
    EXPECT_DOUBLE_EQ(scene.extent.yMin, Provinces::kMinY);
    EXPECT_DOUBLE_EQ(scene.extent.xMax, Provinces::kMaxX);
    EXPECT_DOUBLE_EQ(scene.extent.yMax, Provinces::kMaxY);
    EXPECT_DOUBLE_EQ(scene.polygons.front().front().front().x, Provinces::kMinX);
    EXPECT_DOUBLE_EQ(scene.polygons.front().front().front().y, Provinces::kMinY);
    EXPECT_DOUBLE_EQ(scene.polygons.front().front().back().x, Provinces::kMinX);
    EXPECT_DOUBLE_EQ(scene.polygons.front().front().back().y, Provinces::kMinY);
}

TEST(VectorRenderScene, SpatialFilterReadsOnlyIntersectingFeatures)
{
    TempDirectory directory;
    const std::vector<Extent> rectangles{
        {0.0, 0.0, 1.0, 1.0},
        {10.0, 10.0, 11.0, 11.0},
        {20.0, 20.0, 21.0, 21.0}};
    const auto dataset = VectorDataset::Open(MakeRectanglesDataset(
        directory.Path(), "spatial-filter.gpkg", rectangles));
    EXPECT_EQ(dataset->Layer(0).FeatureCount(), 3);
    const Extent fullExtent = dataset->Layer(0).GetExtent();
    EXPECT_DOUBLE_EQ(fullExtent.xMin, 0.0);
    EXPECT_DOUBLE_EQ(fullExtent.yMin, 0.0);
    EXPECT_DOUBLE_EQ(fullExtent.xMax, 21.0);
    EXPECT_DOUBLE_EQ(fullExtent.yMax, 21.0);

    const rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(
            dataset->Layer(0),
            rendering::VectorRenderSceneOptions{
                .spatialFilter = Extent{10.0, 10.0, 10.0, 10.0}});

    ASSERT_EQ(scene.polygons.size(), 1U);
    EXPECT_EQ(scene.sourceFeatureCount, 1);
    EXPECT_DOUBLE_EQ(scene.extent.xMin, 10.0);
    EXPECT_DOUBLE_EQ(scene.extent.yMin, 10.0);
    EXPECT_DOUBLE_EQ(scene.extent.xMax, 11.0);
    EXPECT_DOUBLE_EQ(scene.extent.yMax, 11.0);
    EXPECT_EQ(dataset->Layer(0).FeatureCount(), 3);
    const Extent cachedExtent = dataset->Layer(0).GetExtent();
    EXPECT_DOUBLE_EQ(cachedExtent.xMin, fullExtent.xMin);
    EXPECT_DOUBLE_EQ(cachedExtent.yMin, fullExtent.yMin);
    EXPECT_DOUBLE_EQ(cachedExtent.xMax, fullExtent.xMax);
    EXPECT_DOUBLE_EQ(cachedExtent.yMax, fullExtent.yMax);
}

TEST(VectorRenderScene, RejectsInvalidSpatialFilter)
{
    TempDirectory directory;
    const std::vector<Extent> rectangles{{0.0, 0.0, 1.0, 1.0}};
    const auto dataset = VectorDataset::Open(MakeRectanglesDataset(
        directory.Path(), "invalid-filter.gpkg", rectangles));

    EXPECT_THROW(
        (void)rendering::CreateVectorRenderScene(
            dataset->Layer(0),
            rendering::VectorRenderSceneOptions{.spatialFilter = Extent{}}),
        InvalidArgument);
}

TEST(VectorRenderScene, RestoresTheSourceSpatialFilter)
{
    VectorReadTestDriver driver;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    ASSERT_NE(driver.openedLayer, nullptr);

    OGRPolygon previous;
    OGRLinearRing ring;
    ring.addPoint(100.0, 100.0);
    ring.addPoint(101.0, 100.0);
    ring.addPoint(101.0, 101.0);
    ring.addPoint(100.0, 101.0);
    ring.closeRings();
    ASSERT_EQ(previous.addRing(&ring), OGRERR_NONE);
    ASSERT_EQ(driver.openedLayer->SetSpatialFilter(&previous), OGRERR_NONE);

    const rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(
            dataset->Layer(0),
            rendering::VectorRenderSceneOptions{
                .spatialFilter = Extent{0.0, 0.0, 1.0, 1.0}});
    EXPECT_EQ(scene.polygons.size(), 1U);

    const OGRGeometry* restored = driver.openedLayer->GetSpatialFilter();
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->Equals(&previous));
    EXPECT_EQ(driver.nextFeature, 0);

    const rendering::VectorRenderScene unfiltered =
        rendering::CreateVectorRenderScene(dataset->Layer(0));
    EXPECT_EQ(unfiltered.polygons.size(), 1U);
    EXPECT_EQ(unfiltered.sourceFeatureCount, 3);
    EXPECT_EQ(driver.nextFeature, 0);
}

TEST(VectorRenderScene, RestoresFilterCursorAndCachedMetadataAfterReadFailure)
{
    VectorReadTestDriver driver;
    driver.fastExtent = true;
    driver.failOnSecondRead = true;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    ASSERT_NE(driver.openedLayer, nullptr);
    EXPECT_EQ(dataset->Layer(0).FeatureCount(), 3);
    const Extent fullExtent = dataset->Layer(0).GetExtent();

    OGRPolygon previous;
    OGRLinearRing ring;
    ring.addPoint(0.0, 0.0);
    ring.addPoint(1.0, 0.0);
    ring.addPoint(1.0, 1.0);
    ring.addPoint(0.0, 1.0);
    ring.closeRings();
    ASSERT_EQ(previous.addRing(&ring), OGRERR_NONE);
    ASSERT_EQ(driver.openedLayer->SetSpatialFilter(&previous), OGRERR_NONE);
    const GdalEnvironment::QuietScope quiet;

    EXPECT_THROW(
        (void)rendering::CreateVectorRenderScene(
            dataset->Layer(0),
            rendering::VectorRenderSceneOptions{
                .spatialFilter = Extent{0.0, 0.0, 1.0, 1.0}}),
        CoreError);

    const OGRGeometry* restored = driver.openedLayer->GetSpatialFilter();
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->Equals(&previous));
    EXPECT_EQ(driver.nextFeature, 0);
    EXPECT_EQ(dataset->Layer(0).FeatureCount(), 3);
    const Extent cachedExtent = dataset->Layer(0).GetExtent();
    EXPECT_EQ(cachedExtent.xMin, fullExtent.xMin);
    EXPECT_EQ(cachedExtent.yMin, fullExtent.yMin);
    EXPECT_EQ(cachedExtent.xMax, fullExtent.xMax);
    EXPECT_EQ(cachedExtent.yMax, fullExtent.yMax);

    driver.failOnSecondRead = false;
    EXPECT_EQ(rendering::CreateVectorRenderScene(dataset->Layer(0)).sourceFeatureCount,
              3);
    EXPECT_EQ(driver.nextFeature, 0);
}

TEST(VectorRenderScene, AcceptsPolygonZAndPolygonM)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const std::tuple<OGRwkbGeometryType, ShapeType, const char*, const char*> cases[] = {
        {wkbPolygon25D, ShapeType::PolygonZ, "polygon-z.gpkg",
         "POLYGON Z ((0 0 1, 1 0 1, 1 1 1, 0 1 1, 0 0 1))"},
        {wkbPolygonM, ShapeType::PolygonM, "polygon-m.gpkg",
         "POLYGON M ((0 0 2, 1 0 3, 1 1 4, 0 1 5, 0 0 2))"}};

    for (const auto& [geometryType, shapeType, fileName, geometryWkt] : cases)
    {
        const auto path = MakeGeometryDataset(
            directory.Path(), fileName, geometryType, geometryWkt);
        const auto dataset = VectorDataset::Open(path);
        const VectorLayer& layer = dataset->Layer(0);
        ASSERT_EQ(layer.Type(), shapeType);

        const rendering::VectorRenderScene scene = rendering::CreateVectorRenderScene(layer);
        ASSERT_EQ(scene.polygons.size(), 1u);
        ASSERT_EQ(scene.polygons.front().size(), 1u);
        EXPECT_EQ(scene.polygons.front().front().size(), 5u);
    }
}

TEST(VectorRenderScene, CountsAllFeaturesDuringTheGeometryTraversal)
{
    VectorReadTestDriver driver;
    driver.unknownCount = true;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);

    const auto scene = rendering::CreateVectorRenderScene(*dataset);

    EXPECT_EQ(scene.sourceFeatureCount, 3);
    EXPECT_EQ(scene.polygons.size(), 1U);
    EXPECT_EQ(driver.readCalls, 4);
    EXPECT_EQ(driver.countCalls, 0);
    EXPECT_EQ(dataset->Layer(0).FeatureCount(), 3);
    EXPECT_EQ(driver.readCalls, 4);
    EXPECT_EQ(driver.countCalls, 0);
}

TEST(VectorRenderScene, ConvertsPointAndMultiPointCoordinates)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const std::tuple<OGRwkbGeometryType, const char*, const char*, std::size_t> cases[] = {
        {wkbPoint, "point-scene.gpkg", "POINT (1 2)", 1},
        {wkbMultiPoint, "multipoint-scene.gpkg",
         "MULTIPOINT ((1 2), (3 4), (5 6))", 3}};

    for (const auto& [geometryType, fileName, wkt, expectedCount] : cases)
    {
        SCOPED_TRACE(fileName);
        const auto dataset = VectorDataset::Open(MakeGeometryDataset(
            directory.Path(), fileName, geometryType, wkt));
        const auto scene =
            rendering::CreateVectorRenderScene(dataset->Layer(0));

        ASSERT_EQ(scene.points.size(), expectedCount);
        EXPECT_TRUE(scene.polylines.empty());
        EXPECT_TRUE(scene.polygons.empty());
        ASSERT_EQ(scene.features.size(), 1u);
        EXPECT_EQ(scene.features.front().points.offset, 0u);
        EXPECT_EQ(scene.features.front().points.count, expectedCount);
        EXPECT_EQ(scene.features.front().polylines.count, 0u);
        EXPECT_EQ(scene.features.front().polygons.count, 0u);
        EXPECT_EQ(scene.features.front().styleIndex, 0u);
        ASSERT_EQ(scene.styles.size(), 1u);
        EXPECT_EQ(scene.styles[0], LayerDrawingOptions{});
    }
}

TEST(VectorRenderScene, ConvertsPointAndLineZAndMCoordinates)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const std::tuple<OGRwkbGeometryType, const char*, const char*, bool> cases[] = {
        {wkbPoint25D, "point-z-scene.gpkg", "POINT Z (1 2 9)", true},
        {wkbPointM, "point-m-scene.gpkg", "POINT M (3 4 8)", true},
        {wkbLineString25D, "line-z-scene.gpkg",
         "LINESTRING Z (0 0 9, 1 1 8)", false},
        {wkbLineStringM, "line-m-scene.gpkg",
         "LINESTRING M (2 2 7, 3 3 6)", false}};

    for (const auto& [geometryType, fileName, wkt, isPoint] : cases)
    {
        SCOPED_TRACE(fileName);
        const auto dataset = VectorDataset::Open(MakeGeometryDataset(
            directory.Path(), fileName, geometryType, wkt));
        const auto scene =
            rendering::CreateVectorRenderScene(dataset->Layer(0));

        if (isPoint)
        {
            ASSERT_EQ(scene.points.size(), 1u);
            EXPECT_TRUE(scene.polylines.empty());
        }
        else
        {
            EXPECT_TRUE(scene.points.empty());
            ASSERT_EQ(scene.polylines.size(), 1u);
        }
    }
}

TEST(VectorRenderScene, ConvertsLineStringAndMultiLineStringParts)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const std::tuple<OGRwkbGeometryType, const char*, const char*, std::size_t> cases[] = {
        {wkbLineString, "line-scene.gpkg",
         "LINESTRING (0 0, 2 3, 4 0)", 1},
        {wkbMultiLineString, "multiline-scene.gpkg",
         "MULTILINESTRING ((0 0, 2 3), (10 10, 12 10, 12 12))", 2}};

    for (const auto& [geometryType, fileName, wkt, expectedParts] : cases)
    {
        SCOPED_TRACE(fileName);
        const auto dataset = VectorDataset::Open(MakeGeometryDataset(
            directory.Path(), fileName, geometryType, wkt));
        const auto scene =
            rendering::CreateVectorRenderScene(dataset->Layer(0));

        EXPECT_TRUE(scene.points.empty());
        ASSERT_EQ(scene.polylines.size(), expectedParts);
        EXPECT_TRUE(scene.polygons.empty());
        ASSERT_EQ(scene.features.size(), 1u);
        EXPECT_EQ(scene.features.front().polylines.offset, 0u);
        EXPECT_EQ(scene.features.front().polylines.count, expectedParts);
        EXPECT_EQ(scene.features.front().styleIndex, 0u);
        ASSERT_EQ(scene.styles.size(), 1u);
        EXPECT_EQ(scene.styles[0], LayerDrawingOptions{});
        EXPECT_EQ(scene.polylines.front().front().x, 0.0);
    }
}

TEST(VectorRenderScene, PreservesSourceFeatureBoundaries)
{
    TempDirectory directory;
    const auto dataset =
        VectorDataset::Open(MakeMultiFeatureLineDataset(directory.Path()));

    const auto scene =
        rendering::CreateVectorRenderScene(dataset->Layer(0));

    ASSERT_EQ(scene.features.size(), 2u);
    EXPECT_EQ(scene.features[0].polylines.offset, 0u);
    EXPECT_EQ(scene.features[0].polylines.count, 1u);
    EXPECT_EQ(scene.features[0].styleIndex, 0u);
    EXPECT_EQ(scene.features[1].polylines.offset, 1u);
    EXPECT_EQ(scene.features[1].polylines.count, 1u);
    EXPECT_EQ(scene.features[1].styleIndex, 0u);
    ASSERT_EQ(scene.styles.size(), 1u);
    EXPECT_EQ(scene.styles[0], LayerDrawingOptions{});
    ASSERT_EQ(scene.polylines.size(), 2u);
    EXPECT_EQ(scene.polylines[0].front().x, 0.0);
    EXPECT_EQ(scene.polylines[1].front().x, 10.0);
}

TEST(VectorRenderScene, LinearizesCurvedLineGeometry)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const auto path = MakeGeometryDataset(
        directory.Path(),
        "curved-line.gpkg",
        wkbCircularString,
        "CIRCULARSTRING (0 0, 1 1, 2 0)");
    const auto dataset = VectorDataset::Open(path);

    const auto scene =
        rendering::CreateVectorRenderScene(dataset->Layer(0));

    ASSERT_EQ(scene.polylines.size(), 1u);
    EXPECT_GT(scene.polylines.front().size(), 3u);
    EXPECT_EQ(scene.skippedGeometryCount, 0);
}

TEST(VectorRenderScene, ComputesSlowExtentWithoutReadingAttributesOrRequestingAnExtent)
{
    VectorReadTestDriver driver;
    driver.failExtent = true;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);

    const auto scene = rendering::CreateVectorRenderScene(*dataset);

    EXPECT_DOUBLE_EQ(scene.extent.xMin, 0.0);
    EXPECT_DOUBLE_EQ(scene.extent.yMin, 0.0);
    EXPECT_DOUBLE_EQ(scene.extent.xMax, 1.0);
    EXPECT_DOUBLE_EQ(scene.extent.yMax, 1.0);
    EXPECT_EQ(driver.extentCalls, 0);
    EXPECT_EQ(driver.readCalls, 4);
    EXPECT_EQ(driver.attributeReadCalls, 0);
    EXPECT_FALSE(driver.ignoredFields);
    EXPECT_FALSE(driver.ignoredGeometry);
    EXPECT_DOUBLE_EQ(dataset->Layer(0).GetExtent().xMax, 1.0);
    EXPECT_EQ(driver.extentCalls, 0);
    EXPECT_EQ(driver.readCalls, 4);
    EXPECT_EQ(dataset->Layer(0).CellString(0, 0), driver.storedName);
}

TEST(VectorRenderScene, UsesFastExtentWithoutAnExtraGeometryTraversal)
{
    VectorReadTestDriver driver;
    driver.fastExtent = true;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);

    const auto scene = rendering::CreateVectorRenderScene(*dataset);

    EXPECT_DOUBLE_EQ(scene.extent.xMax, 1.0);
    EXPECT_EQ(driver.extentCalls, 1);
    EXPECT_EQ(driver.readCalls, 4);
    EXPECT_EQ(driver.attributeReadCalls, 0);
}

TEST(VectorRenderScene, PropagatesAllocationFailureFromExtentCapabilityProbe)
{
    VectorReadTestDriver driver;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    driver.failExtentCapabilityAllocation = true;

    EXPECT_THROW((void)rendering::CreateVectorRenderScene(*dataset), std::bad_alloc);
}

TEST(VectorRenderScene, RestoresAttributeReadsAndCursorAfterAGeometryReadFailure)
{
    VectorReadTestDriver driver;
    driver.failOnSecondRead = true;
    const auto dataset = VectorDataset::Open(VectorReadTestDriver::kPath);
    const GdalEnvironment::QuietScope quiet;

    EXPECT_THROW((void)rendering::CreateVectorRenderScene(*dataset), CoreError);
    EXPECT_FALSE(driver.ignoredFields);
    EXPECT_FALSE(driver.ignoredGeometry);
    EXPECT_EQ(driver.nextFeature, 0);
    EXPECT_EQ(driver.attributeReadCalls, 0);

    driver.failOnSecondRead = false;
    EXPECT_EQ(dataset->Layer(0).CellString(0, 0), driver.storedName);
    EXPECT_EQ(rendering::CreateVectorRenderScene(*dataset).sourceFeatureCount, 3);
}

TEST(PolygonBuffer, AppendsMultipartRingsToContiguousOwnedStorage)
{
    rendering::PolygonBuffer buffer;
    const std::vector<rendering::Point> points = {
        {0, 0}, {4, 0}, {4, 4}, {0, 0},
        {1, 1}, {2, 1}, {1, 2}, {1, 1}};
    const std::vector<std::size_t> ends = {4, 8};
    buffer.AppendPolygon(points, ends);
    buffer.AppendPolygon({{{10, 10}, {12, 10}, {10, 12}, {10, 10}}});

    ASSERT_EQ(buffer.size(), 2U);
    ASSERT_EQ(buffer[0].size(), 2U);
    ASSERT_EQ(buffer[1].size(), 1U);
    EXPECT_EQ(buffer.Coordinates().size(), 12U);
    EXPECT_EQ(buffer.Rings().size(), 3U);
    EXPECT_EQ(buffer[0][0].data(), buffer.Coordinates().data());
    EXPECT_EQ(buffer[0][1].data(), buffer.Coordinates().data() + 4);
    EXPECT_EQ(buffer[1][0].data(), buffer.Coordinates().data() + 8);

    auto copy = buffer;
    buffer.Coordinates().front().x = 99;
    EXPECT_DOUBLE_EQ(copy[0][0].front().x, 0.0);
    buffer = {};
    EXPECT_DOUBLE_EQ(copy[1][0].front().x, 10.0);
    rendering::PolygonBuffer moved = std::move(copy);
    EXPECT_DOUBLE_EQ(moved[0][1].front().x, 1.0);
    EXPECT_DOUBLE_EQ(moved[1][0].back().y, 10.0);
}

TEST(PolygonBuffer, RejectsInvalidRingPartitionsWithoutChangingExistingGeometry)
{
    rendering::PolygonBuffer buffer = {{{{0, 0}, {1, 0}, {0, 1}}}};
    const std::vector<rendering::Point> points = {{2, 2}, {3, 2}, {2, 3}};
    const std::vector<std::vector<std::size_t>> invalidEnds = {{}, {2}, {4}, {2, 1, 3}};
    for (const auto& ends : invalidEnds)
    {
        EXPECT_THROW(buffer.AppendPolygon(points, ends), InvalidArgument);
        ASSERT_EQ(buffer.size(), 1U);
        ASSERT_EQ(buffer.front().front().size(), 3U);
        EXPECT_DOUBLE_EQ(buffer.front().front().front().x, 0.0);
    }

    buffer.AppendPolygon(rendering::Polygon{});
    buffer.AppendPolygon({rendering::Ring{}, {{4, 4}, {5, 4}, {4, 5}}});
    ASSERT_EQ(buffer.size(), 3U);
    EXPECT_TRUE(buffer[1].empty());
    EXPECT_THROW((void)buffer[1].front(), InvalidArgument);
    EXPECT_THROW((void)buffer[3], InvalidArgument);
    ASSERT_EQ(buffer[2].size(), 2U);
    EXPECT_TRUE(buffer[2][0].empty());
    EXPECT_DOUBLE_EQ(buffer[2][1].front().x, 4.0);
    EXPECT_THROW((void)buffer[2][2], InvalidArgument);
    EXPECT_THROW((void)rendering::PolygonBuffer{}.front(), InvalidArgument);
}

TEST(PolylineBuffer, StoresPartsInContiguousOwnedStorage)
{
    rendering::PolylineBuffer buffer;
    const std::vector<rendering::Point> points = {
        {0, 0}, {1, 1}, {10, 10}, {12, 10}, {12, 12}};
    const std::vector<std::size_t> ends = {2, 5};
    buffer.AppendParts(points, ends);

    ASSERT_EQ(buffer.size(), 2u);
    ASSERT_EQ(buffer[0].size(), 2u);
    ASSERT_EQ(buffer[1].size(), 3u);
    EXPECT_EQ(buffer.Coordinates().size(), 5u);
    EXPECT_EQ(buffer[0].data(), buffer.Coordinates().data());
    EXPECT_EQ(buffer[1].data(), buffer.Coordinates().data() + 2);
    EXPECT_DOUBLE_EQ(buffer[1].front().x, 10.0);
    EXPECT_THROW((void)buffer[2], InvalidArgument);

    auto copy = buffer;
    buffer.Coordinates().front().x = 99.0;
    EXPECT_DOUBLE_EQ(copy[0].front().x, 0.0);
    rendering::PolylineBuffer assigned;
    assigned = copy;
    copy = {};
    ASSERT_EQ(assigned.size(), 2u);
    EXPECT_DOUBLE_EQ(assigned[1].front().x, 10.0);
}

TEST(PolylineBuffer, RejectsInvalidPartPartitionsWithoutChangingGeometry)
{
    rendering::PolylineBuffer buffer;
    const std::vector<rendering::Point> first = {{0, 0}, {1, 1}};
    const std::size_t end = 2;
    buffer.AppendParts(first, std::span{&end, 1});
    const std::vector<rendering::Point> points = {{2, 2}, {3, 3}};
    const std::vector<std::vector<std::size_t>> invalidEnds = {
        {}, {1}, {3}, {2, 1}};
    for (const auto& ends : invalidEnds)
    {
        EXPECT_THROW(buffer.AppendParts(points, ends), InvalidArgument);
        ASSERT_EQ(buffer.size(), 1u);
        EXPECT_DOUBLE_EQ(buffer.front().front().x, 0.0);
    }
}

TEST(VectorRenderScene, RejectsALineWithNoUsableParts)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const GdalEnvironment::QuietScope quiet;
    const auto path = MakeGeometryDataset(
        directory.Path(),
        "degenerate-line.gpkg",
        wkbLineString,
        "LINESTRING (0 0)");
    const auto dataset = VectorDataset::Open(path);

    EXPECT_THROW(
        (void)rendering::CreateVectorRenderScene(dataset->Layer(0)),
        CoreError);
}

TEST(VectorRenderScene, RebuildsInvalidExtentFromRetainedFiniteGeometry)
{
    GdalEnvironment::Initialize();
    const auto deregister = [](GDALDriver* driver)
    {
        GetGDALDriverManager()->DeregisterDriver(driver);
        delete driver;
    };
    const std::unique_ptr<GDALDriver, decltype(deregister)> driver{
        std::make_unique<GDALDriver>().release(), deregister};
    driver->SetDescription("MWGNonFiniteGeometry");
    driver->SetMetadataItem(GDAL_DCAP_VECTOR, "YES");
    driver->SetMetadataItem(GDAL_DCAP_OPEN, "YES");
    driver->pfnIdentify = [](GDALOpenInfo* info)
    {
        return std::string_view(info->pszFilename).starts_with(
                   "MWG_NONFINITE:")
            ? TRUE
            : FALSE;
    };
    driver->pfnOpen = [](GDALOpenInfo* info) -> GDALDataset*
    {
        const std::string_view name(info->pszFilename);
        if (!name.starts_with("MWG_NONFINITE:"))
        {
            return nullptr;
        }
        return new NonFiniteGeometryDataset(
            name.find("line") != std::string_view::npos,
            name.ends_with("fast"));
    };
    GetGDALDriverManager()->RegisterDriver(driver.get());

    for (const bool lineGeometry : {false, true})
    {
        for (const bool fastExtent : {false, true})
        {
            const std::string path = std::string("MWG_NONFINITE:")
                + (lineGeometry ? "line-" : "point-")
                + (fastExtent ? "fast" : "slow");
            const auto dataset = VectorDataset::Open(path);
            const rendering::VectorRenderScene scene =
                rendering::CreateVectorRenderScene(dataset->Layer(0));

            EXPECT_EQ(scene.points.size(), lineGeometry ? 0U : 1U);
            EXPECT_EQ(scene.polylines.size(), lineGeometry ? 1U : 0U);
            ASSERT_TRUE(scene.extent.IsValid());
            EXPECT_DOUBLE_EQ(scene.extent.xMin, 1.0);
            EXPECT_DOUBLE_EQ(scene.extent.yMin, 2.0);
            EXPECT_DOUBLE_EQ(scene.extent.xMax, lineGeometry ? 4.0 : 1.0);
            EXPECT_DOUBLE_EQ(scene.extent.yMax, lineGeometry ? 5.0 : 2.0);
        }
    }
}

TEST(VectorRenderScene, RejectsAnEmptyGeometry)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const auto path = MakeGeometryDataset(
        directory.Path(),
        "empty-line.gpkg",
        wkbLineString,
        "LINESTRING EMPTY");
    const auto dataset = VectorDataset::Open(path);

    EXPECT_THROW(
        (void)rendering::CreateVectorRenderScene(dataset->Layer(0)),
        CoreError);
}

TEST(VectorRenderScene, LinearizesCurvedPolygonGeometry)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const auto path = MakeGeometryDataset(
        directory.Path(),
        "curved-polygon.gpkg",
        wkbCurvePolygon,
        "CURVEPOLYGON (CIRCULARSTRING (0 0, 1 1, 2 0, 1 -1, 0 0))");
    const auto dataset = VectorDataset::Open(path);

    const rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(dataset->Layer(0));

    ASSERT_EQ(scene.polygons.size(), 1u);
    ASSERT_EQ(scene.polygons.front().size(), 1u);
    EXPECT_GT(scene.polygons.front().front().size(), 5u);
}

TEST(VectorRenderScene, ConvertsAllSupportedGeometryCollectionMembers)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    std::filesystem::path path;
    {
        const GdalEnvironment::QuietScope quiet;
        path = MakeGeometryDataset(
            directory.Path(),
            "collection.gpkg",
            wkbMultiPolygon,
            "GEOMETRYCOLLECTION (POLYGON ((0 0, 4 0, 4 4, 0 4, 0 0)), "
            "LINESTRING (0 0, 1 1), POINT (2 2))");
    }
    const auto dataset = VectorDataset::Open(path);

    const rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(dataset->Layer(0));

    ASSERT_EQ(scene.polygons.size(), 1u);
    EXPECT_EQ(scene.polygons.front().front().size(), 5u);
    ASSERT_EQ(scene.points.size(), 1u);
    ASSERT_EQ(scene.polylines.size(), 1u);
    ASSERT_EQ(scene.features.size(), 1u);
    EXPECT_EQ(scene.features.front().points.count, 1u);
    EXPECT_EQ(scene.features.front().polylines.count, 1u);
    EXPECT_EQ(scene.features.front().polygons.count, 1u);
    EXPECT_EQ(scene.features.front().styleIndex, 0u);
    ASSERT_EQ(scene.styles.size(), 1u);
    EXPECT_EQ(scene.styles[0], LayerDrawingOptions{});
    EXPECT_EQ(scene.features.front().points.offset, 0u);
    EXPECT_EQ(scene.features.front().polylines.offset, 0u);
    EXPECT_EQ(scene.features.front().polygons.offset, 0u);
    EXPECT_EQ(scene.skippedGeometryCount, 0);
}

TEST(VectorRenderScene, SkipsPolygonsWithADegenerateExteriorInsteadOfPromotingAHole)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const auto path = MakeGeometryDataset(
        directory.Path(),
        "degenerate-exterior.gpkg",
        wkbMultiPolygon,
        "MULTIPOLYGON (((0 0, 1 1), (1 1, 2 1, 2 2, 1 1)), "
        "((10 10, 14 10, 14 14, 10 10)))");
    const auto dataset = VectorDataset::Open(path);

    const rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(dataset->Layer(0));

    ASSERT_EQ(scene.polygons.size(), 1u);
    ASSERT_EQ(scene.polygons.front().size(), 1u);
    EXPECT_DOUBLE_EQ(scene.polygons.front().front().front().x, 10.0);
    EXPECT_EQ(scene.skippedGeometryCount, 1);
}

TEST(VectorRenderScene, RejectsDatasetWithoutLayers)
{
    GdalEnvironment::Initialize();
    const auto deregister = [](GDALDriver* driver)
    {
        GetGDALDriverManager()->DeregisterDriver(driver);
        delete driver;
    };
    const std::unique_ptr<GDALDriver, decltype(deregister)> driver{
        std::make_unique<GDALDriver>().release(),
        deregister};
    driver->SetDescription("MWGEmptyVector");
    driver->SetMetadataItem(GDAL_DCAP_VECTOR, "YES");
    driver->SetMetadataItem(GDAL_DCAP_OPEN, "YES");
    driver->pfnIdentify = [](GDALOpenInfo* info)
    {
        return std::string_view(info->pszFilename).starts_with(
                   "MWG_VECTOR_NO_LAYERS:")
                   ? TRUE
                   : FALSE;
    };
    driver->pfnOpen = [](GDALOpenInfo* info) -> GDALDataset*
    {
        return std::string_view(info->pszFilename).starts_with(
                   "MWG_VECTOR_NO_LAYERS:")
                   ? new EmptyVectorDataset()
                   : nullptr;
    };
    GetGDALDriverManager()->RegisterDriver(driver.get());

    const auto dataset = VectorDataset::Open("MWG_VECTOR_NO_LAYERS:empty");
    ASSERT_EQ(dataset->LayerCount(), 0);
    EXPECT_THROW(
        (void)rendering::CreateVectorRenderScene(*dataset),
        CoreError);
}

TEST(VectorRenderScene, ConvertsPointAndLineLayers)
{
    GdalEnvironment::Initialize();
    TempDirectory directory;
    const std::tuple<OGRwkbGeometryType, const char*, const char*> cases[] = {
        {wkbPoint, "point.gpkg", "POINT (1 2)"},
        {wkbLineString, "line.gpkg", "LINESTRING (0 0, 1 1, 2 0)"}};

    for (const auto& [geometryType, fileName, geometryWkt] : cases)
    {
        SCOPED_TRACE(fileName);
        const auto path = MakeGeometryDataset(
            directory.Path(), fileName, geometryType, geometryWkt);
        const auto dataset = VectorDataset::Open(path);
        const auto layerScene =
            rendering::CreateVectorRenderScene(dataset->Layer(0));
        const auto datasetScene =
            rendering::CreateVectorRenderScene(*dataset);
        EXPECT_FALSE(layerScene.Empty());
        EXPECT_FALSE(datasetScene.Empty());
    }
}

TEST(VectorRenderScene, DatasetOverloadUsesFirstPolygonLayer)
{
    TempDirectory directory;
    const auto path = MakeTwoLayerDataset(
        directory.Path(),
        "polygon-first.gpkg",
        wkbPolygon,
        "POLYGON ((0 0, 2 0, 2 2, 0 2, 0 0))",
        wkbPolygon,
        "POLYGON ((10 10, 12 10, 12 12, 10 12, 10 10))");
    const auto dataset = VectorDataset::Open(path);

    ASSERT_EQ(dataset->LayerCount(), 2);
    const rendering::VectorRenderScene scene =
        rendering::CreateVectorRenderScene(*dataset);
    const rendering::VectorRenderScene firstLayerScene =
        rendering::CreateVectorRenderScene(dataset->Layer(0));
    EXPECT_EQ(scene.sourceFeatureCount, dataset->Layer(0).FeatureCount());
    ExpectSameScene(scene, firstLayerScene);
}

TEST(VectorRenderScene, DatasetOverloadUsesFirstPointLayer)
{
    TempDirectory directory;
    const auto path = MakeTwoLayerDataset(
        directory.Path(),
        "point-first.gpkg",
        wkbPoint,
        "POINT (0 0)",
        wkbPolygon,
        "POLYGON ((0 0, 2 0, 2 2, 0 2, 0 0))");
    const auto dataset = VectorDataset::Open(path);

    ASSERT_EQ(dataset->LayerCount(), 2);
    const auto scene = rendering::CreateVectorRenderScene(*dataset);
    ASSERT_EQ(scene.points.size(), 1u);
    EXPECT_TRUE(scene.polygons.empty());
}

TEST(VectorRenderScene, PropagatesMidStreamFeatureReadFailure)
{
    GdalEnvironment::Initialize();
    const auto deregister = [](GDALDriver* driver)
    {
        GetGDALDriverManager()->DeregisterDriver(driver);
        delete driver;
    };
    const std::unique_ptr<GDALDriver, decltype(deregister)> driver{
        std::make_unique<GDALDriver>().release(),
        deregister};
    driver->SetDescription("MWGMidStreamFailure");
    driver->SetMetadataItem(GDAL_DCAP_VECTOR, "YES");
    driver->SetMetadataItem(GDAL_DCAP_OPEN, "YES");
    driver->pfnIdentify = [](GDALOpenInfo* info)
    {
        return std::string_view(info->pszFilename).starts_with(
                   "MWG_VECTOR_READ_FAILURE:")
                   ? TRUE
                   : FALSE;
    };
    driver->pfnOpen = [](GDALOpenInfo* info) -> GDALDataset*
    {
        return std::string_view(info->pszFilename).starts_with(
                   "MWG_VECTOR_READ_FAILURE:")
                   ? new MidStreamFailureDataset()
                   : nullptr;
    };
    GetGDALDriverManager()->RegisterDriver(driver.get());

    const auto dataset = VectorDataset::Open("MWG_VECTOR_READ_FAILURE:features");
    try
    {
        (void)rendering::CreateVectorRenderScene(dataset->Layer(0));
        FAIL() << "Expected scene creation to report the feature read failure";
    }
    catch (const CoreError& error)
    {
        EXPECT_NE(
            std::string(error.what()).find(
                "Simulated mid-stream feature read failure"),
            std::string::npos);
    }
}
