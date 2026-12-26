// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileProviderTests.cpp
 * @brief Tests provider validation, slippy-map coordinates, extents, zoom
 *        selection, visible ranges, and XYZ/TMS URL addressing.
 */
#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "mapwingis/core/Error.h"
#include "mapwingis/tiles/TileProvider.h"

using namespace mwg;

TEST(TileProvider, OpenStreetMapUsesTheStandardXyzMatrix)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");

    EXPECT_EQ(provider.Id(), "openstreetmap");
    EXPECT_EQ(provider.ProjectionEpsg(), 3857);
    EXPECT_EQ(provider.AddressingScheme(), TileAddressingScheme::Xyz);
    EXPECT_EQ(provider.Matrices().size(), 20u);
    EXPECT_EQ(provider.AttributionUrl(), "https://www.openstreetmap.org/copyright");

    const auto levelZero = provider.Matrix(0);
    ASSERT_TRUE(levelZero.has_value());
    EXPECT_EQ(levelZero->columnCount, 1);
    EXPECT_EQ(levelZero->rowCount, 1);
    EXPECT_NEAR(levelZero->extent.xMin, -20037508.342789244, 0.001);
    EXPECT_NEAR(levelZero->extent.xMax, 20037508.342789244, 0.001);
}

TEST(TileProvider, MapsWorldCenterAndBoundariesToTopOriginRows)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");

    const auto center = provider.CoordinateAt(2, 0.0, 0.0);
    ASSERT_TRUE(center.has_value());
    EXPECT_EQ(*center, (TileCoordinate{2, 2, 2}));

    const auto topLeft = provider.CoordinateAt(2, -20037508.342789244, 20037508.342789244);
    ASSERT_TRUE(topLeft.has_value());
    EXPECT_EQ(*topLeft, (TileCoordinate{2, 0, 0}));

    const auto bottomRight = provider.CoordinateAt(2, 20037508.342789244, -20037508.342789244);
    ASSERT_TRUE(bottomRight.has_value());
    EXPECT_EQ(*bottomRight, (TileCoordinate{2, 3, 3}));
}

TEST(TileProvider, RejectsCoordinatesOutsideTheMatrix)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");

    EXPECT_FALSE(provider.CoordinateAt(4, -20040000.0, 0.0).has_value());
    EXPECT_FALSE(provider.CoordinateAt(4, 0.0, std::numeric_limits<double>::infinity()).has_value());
    EXPECT_FALSE(provider.Matrix(-1).has_value());
    EXPECT_FALSE(provider.TileExtent({2, 4, 0}).has_value());
}

TEST(TileProvider, ComputesTileExtentInMapCoordinates)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");

    const auto extent = provider.TileExtent({1, 0, 0});
    ASSERT_TRUE(extent.has_value());
    EXPECT_NEAR(extent->xMin, -20037508.342789244, 0.001);
    EXPECT_NEAR(extent->xMax, 0.0, 0.001);
    EXPECT_NEAR(extent->yMin, 0.0, 0.001);
    EXPECT_NEAR(extent->yMax, 20037508.342789244, 0.001);
}

TEST(TileProvider, ConvertsLongitudeLatitudeWithWebMercatorLatitudeClamping)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");

    const auto equator = provider.LonLatToMap(0.0, 0.0);
    ASSERT_TRUE(equator.has_value());
    EXPECT_NEAR(equator->x, 0.0, 1e-9);
    EXPECT_NEAR(equator->y, 0.0, 1e-9);

    const auto clamped = provider.LonLatToMap(0.0, 90.0);
    const auto limit = provider.LonLatToMap(0.0, 85.0511287798066);
    ASSERT_TRUE(clamped.has_value());
    ASSERT_TRUE(limit.has_value());
    EXPECT_NEAR(clamped->y, limit->y, 1e-9);

    const auto coordinate =
        provider.CoordinateFromLonLat(1, -90.0, 0.0);
    ASSERT_TRUE(coordinate.has_value());
    EXPECT_EQ(*coordinate, (TileCoordinate{1, 0, 1}));
    EXPECT_TRUE(
        provider.CoordinateFromLonLat(19, 180.0, 90.0).has_value());
}

TEST(TileProvider, FindsVisibleCoordinatesAcrossTileBoundaries)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");

    const auto tiles = provider.VisibleCoordinates(
        2, {-10000000.0, -10000000.0, 10000000.0, 10000000.0});
    ASSERT_EQ(tiles.size(), 4u);
    EXPECT_EQ(tiles[0], (TileCoordinate{2, 1, 1}));
    EXPECT_EQ(tiles[1], (TileCoordinate{2, 2, 1}));
    EXPECT_EQ(tiles[2], (TileCoordinate{2, 1, 2}));
    EXPECT_EQ(tiles[3], (TileCoordinate{2, 2, 2}));
}

