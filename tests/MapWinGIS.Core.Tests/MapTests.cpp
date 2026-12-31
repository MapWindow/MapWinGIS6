// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapTests.cpp
 * @brief Tests the map model, its layer collection, and extent aggregation.
 *
 * Verifies stable layer identities, ordering, visibility, dataset ownership,
 * and combined extents without creating a window or using ActiveX.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "TestData.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/map/Map.h"
#include "mapwingis/rendering/MapRenderScene.h"
#include "mapwingis/vector/VectorDataset.h"

using namespace mwg;
using namespace mwg::test;

namespace
{
    void ExpectExtent(const Extent& actual, const Extent& expected)
    {
        EXPECT_DOUBLE_EQ(actual.xMin, expected.xMin);
        EXPECT_DOUBLE_EQ(actual.yMin, expected.yMin);
        EXPECT_DOUBLE_EQ(actual.xMax, expected.xMax);
        EXPECT_DOUBLE_EQ(actual.yMax, expected.yMax);
    }

    void ExpectExtentNear(const Extent& actual, const Extent& expected)
    {
        EXPECT_NEAR(actual.xMin, expected.xMin, 1e-10);
        EXPECT_NEAR(actual.yMin, expected.yMin, 1e-10);
        EXPECT_NEAR(actual.xMax, expected.xMax, 1e-10);
        EXPECT_NEAR(actual.yMax, expected.yMax, 1e-10);
    }

    struct Hsl final
    {
        double hue;
        double saturation;
        double lightness;
    };

    [[nodiscard]] Hsl ToHsl(const RgbColor& color)
    {
        const double red = static_cast<double>(color.red) / 255.0;
        const double green = static_cast<double>(color.green) / 255.0;
        const double blue = static_cast<double>(color.blue) / 255.0;
        const double maximum = std::max({red, green, blue});
        const double minimum = std::min({red, green, blue});
        const double delta = maximum - minimum;
        const double lightness = (maximum + minimum) / 2.0;
        double hue = 0.0;
        double saturation = 0.0;
        if (delta != 0.0)
        {
            saturation = delta / (1.0 - std::abs(2.0 * lightness - 1.0));
            hue = maximum == red
                ? std::fmod((green - blue) / delta, 6.0)
                : maximum == green
                    ? (blue - red) / delta + 2.0
                    : (red - green) / delta + 4.0;
            hue /= 6.0;
            if (hue < 0.0)
            {
                hue += 1.0;
            }
        }
        return {hue, saturation, lightness};
    }

    class MapTest : public testing::Test
    {
    protected:
        /// Opens a generated dataset whose only layer holds these rectangles.
        std::shared_ptr<VectorDataset> OpenRectangles(const std::vector<Extent>& rectangles,
                                                      const OpenMode mode = OpenMode::ReadOnly)
        {
            const std::string fileName = "layer-" + std::to_string(_datasetCount++) + ".gpkg";
            return VectorDataset::Open(
                MakeRectanglesDataset(_directory.Path(), fileName, rectangles), mode);
        }

        TempDirectory _directory;
        Map _map;
        int _datasetCount = 0;
    };
}

TEST_F(MapTest, NewMapIsEmpty)
{
    EXPECT_EQ(_map.LayerCount(), 0);
    EXPECT_TRUE(_map.GetExtent().IsEmpty());
    EXPECT_TRUE(_map.GetExtent(ExtentScope::AllLayers).IsEmpty());
    EXPECT_EQ(_map.FindLayer(LayerId{1}), nullptr);
    EXPECT_FALSE(_map.LayerPosition(LayerId{1}).has_value());
    EXPECT_THROW((void)_map.Layer(0), InvalidArgument);
}

TEST_F(MapTest, AddsLayersWithDistinctValidIdentities)
{
    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId second = _map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));

    EXPECT_TRUE(first.IsValid());
    EXPECT_TRUE(second.IsValid());
    EXPECT_NE(first, second);
    EXPECT_FALSE(LayerId{}.IsValid());
    ASSERT_EQ(_map.LayerCount(), 2);
    EXPECT_EQ(_map.Layer(0).Id(), first);
    EXPECT_EQ(_map.Layer(1).Id(), second);
    EXPECT_EQ(_map.Layer(0).Source().Name(), "rectangles");
    EXPECT_EQ(_map.Layer(0).SourceLayerIndex(), 0);
    EXPECT_TRUE(_map.Layer(0).IsVisible());
}

