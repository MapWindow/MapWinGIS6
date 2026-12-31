// SPDX-License-Identifier: MPL-2.0

/**
 * @file CategoryTests.cpp
 * @brief Tests category mutation, expression resolution, and scene styles.
 */
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <ogrsf_frmts.h>

#include "TestData.h"
#include "internal/CategoryCollectionAccess.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/map/Map.h"
#include "mapwingis/rendering/MapRenderScene.h"
#include "mapwingis/vector/VectorDataset.h"

using namespace mwg;
using namespace mwg::test;

namespace
{
    class CategoryTest : public testing::Test
    {
    protected:
        [[nodiscard]] LayerId AddSampleLayer()
        {
            _dataset = VectorDataset::Open(
                MakeSampleShapefile(_directory.Path(), "categories"));
            return _map.AddLayer(_dataset);
        }

        TempDirectory _directory;
        std::shared_ptr<VectorDataset> _dataset;
        Map _map;
    };
}

TEST_F(CategoryTest, MaintainsNamesStableIdsAndPriorityOrder)
{
    const LayerId layerId = AddSampleLayer();
    std::vector<MapLayerChange> changes;
    (void)_map.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            if (change.type == MapLayerChangeType::CategoriesChanged)
            {
                changes.push_back(change);
            }
        });

    LayerDrawingOptions options;
    options.fillColor = {220, 30, 20};
    const std::optional<CategoryId> first =
        _map.AddCategory(layerId, "Duplicate", "ID = 1", options);
    const std::optional<CategoryId> second =
        _map.AddCategory(layerId, "Duplicate", "ID = 2");
    const std::optional<CategoryId> third =
        _map.AddCategory(layerId, "Third", "ID = 3");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    EXPECT_LT(first->value, second->value);
    EXPECT_LT(second->value, third->value);

    const CategoryCollection& categories =
        _map.FindLayer(layerId)->Categories();
    ASSERT_EQ(categories.Count(), 3);
    EXPECT_EQ(categories.At(0).Id(), first);
    EXPECT_EQ(categories.At(1).Id(), second);
    EXPECT_EQ(categories.At(2).Id(), third);
    EXPECT_EQ(categories.FindByName("Duplicate"), categories.Get(*first));
    EXPECT_EQ(categories.Get(*first)->DrawingOptions(), options);
    EXPECT_EQ(categories.Get(*second)->DrawingOptions(), LayerDrawingOptions{});
    EXPECT_EQ(categories.FindByName("missing"), nullptr);
    EXPECT_THROW((void)categories.At(-1), InvalidArgument);
    EXPECT_THROW((void)categories.At(3), InvalidArgument);
    EXPECT_THROW(
        (void)_map.MoveCategory(layerId, *first, categories.Count()),
        InvalidArgument);

    const Category* stable = categories.Get(*second);
    ASSERT_TRUE(_map.MoveCategory(layerId, *third, 0));
    EXPECT_EQ(categories.At(0).Id(), third);
    EXPECT_EQ(categories.Get(*second), stable);
    EXPECT_FALSE(_map.MoveCategory(layerId, *third, 0));
    ASSERT_TRUE(_map.RemoveCategory(layerId, *second));
    EXPECT_EQ(categories.Get(*second), nullptr);

    const std::optional<CategoryId> replacement =
        _map.AddCategory(layerId, "Replacement", "ID >= 1");
    ASSERT_TRUE(replacement.has_value());
    EXPECT_GT(replacement->value, third->value);
    ASSERT_TRUE(_map.ClearCategories(layerId));
    EXPECT_EQ(categories.Count(), 0);
    EXPECT_EQ(categories.FindByName("Replacement"), nullptr);
    EXPECT_FALSE(_map.ClearCategories(layerId));

    const std::optional<CategoryId> afterClear =
        _map.AddCategory(layerId, "After clear", "ID = 1");
    ASSERT_TRUE(afterClear.has_value());
    EXPECT_GT(afterClear->value, replacement->value);
    EXPECT_EQ(changes.size(), 8U);
}