TEST(TileProvider, DoesNotIncludeTilesBeyondExactVisibleExtentEdges)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");
    const auto extent = provider.TileExtent({4, 7, 6});
    ASSERT_TRUE(extent.has_value());

    const auto tiles = provider.VisibleCoordinates(4, *extent);

    ASSERT_EQ(tiles.size(), 1u)
        << "range=" << tiles.front().column << "," << tiles.front().row
        << " to " << tiles.back().column << "," << tiles.back().row;
    EXPECT_EQ(tiles[0], (TileCoordinate{4, 7, 6}));

    const auto rightEdge = provider.TileExtent({5, 31, 0});
    ASSERT_TRUE(rightEdge.has_value());
    const auto rightEdgeTiles =
        provider.VisibleCoordinates(5, *rightEdge);
    ASSERT_EQ(rightEdgeTiles.size(), 1u)
        << "range=" << rightEdgeTiles.front().column
        << "," << rightEdgeTiles.front().row
        << " to " << rightEdgeTiles.back().column
        << "," << rightEdgeTiles.back().row;
    EXPECT_EQ(
        rightEdgeTiles[0], (TileCoordinate{5, 31, 0}));
}

TEST(TileProvider, RejectsExcessivelyLargeVisibleRanges)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");
    const auto matrix = provider.Matrix(19);
    ASSERT_TRUE(matrix.has_value());

    EXPECT_THROW(
        (void)provider.VisibleCoordinates(19, matrix->extent),
        InvalidArgument);
}

TEST(TileProvider, SelectsTheNearestNonOversampledMatrix)
{
    const TileProvider provider =
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0");
    const auto levelZero = provider.Matrix(0);
    ASSERT_TRUE(levelZero.has_value());
    const double levelZeroResolution = levelZero->extent.Width() / 256.0;

    EXPECT_EQ(provider.BestMatrixLevel(levelZeroResolution), 0);
    EXPECT_EQ(provider.BestMatrixLevel(levelZeroResolution / 2.0), 1);
    EXPECT_EQ(provider.BestMatrixLevel(levelZeroResolution * 10.0), 0);
    EXPECT_FALSE(provider.BestMatrixLevel(0.0).has_value());
}

TEST(TileProvider, SelectsResolutionFromNonconsecutiveMatrixLevels)
{
    const TileProvider provider(
        "custom", "Custom", "https://example.test/{z}/{x}/{y}.png",
        "Tests/1.0", "", "", 3857, TileAddressingScheme::Xyz,
        {
            {11, 256, 256, 16, 16, {-1024.0, -1024.0, 1024.0, 1024.0}},
            {3, 256, 256, 2, 2, {-1024.0, -1024.0, 1024.0, 1024.0}},
            {7, 256, 256, 8, 8, {-1024.0, -1024.0, 1024.0, 1024.0}},
        });

    EXPECT_EQ(provider.BestMatrixLevel(2.0), 3);
    EXPECT_EQ(provider.BestMatrixLevel(0.75), 7);
    EXPECT_EQ(provider.BestMatrixLevel(10.0), 3);
}

TEST(TileProvider, ConvertsTopOriginRowsOnlyForTmsUrls)
{
    const std::vector<TileMatrix> matrices{
        {0, 256, 256, 2, 2, {-2.0, -2.0, 2.0, 2.0}}};
    TileProvider xyz(
        "xyz", "XYZ", "https://example.test/{z}/{x}/{y}.png",
        "Tests/1.0", "", "", 3857, TileAddressingScheme::Xyz, matrices);
    TileProvider tms(
        "tms", "TMS", "https://example.test/{z}/{x}/{y}.png",
        "Tests/1.0", "", "", 3857, TileAddressingScheme::Tms, matrices);

    EXPECT_EQ(xyz.BuildUrl({0, 1, 0}), "https://example.test/0/1/0.png");
    EXPECT_EQ(tms.BuildUrl({0, 1, 0}), "https://example.test/0/1/1.png");
}

TEST(TileProvider, RejectsInvalidConfiguration)
{
    EXPECT_THROW(
        (void)TileProvider::OpenStreetMap(""),
        InvalidArgument);
    EXPECT_THROW(
        (void)TileProvider(
            "bad", "Bad", "https://example.test/{z}/{x}/{y}.png",
            "Tests/1.0", "", "", 3857, TileAddressingScheme::Xyz,
            {{0, 0, 256, 1, 1, {0.0, 0.0, 1.0, 1.0}}}),
        InvalidArgument);
}