TEST_F(MapTest, GeneratesStablePastelOptionsForPolygonLayers)
{
    const LayerId id = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const MapLayer* layer = _map.FindLayer(id);
    ASSERT_NE(layer, nullptr);
    const LayerDrawingOptions options = layer->DrawingOptions();
    const Hsl fill = ToHsl(options.fillColor);
    const Hsl outline = ToHsl(options.outlineColor);

    EXPECT_GE(fill.saturation, 0.34);
    EXPECT_LE(fill.saturation, 0.57);
    EXPECT_GE(fill.lightness, 0.74);
    EXPECT_LE(fill.lightness, 0.89);
    EXPECT_LT(outline.lightness, fill.lightness);
    EXPECT_EQ(options.fillTransparency, 204);
    EXPECT_EQ(options.outlineTransparency, 230);

    const auto firstScene = rendering::CreateMapRenderScene(_map);
    const auto secondScene = rendering::CreateMapRenderScene(_map);
    ASSERT_EQ(firstScene.layers.size(), 1U);
    ASSERT_EQ(secondScene.layers.size(), 1U);
    EXPECT_EQ(firstScene.layers[0].drawingOptions, options);
    EXPECT_EQ(secondScene.layers[0].drawingOptions, options);
    EXPECT_EQ(layer->DrawingOptions(), options);
}

TEST_F(MapTest, GeneratesVisuallyDistinctPolygonColors)
{
    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId second = _map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));
    const Hsl firstColor = ToHsl(_map.FindLayer(first)->DrawingOptions().fillColor);
    const Hsl secondColor = ToHsl(_map.FindLayer(second)->DrawingOptions().fillColor);
    const double hueDistance = std::abs(firstColor.hue - secondColor.hue);
    const double circularDistance = std::min(hueDistance, 1.0 - hueDistance);

    EXPECT_GT(circularDistance, 0.08);
    EXPECT_NE(_map.FindLayer(first)->DrawingOptions().fillColor,
              _map.FindLayer(second)->DrawingOptions().fillColor);
}

TEST_F(MapTest, PreservesExplicitDrawingOptions)
{
    LayerDrawingOptions explicitOptions;
    explicitOptions.fillColor = {240, 20, 10};
    explicitOptions.outlineColor = {12, 30, 48};
    explicitOptions.fillTransparency = 17;
    explicitOptions.outlineTransparency = 29;
    explicitOptions.outlineWidth = 3;
    explicitOptions.pointDiameter = 12;

    const LayerId id =
        _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}), 0, explicitOptions);
    const MapLayer* layer = _map.FindLayer(id);
    ASSERT_NE(layer, nullptr);
    EXPECT_EQ(layer->DrawingOptions(), explicitOptions);
    EXPECT_EQ(
        rendering::CreateMapRenderScene(_map).layers[0].drawingOptions,
        explicitOptions);
}

TEST_F(MapTest, DoesNotGeneratePastelOptionsForNonPolygonLayers)
{
    const LayerId id = _map.AddLayer(
        VectorDataset::Open(MakeLineDataset(_directory.Path(), "line.gpkg")));
    const MapLayer* layer = _map.FindLayer(id);
    ASSERT_NE(layer, nullptr);

    EXPECT_EQ(layer->DrawingOptions(), LayerDrawingOptions{});
    EXPECT_EQ(layer->Source().Type(), ShapeType::PolyLine);
}

TEST_F(MapTest, RejectsInvalidExplicitDrawingOptionDimensions)
{
    const std::shared_ptr<VectorDataset> dataset =
        OpenRectangles({{0, 0, 1, 1}});
    LayerDrawingOptions options;
    for (const int pointDiameter : {0, std::numeric_limits<int>::max()})
    {
        options.pointDiameter = pointDiameter;
        EXPECT_THROW((void)_map.AddLayer(dataset, 0, options), InvalidArgument);
    }
    EXPECT_EQ(_map.LayerCount(), 0);
}