TEST_F(CategoryTest, MutatesOnlyAfterValidationAndPublishesCommittedChanges)
{
    const LayerId layerId = AddSampleLayer();
    const CategoryId categoryId = _map.AddCategory(
        layerId, "Initial", "ID = 1").value();
    const CategoryCollection& categories =
        _map.FindLayer(layerId)->Categories();
    const Category* category = categories.Get(categoryId);
    ASSERT_NE(category, nullptr);

    std::vector<MapLayerChange> changes;
    (void)_map.AddLayerChangeObserver(
        [&](const MapLayerChange& change)
        {
            if (change.type == MapLayerChangeType::CategoriesChanged)
            {
                EXPECT_EQ(change.layerId, layerId);
                changes.push_back(change);
            }
        });

    LayerDrawingOptions options = category->DrawingOptions();
    options.lineWidth = 4;
    options.outlineColor = {1, 2, 3};
    ASSERT_TRUE(_map.SetCategoryName(layerId, categoryId, "Renamed"));
    ASSERT_TRUE(_map.SetCategoryExpression(layerId, categoryId, "ID = 2"));
    ASSERT_TRUE(_map.SetCategoryDrawingOptions(
        layerId, categoryId, options));
    ASSERT_TRUE(_map.SetCategoryEnabled(layerId, categoryId, false));
    EXPECT_EQ(category->Name(), "Renamed");
    EXPECT_EQ(category->Expression(), "ID = 2");
    EXPECT_EQ(category->DrawingOptions(), options);
    EXPECT_FALSE(category->IsEnabled());
    EXPECT_EQ(changes.size(), 4U);

    EXPECT_FALSE(_map.SetCategoryName(layerId, categoryId, "Renamed"));
    EXPECT_FALSE(_map.SetCategoryExpression(layerId, categoryId, "ID = 2"));
    EXPECT_FALSE(_map.SetCategoryDrawingOptions(
        layerId, categoryId, options));
    EXPECT_FALSE(_map.SetCategoryEnabled(layerId, categoryId, false));
    EXPECT_EQ(changes.size(), 4U);

    EXPECT_THROW(
        (void)_map.SetCategoryName(layerId, categoryId, ""),
        InvalidArgument);
    EXPECT_THROW(
        (void)_map.SetCategoryExpression(
            layerId, categoryId, "MISSING_FIELD = 1"),
        CoreError);
    EXPECT_THROW(
        (void)_map.SetCategoryExpression(layerId, categoryId, "ID ="),
        CoreError);
    EXPECT_THROW(
        (void)_map.SetCategoryExpression(layerId, categoryId, ""),
        CoreError);

    LayerDrawingOptions invalid = options;
    invalid.pointDiameter = 0;
    EXPECT_THROW(
        (void)_map.SetCategoryDrawingOptions(
            layerId, categoryId, invalid),
        InvalidArgument);
    EXPECT_EQ(category->Name(), "Renamed");
    EXPECT_EQ(category->Expression(), "ID = 2");
    EXPECT_EQ(category->DrawingOptions(), options);
    EXPECT_FALSE(category->IsEnabled());
    EXPECT_EQ(changes.size(), 4U);

    EXPECT_THROW(
        (void)_map.AddCategory(layerId, "", "ID = 1"),
        InvalidArgument);
    EXPECT_THROW(
        (void)_map.AddCategory(layerId, "Missing", "MISSING_FIELD = 1"),
        CoreError);
    EXPECT_THROW(
        (void)_map.AddCategory(layerId, "Invalid syntax", "ID ="),
        CoreError);
    EXPECT_THROW(
        (void)_map.AddCategory(layerId, "Empty expression", ""),
        CoreError);
    invalid.pointOutlineWidth = -1;
    EXPECT_THROW(
        (void)_map.AddCategory(
            layerId, "Bad options", "ID = 1", invalid),
        InvalidArgument);
    EXPECT_EQ(categories.Count(), 1);
    EXPECT_EQ(changes.size(), 4U);

    EXPECT_FALSE(_map.RemoveCategory(layerId, CategoryId{999}));
    EXPECT_FALSE(_map.SetCategoryName(
        layerId, CategoryId{999}, "Missing"));
    EXPECT_FALSE(_map.SetCategoryExpression(
        layerId, CategoryId{999}, "invalid"));
    EXPECT_FALSE(_map.MoveCategory(layerId, CategoryId{999}, 0));
    EXPECT_FALSE(_map.AddCategory(
        LayerId{999}, "Missing", "ID = 1").has_value());
    EXPECT_FALSE(_map.ClearCategories(LayerId{999}));
    EXPECT_EQ(changes.size(), 4U);
}