TEST_F(MapTest, ChangesDrawingOptionsOnlyAfterSuccessfulValidation)
{
    const LayerId id = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerDrawingOptions original =
        _map.FindLayer(id)->DrawingOptions();
    LayerDrawingOptions updated = original;
    updated.fillColor = {240, 30, 20};
    updated.fillTransparency = 17;
    updated.outlineWidth = 4;

    std::vector<MapLayerChange> changes;
    (void)_map.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            if (change.type == MapLayerChangeType::DrawingOptionsChanged)
            {
                EXPECT_EQ(_map.FindLayer(id)->DrawingOptions(), updated);
                changes.push_back(change);
            }
        });

    ASSERT_TRUE(_map.SetLayerDrawingOptions(id, updated));
    EXPECT_EQ(_map.FindLayer(id)->DrawingOptions(), updated);
    ASSERT_EQ(changes.size(), 1U);
    EXPECT_EQ(changes.front().type, MapLayerChangeType::DrawingOptionsChanged);
    EXPECT_EQ(changes.front().layerId, id);
    EXPECT_FALSE(_map.SetLayerDrawingOptions(id, updated));
    EXPECT_EQ(changes.size(), 1U);

    LayerDrawingOptions invalid = updated;
    invalid.pointDiameter = 0;
    EXPECT_THROW(
        (void)_map.SetLayerDrawingOptions(id, invalid),
        InvalidArgument);
    EXPECT_EQ(_map.FindLayer(id)->DrawingOptions(), updated);
    EXPECT_EQ(changes.size(), 1U);
    EXPECT_FALSE(_map.SetLayerDrawingOptions(LayerId{999}, original));
}

TEST_F(MapTest, AdoptsTheFirstProjectedLayerProjection)
{
    const std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(MakeSampleShapefile(_directory.Path()));

    (void)_map.AddLayer(dataset);

    ASSERT_TRUE(_map.Projection().has_value());
    EXPECT_TRUE(_map.Projection()->IsSame(dataset->Layer(0).Projection()));
    EXPECT_EQ(_map.Projection()->Epsg(), 28992);
}

TEST_F(MapTest, DoesNotAdoptFromAProjectionlessLayer)
{
    (void)_map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));

    EXPECT_FALSE(_map.Projection().has_value());

    const std::shared_ptr<VectorDataset> projected =
        VectorDataset::Open(MakeSampleShapefile(_directory.Path()));
    (void)_map.AddLayer(projected);
    ASSERT_TRUE(_map.Projection().has_value());
    EXPECT_EQ(_map.Projection()->Epsg(), 28992);
}

TEST_F(MapTest, DoesNotAdoptReservedUndefinedGeoPackageProjections)
{
    for (const int srsId : {-1, 0})
    {
        SCOPED_TRACE(srsId);
        const std::vector<Extent> rectangles{{0, 0, 1, 1}};
        const std::filesystem::path path =
            MakeRectanglesDataset(_directory.Path(), "undefined-" +
                                   std::to_string(srsId) + ".gpkg", rectangles);
        SetGeoPackageSrsId(path, srsId);

        Map map;
        (void)map.AddLayer(VectorDataset::Open(path));
        EXPECT_FALSE(map.Projection().has_value());

        (void)map.AddLayer(
            VectorDataset::Open(MakeSampleShapefile(
                _directory.Path(), "projected-" + std::to_string(srsId))));
        ASSERT_TRUE(map.Projection().has_value());
        EXPECT_EQ(map.Projection()->Epsg(), 28992);
    }
}

TEST(MapProjection, AddsLayerWithUnreadableProjectionWithoutAdoptingIt)
{
    VectorReadTestDriver driver;
    driver.unreadableProjection = true;
    const std::shared_ptr<VectorDataset> unreadable =
        VectorDataset::Open(VectorReadTestDriver::kPath);
    ASSERT_THROW((void)unreadable->Layer(0).Projection(), CoreError);

    Map map;
    const LayerId id = map.AddLayer(unreadable);
    EXPECT_NE(map.FindLayer(id), nullptr);
    EXPECT_FALSE(map.Projection().has_value());

    TempDirectory directory;
    (void)map.AddLayer(VectorDataset::Open(MakeSampleShapefile(directory.Path())));
    ASSERT_TRUE(map.Projection().has_value());
    EXPECT_EQ(map.Projection()->Epsg(), 28992);
}

TEST_F(MapTest, KeepsProjectionWhenLayersAreRemovedOrCleared)
{
    const LayerId projected =
        _map.AddLayer(VectorDataset::Open(MakeSampleShapefile(_directory.Path())));
    ASSERT_TRUE(_map.Projection().has_value());

    EXPECT_TRUE(_map.RemoveLayer(projected));
    ASSERT_TRUE(_map.Projection().has_value());
    EXPECT_EQ(_map.Projection()->Epsg(), 28992);

    (void)_map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    _map.Clear();
    ASSERT_TRUE(_map.Projection().has_value());
    EXPECT_EQ(_map.Projection()->Epsg(), 28992);
}

TEST_F(MapTest, ChangesProjectionOnlyExplicitly)
{
    (void)_map.AddLayer(VectorDataset::Open(MakeSampleShapefile(_directory.Path())));
    ASSERT_TRUE(_map.Projection().has_value());

    _map.SetProjection(Projection::FromEpsg(4326));
    (void)_map.AddLayer(VectorDataset::Open(
        MakeSampleShapefile(_directory.Path(), "second")));
    ASSERT_TRUE(_map.Projection().has_value());
    EXPECT_EQ(_map.Projection()->Epsg(), 4326);

    _map.ClearProjection();
    EXPECT_FALSE(_map.Projection().has_value());
    EXPECT_THROW(_map.SetProjection(Projection{}), InvalidArgument);
    EXPECT_FALSE(_map.Projection().has_value());
}

TEST_F(MapTest, TransformsLayerExtentOnlyWhenADisplayProjectionIsSet)
{
    const std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(MakeProvincesDataset(
            _directory.Path(), "projected.gpkg"));
    const LayerId id = _map.AddLayer(dataset);
    const Extent sourceExtent = _map.FindLayer(id)->GetExtent();
    const Projection source = dataset->Layer(0).Projection();
    const Projection wgs84 = Projection::FromEpsg(4326);
    Extent expected;
    ASSERT_TRUE(source.TransformTo(wgs84).TransformBounds(sourceExtent, expected));

    ASSERT_TRUE(_map.SetLayerDisplayProjection(id, wgs84));
    EXPECT_FALSE(_map.FindLayer(id)->DisplayProjection()->IsEmpty());
    EXPECT_TRUE(_map.FindLayer(id)->DisplayProjection()->IsSame(wgs84));
    ExpectExtentNear(_map.FindLayer(id)->GetExtent(), expected);
    EXPECT_FALSE(_map.SetLayerDisplayProjection(id, wgs84));
    EXPECT_TRUE(_map.SetLayerDisplayProjection(id, source));
    EXPECT_FALSE(_map.FindLayer(id)->DisplayProjection().has_value());
    ExpectExtent(_map.FindLayer(id)->GetExtent(), sourceExtent);
    EXPECT_FALSE(_map.ClearLayerDisplayProjection(id));
}

TEST_F(MapTest, RejectsDisplayReprojectionWithoutASourceProjection)
{
    const LayerId id = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));

    EXPECT_THROW(
        (void)_map.SetLayerDisplayProjection(id, Projection::FromEpsg(4326)),
        InvalidArgument);
    EXPECT_THROW(
        (void)_map.SetLayerDisplayProjection(id, Projection{}),
        InvalidArgument);
    EXPECT_FALSE(_map.SetLayerDisplayProjection(LayerId{42}, Projection::FromEpsg(4326)));
    EXPECT_FALSE(_map.ClearLayerDisplayProjection(LayerId{42}));
}