TEST_F(CategoryTest, ResolvesOgrSqlExpressionsInCategoryPriorityOrder)
{
    const LayerId layerId = AddSampleLayer();
    const CategoryId disabled = _map.AddCategory(
        layerId, "Disabled", "ID >= 1", LayerDrawingOptions{}, false).value();
    const CategoryId nullName = _map.AddCategory(
        layerId, "Null name", "NAME IS NULL").value();
    const CategoryId first = _map.AddCategory(
        layerId,
        "First",
        "NAME = 'first' AND (ID = 1 AND AREA >= 1)").value();
    const CategoryId second = _map.AddCategory(
        layerId,
        "Second",
        "(NAME = 'second' OR ID = 3) AND (AREA > 1.5 OR AREA = 3)").value();

    const CategoryCollection& categories =
        _map.FindLayer(layerId)->Categories();
    EXPECT_FALSE(categories.Get(disabled)->IsEnabled());

    GdalEnvironment::Initialize();
    const std::filesystem::path path =
        _dataset->Path();
    GDALDatasetUniquePtr source(GDALDataset::Open(
        ToUtf8(path).c_str(),
        GDAL_OF_VECTOR | GDAL_OF_READONLY,
        nullptr,
        nullptr,
        nullptr));
    ASSERT_NE(source, nullptr);
    OGRLayer* const sourceLayer = source->GetLayer(0);
    ASSERT_NE(sourceLayer, nullptr);

    std::vector<CategoryId> resolved;
    sourceLayer->ResetReading();
    while (const OGRFeatureUniquePtr feature{sourceLayer->GetNextFeature()})
    {
        const Category* const category =
            detail::CategoryCollectionAccess::Resolve(
                categories,
                *feature);
        ASSERT_NE(category, nullptr);
        resolved.push_back(category->Id());
    }

    ASSERT_EQ(resolved.size(), 3U);
    EXPECT_EQ(resolved[0], first);
    EXPECT_EQ(resolved[1], second);
    EXPECT_EQ(resolved[2], nullName);

    ASSERT_TRUE(_map.MoveCategory(layerId, second, 0));
    sourceLayer->ResetReading();
    OGRFeatureUniquePtr feature(sourceLayer->GetNextFeature());
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(
        detail::CategoryCollectionAccess::Resolve(categories, *feature)->Id(),
        first);

    ASSERT_TRUE(_map.SetCategoryEnabled(layerId, nullName, false));
    sourceLayer->ResetReading();
    while (const OGRFeatureUniquePtr candidate{
        sourceLayer->GetNextFeature()})
    {
        if (candidate->IsFieldNull(
                candidate->GetFieldIndex(SampleLayer::kNameField)))
        {
            const Category* const resolvedCategory =
                detail::CategoryCollectionAccess::Resolve(
                    categories,
                    *candidate);
            EXPECT_EQ(resolvedCategory->Id(), second);
        }
    }
}

TEST_F(CategoryTest, SupportsTheRequiredOgrWhereOperators)
{
    const LayerId layerId = AddSampleLayer();
    const std::vector<std::string> expressions = {
        "NAME <> 'second'",
        "ID < 2",
        "ID <= 1",
        "ID > 0",
        "ID >= 1",
        "NOT (ID = 2)",
        "NAME = 'first' OR NAME = 'second'",
        "(NAME = 'first' AND ID = 1)",
        "NAME IS NOT NULL"};

    GDALDatasetUniquePtr source(GDALDataset::Open(
        ToUtf8(_dataset->Path()).c_str(),
        GDAL_OF_VECTOR | GDAL_OF_READONLY,
        nullptr,
        nullptr,
        nullptr));
    ASSERT_NE(source, nullptr);
    OGRLayer* const sourceLayer = source->GetLayer(0);
    ASSERT_NE(sourceLayer, nullptr);
    sourceLayer->ResetReading();
    const OGRFeatureUniquePtr firstFeature(sourceLayer->GetNextFeature());
    ASSERT_NE(firstFeature, nullptr);

    for (const std::string& expression : expressions)
    {
        SCOPED_TRACE(expression);
        ASSERT_TRUE(_map.ClearCategories(layerId) ||
                    _map.FindLayer(layerId)->Categories().Count() == 0);
        const std::optional<CategoryId> category =
            _map.AddCategory(layerId, "Match", expression);
        ASSERT_TRUE(category.has_value());
        EXPECT_EQ(
            detail::CategoryCollectionAccess::Resolve(
                _map.FindLayer(layerId)->Categories(), *firstFeature)
                ->Id(),
            *category);
    }
}