TEST_F(MapTest, DisplayProjectionStateIsIndependentForDuplicateLayers)
{
    const std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(MakeProvincesDataset(
            _directory.Path(), "duplicates.gpkg"));
    const LayerId native = _map.AddLayer(dataset);
    const LayerId transformed = _map.AddLayer(dataset);

    ASSERT_TRUE(_map.SetLayerDisplayProjection(
        transformed, Projection::FromEpsg(4326)));
    EXPECT_FALSE(_map.FindLayer(native)->DisplayProjection().has_value());
    ASSERT_TRUE(_map.FindLayer(transformed)->DisplayProjection().has_value());
    EXPECT_TRUE(_map.ClearLayerDisplayProjection(transformed));
    EXPECT_FALSE(_map.FindLayer(transformed)->DisplayProjection().has_value());
}

TEST_F(MapTest, AppendsNewLayersOnTop)
{
    const LayerId bottom = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId middle = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId top = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));

    EXPECT_EQ(_map.LayerPosition(bottom), 0);
    EXPECT_EQ(_map.LayerPosition(middle), 1);
    EXPECT_EQ(_map.LayerPosition(top), 2);
}

TEST_F(MapTest, MovesLayersWithoutChangingTheirIdentitiesOrReferences)
{
    const LayerId bottom = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId middle = _map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));
    const LayerId top = _map.AddLayer(OpenRectangles({{4, 4, 5, 5}}));
    const MapLayer* middleLayer = _map.FindLayer(middle);

    ASSERT_TRUE(_map.MoveLayer(bottom, 2));
    EXPECT_EQ(_map.Layer(0).Id(), middle);
    EXPECT_EQ(_map.Layer(1).Id(), top);
    EXPECT_EQ(_map.Layer(2).Id(), bottom);
    EXPECT_EQ(_map.FindLayer(middle), middleLayer);
    EXPECT_EQ(_map.LayerPosition(middle), 0);

    ASSERT_TRUE(_map.MoveLayer(bottom, 0));
    EXPECT_EQ(_map.Layer(0).Id(), bottom);
    EXPECT_EQ(_map.LayerPosition(bottom), 0);
    EXPECT_FALSE(_map.MoveLayer(bottom, 0));
    EXPECT_FALSE(_map.MoveLayer(LayerId{42}, 1));
    EXPECT_THROW((void)_map.MoveLayer(bottom, -1), InvalidArgument);
    EXPECT_THROW((void)_map.MoveLayer(bottom, 3), InvalidArgument);
}

TEST_F(MapTest, UsesAndOverridesTheSourceLayerDisplayName)
{
    const LayerId id = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const MapLayer* layer = _map.FindLayer(id);
    ASSERT_NE(layer, nullptr);
    EXPECT_EQ(layer->Name(), "rectangles");
    EXPECT_EQ(layer->Source().Name(), "rectangles");

    ASSERT_TRUE(_map.SetLayerName(id, "Presentation name"));
    EXPECT_EQ(layer->Name(), "Presentation name");
    EXPECT_EQ(layer->Source().Name(), "rectangles");
    EXPECT_EQ(layer->Id(), id);
    EXPECT_FALSE(_map.SetLayerName(id, "Presentation name"));
    EXPECT_THROW((void)_map.SetLayerName(id, ""), InvalidArgument);
    EXPECT_FALSE(_map.SetLayerName(LayerId{42}, "Missing"));
}

TEST_F(MapTest, PublishesSuccessfulLayerChangesInOrder)
{
    std::vector<MapLayerChange> changes;
    const MapLayerChangeObserverId observer =
        _map.AddLayerChangeObserver([&](const MapLayerChange& change)
        {
            changes.push_back(change);
        });

    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId second = _map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));
    ASSERT_TRUE(_map.MoveLayer(first, 1));
    ASSERT_TRUE(_map.SetLayerName(first, "Renamed"));
    ASSERT_TRUE(_map.SetLayerVisible(first, false));
    ASSERT_TRUE(_map.RemoveLayer(second));
    _map.Clear();

    ASSERT_EQ(changes.size(), 7U);
    EXPECT_EQ(changes[0].type, MapLayerChangeType::Added);
    EXPECT_EQ(changes[0].layerId, first);
    EXPECT_EQ(changes[0].newPosition, 0);
    EXPECT_EQ(changes[1].type, MapLayerChangeType::Added);
    EXPECT_EQ(changes[1].layerId, second);
    EXPECT_EQ(changes[1].newPosition, 1);
    EXPECT_EQ(changes[2].type, MapLayerChangeType::Moved);
    EXPECT_EQ(changes[2].layerId, first);
    EXPECT_EQ(changes[2].oldPosition, 0);
    EXPECT_EQ(changes[2].newPosition, 1);
    EXPECT_EQ(changes[3].type, MapLayerChangeType::NameChanged);
    EXPECT_EQ(changes[4].type, MapLayerChangeType::VisibilityChanged);
    EXPECT_FALSE(changes[4].visible);
    EXPECT_EQ(changes[5].type, MapLayerChangeType::Removed);
    EXPECT_EQ(changes[5].oldPosition, 0);
    EXPECT_EQ(changes[6].type, MapLayerChangeType::Cleared);

    ASSERT_TRUE(_map.RemoveLayerChangeObserver(observer));
    EXPECT_FALSE(_map.RemoveLayerChangeObserver(observer));
    (void)_map.AddLayer(OpenRectangles({{8, 8, 9, 9}}));
    EXPECT_EQ(changes.size(), 7U);
}