TEST_F(CategoryTest, SceneUsesLayerDefaultWhenNoCategoryMatches)
{
    const LayerId layerId = AddSampleLayer();
    LayerDrawingOptions defaultOptions;
    defaultOptions.fillColor = {12, 34, 56};
    defaultOptions.outlineWidth = 3;
    ASSERT_TRUE(_map.SetLayerDrawingOptions(layerId, defaultOptions));

    LayerDrawingOptions disabledOptions;
    disabledOptions.fillColor = {200, 20, 10};
    (void)_map.AddCategory(
        layerId, "Disabled", "ID >= 1", disabledOptions, false);
    (void)_map.AddCategory(
        layerId, "Other", "ID = 999", LayerDrawingOptions{});

    const rendering::MapRenderScene mapScene =
        rendering::CreateMapRenderScene(_map);

    ASSERT_EQ(mapScene.layers.size(), 1U);
    const rendering::VectorRenderScene& scene = *mapScene.layers[0].scene;
    ASSERT_EQ(scene.styles.size(), 1U);
    EXPECT_EQ(scene.styles[0], defaultOptions);
    ASSERT_EQ(scene.features.size(), 3U);
    ASSERT_EQ(scene.polygons.size(), 3U);
    for (std::size_t index = 0; index < scene.features.size(); ++index)
    {
        EXPECT_EQ(scene.features[index].styleIndex, 0U);
        EXPECT_LT(scene.features[index].styleIndex, scene.styles.size());
        EXPECT_EQ(scene.features[index].polygons.offset, index);
        EXPECT_EQ(scene.features[index].polygons.count, 1U);
    }
}

TEST_F(CategoryTest, SceneResolvesPriorityAndDeduplicatesCompleteStyles)
{
    const LayerId layerId = AddSampleLayer();
    LayerDrawingOptions defaultOptions;
    defaultOptions.fillColor = {5, 10, 15};
    ASSERT_TRUE(_map.SetLayerDrawingOptions(layerId, defaultOptions));

    LayerDrawingOptions firstOptions;
    firstOptions.fillColor = {90, 80, 70};
    firstOptions.lineWidth = 4;
    LayerDrawingOptions losingOptions;
    losingOptions.fillColor = {1, 2, 3};
    LayerDrawingOptions disabledOptions;
    disabledOptions.fillColor = {250, 0, 0};

    (void)_map.AddCategory(
        layerId, "Disabled", "ID >= 1", disabledOptions, false);
    (void)_map.AddCategory(
        layerId, "First match", "ID >= 1", firstOptions);
    (void)_map.AddCategory(
        layerId, "Overlapping", "ID = 1", losingOptions);
    (void)_map.AddCategory(
        layerId, "Identical style", "ID = 2", firstOptions);

    const rendering::MapRenderScene mapScene =
        rendering::CreateMapRenderScene(_map);

    ASSERT_EQ(mapScene.layers.size(), 1U);
    const rendering::VectorRenderScene& scene = *mapScene.layers[0].scene;
    ASSERT_EQ(scene.styles.size(), 2U);
    EXPECT_EQ(scene.styles[0], defaultOptions);
    EXPECT_EQ(scene.styles[1], firstOptions);
    ASSERT_EQ(scene.features.size(), 3U);
    EXPECT_EQ(scene.features[0].styleIndex, 1U);
    EXPECT_EQ(scene.features[1].styleIndex, 1U);
    EXPECT_EQ(scene.features[2].styleIndex, 1U);
    for (const rendering::FeatureGeometryRanges& feature : scene.features)
    {
        EXPECT_LT(feature.styleIndex, scene.styles.size());
    }
    ASSERT_EQ(scene.polygons.size(), 3U);
    EXPECT_EQ(scene.features[0].polygons.offset, 0U);
    EXPECT_EQ(scene.features[1].polygons.offset, 1U);
    EXPECT_EQ(scene.features[2].polygons.offset, 2U);
}

TEST_F(CategoryTest, SceneAlignsDifferentStylesWithSourceFeatures)
{
    const LayerId layerId = AddSampleLayer();
    LayerDrawingOptions firstOptions;
    firstOptions.fillColor = {11, 22, 33};
    LayerDrawingOptions thirdOptions;
    thirdOptions.fillColor = {44, 55, 66};
    ASSERT_TRUE(_map.SetLayerDrawingOptions(
        layerId, LayerDrawingOptions{}));
    (void)_map.AddCategory(layerId, "First", "ID = 1", firstOptions);
    (void)_map.AddCategory(layerId, "Third", "ID = 3", thirdOptions);

    const rendering::MapRenderScene mapScene =
        rendering::CreateMapRenderScene(_map);

    ASSERT_EQ(mapScene.layers.size(), 1U);
    const rendering::VectorRenderScene& scene = *mapScene.layers[0].scene;
    ASSERT_EQ(scene.styles.size(), 3U);
    ASSERT_EQ(scene.features.size(), 3U);
    EXPECT_EQ(scene.styles[0], LayerDrawingOptions{});
    EXPECT_EQ(scene.styles[scene.features[0].styleIndex], firstOptions);
    EXPECT_EQ(scene.styles[scene.features[1].styleIndex], LayerDrawingOptions{});
    EXPECT_EQ(scene.styles[scene.features[2].styleIndex], thirdOptions);
    ASSERT_EQ(scene.polygons.size(), 3U);
    for (std::size_t index = 0; index < scene.features.size(); ++index)
    {
        const rendering::FeatureGeometryRanges& feature =
            scene.features[index];
        EXPECT_LT(feature.styleIndex, scene.styles.size());
        EXPECT_EQ(feature.polygons.offset, index);
        EXPECT_EQ(feature.polygons.count, 1U);
        EXPECT_EQ(feature.points.count, 0U);
        EXPECT_EQ(feature.polylines.count, 0U);
    }
}