TEST_F(MapTest, DoesNotPublishChangesForFailedOrNoOpOperations)
{
    std::vector<MapLayerChange> changes;
    (void)_map.AddLayerChangeObserver([&](const MapLayerChange& change)
    {
        changes.push_back(change);
    });
    const LayerId existing =
        _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    changes.clear();

    EXPECT_FALSE(_map.RemoveLayer(LayerId{42}));
    EXPECT_FALSE(_map.SetLayerVisible(LayerId{42}, false));
    EXPECT_FALSE(_map.SetLayerVisible(existing, true));
    EXPECT_FALSE(_map.SetLayerName(LayerId{42}, "Missing"));
    EXPECT_FALSE(_map.MoveLayer(LayerId{42}, 0));
    EXPECT_TRUE(changes.empty());

    Map empty;
    (void)empty.AddLayerChangeObserver([&](const MapLayerChange& change)
    {
        changes.push_back(change);
    });
    empty.Clear();
    EXPECT_TRUE(changes.empty());
}

TEST_F(MapTest, ObserverExceptionsDoNotUndoCommittedChanges)
{
    (void)_map.AddLayerChangeObserver([](const MapLayerChange&)
    {
        throw std::runtime_error("observer failure");
    });

    EXPECT_TRUE(_map.AddLayer(OpenRectangles({{0, 0, 1, 1}})).IsValid());
    EXPECT_EQ(_map.LayerCount(), 1);
}

TEST_F(MapTest, RejectsMissingDatasetAndOutOfRangeLayerIndex)
{
    const std::shared_ptr<VectorDataset> dataset = OpenRectangles({{0, 0, 1, 1}});

    EXPECT_THROW((void)_map.AddLayer(nullptr), InvalidArgument);
    EXPECT_THROW((void)_map.AddLayer(dataset, -1), InvalidArgument);
    EXPECT_THROW((void)_map.AddLayer(dataset, 1), InvalidArgument);
    EXPECT_EQ(_map.LayerCount(), 0);
}

TEST_F(MapTest, AddsRequestedNonZeroSourceLayer)
{
    const std::shared_ptr<VectorDataset> dataset = VectorDataset::Open(
        MakeTwoLayerDataset(_directory.Path(), "two-layers.gpkg"));
    ASSERT_EQ(dataset->LayerCount(), 2);

    const LayerId id = _map.AddLayer(dataset, 1);
    const MapLayer* layer = _map.FindLayer(id);
    ASSERT_NE(layer, nullptr);
    EXPECT_EQ(layer->SourceLayerIndex(), 1);
    EXPECT_EQ(layer->Source().Name(), "second");
}

TEST_F(MapTest, RejectsOutOfRangePositions)
{
    (void)_map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));

    EXPECT_THROW((void)_map.Layer(-1), InvalidArgument);
    EXPECT_THROW((void)_map.Layer(1), InvalidArgument);
}

TEST_F(MapTest, RemovesLayerByIdentity)
{
    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId second = _map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));

    EXPECT_TRUE(_map.RemoveLayer(first));
    ASSERT_EQ(_map.LayerCount(), 1);
    EXPECT_EQ(_map.Layer(0).Id(), second);
    EXPECT_EQ(_map.FindLayer(first), nullptr);
    EXPECT_FALSE(_map.RemoveLayer(first));
    EXPECT_FALSE(_map.RemoveLayer(LayerId{}));
    EXPECT_EQ(_map.LayerCount(), 1);
}

TEST_F(MapTest, KeepsIdentitiesAndReferencesStableWhenOtherLayersAreRemoved)
{
    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId second = _map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));
    const LayerId third = _map.AddLayer(OpenRectangles({{4, 4, 5, 5}}));
    const MapLayer* thirdLayer = _map.FindLayer(third);
    ASSERT_NE(thirdLayer, nullptr);

    ASSERT_TRUE(_map.RemoveLayer(second));

    EXPECT_EQ(_map.FindLayer(third), thirdLayer);
    EXPECT_EQ(thirdLayer->Id(), third);
    ExpectExtent(thirdLayer->GetExtent(), {4, 4, 5, 5});
    EXPECT_EQ(_map.LayerPosition(first), 0);
    EXPECT_EQ(_map.LayerPosition(third), 1);
    EXPECT_FALSE(_map.LayerPosition(second).has_value());
}

TEST_F(MapTest, NeverReusesIdentities)
{
    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    ASSERT_TRUE(_map.RemoveLayer(first));
    const LayerId second = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    _map.Clear();
    const LayerId third = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));

    EXPECT_NE(second, first);
    EXPECT_NE(third, first);
    EXPECT_NE(third, second);
    EXPECT_EQ(_map.FindLayer(first), nullptr);
    EXPECT_EQ(_map.FindLayer(second), nullptr);
}

TEST_F(MapTest, ClearRemovesAllLayers)
{
    const LayerId first = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    (void)_map.AddLayer(OpenRectangles({{2, 2, 3, 3}}));

    _map.Clear();

    EXPECT_EQ(_map.LayerCount(), 0);
    EXPECT_EQ(_map.FindLayer(first), nullptr);
    EXPECT_TRUE(_map.GetExtent().IsEmpty());
}

TEST_F(MapTest, AddsTheSameSourceLayerAsSeparateLayers)
{
    const std::shared_ptr<VectorDataset> dataset = OpenRectangles({{0, 0, 1, 1}});
    const LayerId first = _map.AddLayer(dataset);
    const LayerId second = _map.AddLayer(dataset);

    ASSERT_EQ(_map.LayerCount(), 2);
    EXPECT_NE(first, second);
    EXPECT_EQ(&_map.Layer(0).Source(), &_map.Layer(1).Source());

    ASSERT_TRUE(_map.SetLayerVisible(first, false));
    EXPECT_FALSE(_map.FindLayer(first)->IsVisible());
    EXPECT_TRUE(_map.FindLayer(second)->IsVisible());
}

TEST_F(MapTest, SharesDatasetOwnershipWithItsLayers)
{
    std::shared_ptr<VectorDataset> dataset = OpenRectangles({{0, 0, 1, 1}});
    const std::weak_ptr<VectorDataset> observer = dataset;
    const LayerId first = _map.AddLayer(dataset);
    const LayerId second = _map.AddLayer(dataset);
    dataset.reset();

    ASSERT_FALSE(observer.expired());
    ExpectExtent(_map.FindLayer(first)->GetExtent(), {0, 0, 1, 1});
    EXPECT_EQ(&_map.FindLayer(first)->Dataset(), observer.lock().get());

    ASSERT_TRUE(_map.RemoveLayer(first));
    EXPECT_FALSE(observer.expired());
    ASSERT_TRUE(_map.RemoveLayer(second));
    EXPECT_TRUE(observer.expired());
}

TEST_F(MapTest, CombinesOverlappingLayerExtents)
{
    (void)_map.AddLayer(OpenRectangles({{0, 0, 10, 10}}));
    (void)_map.AddLayer(OpenRectangles({{5, -5, 15, 5}}));

    ExpectExtent(_map.GetExtent(), {0, -5, 15, 10});
}