TEST_F(CategoryTest, SceneKeepsOneStyleForMultipartAndCollectionGeometry)
{
    const std::tuple<const char*, OGRwkbGeometryType, const char*> cases[] = {
        {"multipart.gpkg",
         wkbMultiPolygon,
         "MULTIPOLYGON (((0 0, 2 0, 2 2, 0 2, 0 0)), "
         "((5 0, 7 0, 7 2, 5 2, 5 0)))"},
        {"collection.gpkg",
         wkbGeometryCollection,
         "GEOMETRYCOLLECTION (POINT (1 1), "
         "LINESTRING (0 0, 3 0), "
         "POLYGON ((4 0, 6 0, 6 2, 4 2, 4 0)))"}};

    for (const auto& [fileName, geometryType, wkt] : cases)
    {
        SCOPED_TRACE(fileName);
        auto dataset = VectorDataset::Open(MakeWktGeometryDataset(
            _directory.Path(), fileName, geometryType, wkt));
        Map map;
        const LayerId layerId = map.AddLayer(std::move(dataset));
        LayerDrawingOptions style;
        style.fillColor = {17, 31, 47};
        (void)map.AddCategory(layerId, "All", "1 = 1", style);

        const rendering::MapRenderScene mapScene =
            rendering::CreateMapRenderScene(map);
        ASSERT_EQ(mapScene.layers.size(), 1U);
        const rendering::VectorRenderScene& scene =
            *mapScene.layers.front().scene;
        ASSERT_EQ(scene.features.size(), 1U);
        ASSERT_EQ(scene.styles.size(), 2U);
        EXPECT_EQ(scene.styles[scene.features.front().styleIndex], style);
        EXPECT_LT(scene.features.front().styleIndex, scene.styles.size());
        if (geometryType == wkbMultiPolygon)
        {
            EXPECT_EQ(scene.features.front().polygons.count, 2U);
            EXPECT_EQ(scene.polygons.size(), 2U);
        }
        else
        {
            EXPECT_EQ(scene.features.front().points.count, 1U);
            EXPECT_EQ(scene.features.front().polylines.count, 1U);
            EXPECT_EQ(scene.features.front().polygons.count, 1U);
            EXPECT_EQ(scene.points.size(), 1U);
            EXPECT_EQ(scene.polylines.size(), 1U);
            EXPECT_EQ(scene.polygons.size(), 1U);
        }
    }
}

TEST_F(CategoryTest, SceneOmitsFeaturesWithoutGeometryWithoutLosingAlignment)
{
    VectorReadTestDriver driver;
    const std::shared_ptr<VectorDataset> dataset =
        VectorDataset::Open(VectorReadTestDriver::kPath);
    Map map;
    const LayerId layerId = map.AddLayer(dataset);
    LayerDrawingOptions style;
    style.fillColor = {101, 102, 103};
    (void)map.AddCategory(layerId, "Value", "VALUE = 0", style);

    const rendering::MapRenderScene mapScene =
        rendering::CreateMapRenderScene(map);
    ASSERT_EQ(mapScene.layers.size(), 1U);
    const rendering::VectorRenderScene& scene =
        *mapScene.layers.front().scene;
    EXPECT_EQ(scene.sourceFeatureCount, 3);
    ASSERT_EQ(scene.features.size(), 1U);
    ASSERT_EQ(scene.polygons.size(), 1U);
    ASSERT_EQ(scene.styles.size(), 2U);
    EXPECT_EQ(scene.styles[scene.features.front().styleIndex], style);
    EXPECT_EQ(scene.features.front().polygons.offset, 0U);
    EXPECT_EQ(scene.features.front().polygons.count, 1U);
}