TEST_F(MapTest, CombinesSeparatedLayerExtents)
{
    (void)_map.AddLayer(OpenRectangles({{-20, -20, -10, -10}}));
    (void)_map.AddLayer(OpenRectangles({{100, 200, 110, 210}, {120, 220, 130, 230}}));

    ExpectExtent(_map.GetExtent(), {-20, -20, 130, 230});
}

TEST_F(MapTest, CombinedExtentDoesNotDependOnLayerOrder)
{
    Map reversed;
    const std::vector<Extent> extents = {{0, 0, 1, 1}, {5, 6, 7, 8}, {-3, 2, -1, 4}};
    for (const Extent& extent : extents)
    {
        (void)_map.AddLayer(OpenRectangles({extent}));
    }
    for (auto extent = extents.rbegin(); extent != extents.rend(); ++extent)
    {
        (void)reversed.AddLayer(OpenRectangles({*extent}));
    }

    ExpectExtent(_map.GetExtent(), reversed.GetExtent());
    ExpectExtent(_map.GetExtent(), {-3, 0, 7, 8});
}

TEST_F(MapTest, IgnoresLayersWithoutAValidExtent)
{
    const LayerId empty = _map.AddLayer(OpenRectangles({}));
    EXPECT_TRUE(_map.FindLayer(empty)->GetExtent().IsEmpty());
    EXPECT_TRUE(_map.GetExtent().IsEmpty());

    (void)_map.AddLayer(OpenRectangles({{1, 2, 3, 4}}));

    ExpectExtent(_map.GetExtent(), {1, 2, 3, 4});
}

TEST_F(MapTest, HiddenLayersAreExcludedFromTheVisibleExtent)
{
    (void)_map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    const LayerId hidden = _map.AddLayer(OpenRectangles({{10, 10, 20, 20}}));

    ASSERT_TRUE(_map.SetLayerVisible(hidden, false));

    EXPECT_FALSE(_map.FindLayer(hidden)->IsVisible());
    ExpectExtent(_map.GetExtent(), {0, 0, 1, 1});
    ExpectExtent(_map.GetExtent(ExtentScope::AllLayers), {0, 0, 20, 20});

    ASSERT_TRUE(_map.SetLayerVisible(hidden, true));
    ExpectExtent(_map.GetExtent(), {0, 0, 20, 20});
}

TEST_F(MapTest, MapWithOnlyHiddenLayersHasNoVisibleExtent)
{
    const LayerId layer = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}));
    ASSERT_TRUE(_map.SetLayerVisible(layer, false));

    EXPECT_TRUE(_map.GetExtent().IsEmpty());
    ExpectExtent(_map.GetExtent(ExtentScope::AllLayers), {0, 0, 1, 1});
}

TEST_F(MapTest, SetLayerVisibleRejectsUnknownIdentity)
{
    EXPECT_FALSE(_map.SetLayerVisible(LayerId{42}, false));
}

TEST_F(MapTest, ExtentReflectsSourceGeometryEdits)
{
    const LayerId layer = _map.AddLayer(OpenRectangles({{0, 0, 1, 1}}, OpenMode::Update));
    ExpectExtent(_map.GetExtent(), {0, 0, 1, 1});

    _map.FindLayer(layer)->Source().SetGeometryWkt(0, "POLYGON ((0 0, 4 0, 4 3, 0 3, 0 0))");

    ExpectExtent(_map.GetExtent(), {0, 0, 4, 3});
}

TEST(Extent, IsValidRequiresANonEmptyFiniteExtent)
{
    constexpr double kInfinity = std::numeric_limits<double>::infinity();
    constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

    EXPECT_TRUE((Extent{0, 0, 1, 1}.IsValid()));
    EXPECT_TRUE((Extent{1, 1, 1, 1}.IsValid()));
    EXPECT_FALSE(Extent{}.IsValid());
    EXPECT_FALSE((Extent{1, 0, 0, 1}.IsValid()));
    EXPECT_FALSE((Extent{0, 0, kInfinity, 1}.IsValid()));
    EXPECT_FALSE((Extent{-kInfinity, 0, 1, 1}.IsValid()));
    EXPECT_FALSE((Extent{0, kNaN, 1, 1}.IsValid()));
}
