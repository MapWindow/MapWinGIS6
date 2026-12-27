// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileLayerTests.cpp
 * @brief Tests background tile delivery, visibility, and projection meshes.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <cpl_vsi.h>
#include <gdal.h>
#include <gdal_priv.h>

#include "TestData.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/map/MapView.h"
#include "mapwingis/tiles/TileLayer.h"
#include "mapwingis/vector/VectorDataset.h"

using namespace mwg;

namespace
{
    class MockHttpClient final : public TileHttpClient
    {
    public:
        [[nodiscard]] TileHttpResponse Get(
            const TileHttpRequest&,
            const TileCancellationToken&) override
        {
            ++calls;
            return {
                .statusCode = 200,
                .cacheControl = cacheControl,
                .etag = "\"test\"",
                .bytes = bytes};
        }

        std::atomic_int calls{0};
        std::vector<std::uint8_t> bytes;
        std::string cacheControl = "max-age=86400";
    };

    struct UpdateCounter final
    {
        std::atomic_int calls{0};
    };

    bool CountUpdate(void* const context) noexcept
    {
        static_cast<UpdateCounter*>(context)->calls.fetch_add(
            1, std::memory_order_relaxed);
        return true;
    }

    [[nodiscard]] std::vector<std::uint8_t> PngBytes()
    {
        GdalEnvironment::Initialize();
        static std::atomic_int sequence{0};
        const std::string path =
            "/vsimem/mwg-tile-layer-" + std::to_string(sequence++) + ".png";
        auto dataset = std::unique_ptr<GDALDataset>(
            GetGDALDriverManager()->GetDriverByName("MEM")->Create(
                "", 2, 2, 4, GDT_Byte, nullptr));
        EXPECT_NE(dataset, nullptr);
        if (!dataset)
        {
            return {};
        }
        const std::uint8_t red[]{200, 200, 200, 200};
        const std::uint8_t green[]{20, 20, 20, 20};
        const std::uint8_t blue[]{40, 40, 40, 40};
        const std::uint8_t alpha[]{255, 255, 255, 255};
        for (const auto& band : {
                 std::pair{1, red}, std::pair{2, green},
                 std::pair{3, blue}, std::pair{4, alpha}})
        {
            EXPECT_EQ(
                dataset->GetRasterBand(band.first)->RasterIO(
                    GF_Write,
                    0,
                    0,
                    2,
                    2,
                    const_cast<std::uint8_t*>(band.second),
                    2,
                    2,
                    GDT_Byte,
                    0,
                    0),
                CE_None);
        }
        auto copy = std::unique_ptr<GDALDataset>(
            GetGDALDriverManager()->GetDriverByName("PNG")->CreateCopy(
                path.c_str(), dataset.get(), FALSE, nullptr, nullptr, nullptr));
        EXPECT_NE(copy, nullptr);
        if (!copy)
        {
            return {};
        }
        copy->FlushCache();
        copy.reset();

        VSILFILE* const file = VSIFOpenL(path.c_str(), "rb");
        EXPECT_NE(file, nullptr);
        if (file == nullptr)
        {
            return {};
        }
        VSIStatBufL stat{};
        EXPECT_EQ(VSIStatL(path.c_str(), &stat), 0);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(stat.st_size));
        EXPECT_EQ(
            VSIFReadL(bytes.data(), 1, bytes.size(), file),
            bytes.size());
        VSIFCloseL(file);
        VSIUnlink(path.c_str());
        return bytes;
    }

    [[nodiscard]] bool WaitFor(
        const UpdateCounter& counter,
        const std::chrono::milliseconds timeout =
            std::chrono::milliseconds(5000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (counter.calls.load(std::memory_order_relaxed) == 0 &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        return counter.calls.load(std::memory_order_relaxed) > 0;
    }

    [[nodiscard]] bool WaitForCalls(
        const MockHttpClient& client,
        const int expected,
        const std::chrono::milliseconds timeout =
            std::chrono::milliseconds(5000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (client.calls.load(std::memory_order_relaxed) < expected &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        return client.calls.load(std::memory_order_relaxed) >= expected;
    }
}

TEST(TileLayerTest, RequestsAndPublishesDirectProjectionTiles)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    UpdateCounter updates;
    TileLayer layer(TileProvider::OpenStreetMap("TileLayerTests"), {}, client);
    layer.SetUpdateCallback(&CountUpdate, &updates);
    EXPECT_EQ(layer.Provider().Id(), "openstreetmap");
    EXPECT_EQ(
        layer.Provider().Attribution(),
        "\u00A9 OpenStreetMap contributors");
    EXPECT_EQ(
        layer.Provider().AttributionUrl(),
        "https://www.openstreetmap.org/copyright");
    EXPECT_FALSE(layer.SelectedMatrixLevel().has_value());

    Viewport viewport(256, 256);
    viewport.SetView({0.0, 0.0}, 156543.03392804097);
    const Projection mercator = Projection::FromEpsg(3857);
    const auto pending = layer.Scene(viewport, mercator);
    EXPECT_TRUE(pending->Empty());
    EXPECT_EQ(layer.SelectedMatrixLevel(), 0);
    ASSERT_TRUE(WaitFor(updates));
    EXPECT_GE(client->calls.load(), 1);

    const auto ready = layer.Scene(viewport, mercator);
    ASSERT_EQ(ready->tiles.size(), 1U);
    EXPECT_EQ(ready->tiles.front().mesh->vertices.size(), 4U);
    EXPECT_EQ(ready->tiles.front().mesh->indices.size(), 6U);
    EXPECT_EQ(ready->tiles.front().image->width, 2U);
    const auto repeated = layer.Scene(viewport, mercator);
    EXPECT_EQ(repeated->tiles.front().mesh, ready->tiles.front().mesh);
}

TEST(TileLayerTest, PlacesWrappedTilesOnTheVisibleSideOfTheWorld)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    UpdateCounter updates;
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"), {}, client);
    layer.SetUpdateCallback(&CountUpdate, &updates);

    constexpr double radius = 20'037'508.342789244;
    Viewport viewport(256, 256);
    viewport.SetView({radius - 500'000.0, 0.0}, 10'000.0);
    const Projection mercator = Projection::FromEpsg(3857);
    (void)layer.Scene(viewport, mercator);

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    auto scene = layer.Scene(viewport, mercator);
    while (scene->tiles.size() < 4U &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
        scene = layer.Scene(viewport, mercator);
    }
    ASSERT_GE(client->calls.load(), 4);
    ASSERT_GE(updates.calls.load(), 1);
    ASSERT_EQ(scene->tiles.size(), 4U);
    EXPECT_TRUE(std::any_of(
        scene->tiles.begin(), scene->tiles.end(),
        [radius](const rendering::TileRenderItem& tile)
        {
            return std::any_of(
                tile.mesh->vertices.begin(), tile.mesh->vertices.end(),
                [radius](const rendering::TileRenderVertex& vertex)
                {
                    return vertex.x > radius;
                });
        }));
}

TEST(TileLayerTest, BuildsAdaptiveMeshForReprojectedTiles)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    TileLayerOptions options;
    options.reprojectionErrorPixels = 0.1;
    UpdateCounter updates;
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"),
        options,
        client);
    layer.SetUpdateCallback(&CountUpdate, &updates);

    Viewport viewport(256, 256);
    viewport.SetView({0.0, 0.0}, 0.1);
    const Projection geographic = Projection::FromEpsg(4326);
    (void)layer.Scene(viewport, geographic);
    ASSERT_TRUE(WaitFor(updates));

    const auto ready = layer.Scene(viewport, geographic);
    ASSERT_FALSE(ready->tiles.empty());
    EXPECT_GT(ready->tiles.front().mesh->vertices.size(), 4U);
    EXPECT_EQ(ready->tiles.front().mesh->indices.size() % 3U, 0U);
}

TEST(TileLayerTest, HiddenLayerDoesNotRequestOrPublishTiles)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    TileLayer layer(TileProvider::OpenStreetMap("TileLayerTests"), {}, client);
    EXPECT_TRUE(layer.SetVisible(false));
    EXPECT_FALSE(layer.SetVisible(false));

    Viewport viewport(256, 256);
    viewport.SetView({0.0, 0.0}, 156543.03392804097);
    const auto scene = layer.Scene(viewport, Projection::FromEpsg(3857));
    EXPECT_TRUE(scene->Empty());
    EXPECT_EQ(client->calls.load(), 0);
    EXPECT_FALSE(layer.SelectedMatrixLevel().has_value());
    EXPECT_TRUE(layer.SetVisible(true));
}

TEST(TileLayerTest, MapViewReportsProviderAndReconfiguresCacheOptions)
{
    const test::TempDirectory directory;
    MapView view;
    const TileManagerOptions initial = view.GetTileCacheOptions();
    EXPECT_EQ(view.GetTileProvider().Id(), "openstreetmap");
    EXPECT_FALSE(view.GetSelectedTileMatrixLevel().has_value());

    const std::filesystem::path cachePath =
        directory.Path() / "map-view-tile-options.sqlite";
    EXPECT_TRUE(view.SetTileCacheConfiguration(
        initial.memoryCacheBytes / 2,
        initial.diskCacheBytes / 2,
        cachePath));
    EXPECT_FALSE(view.SetTileCacheConfiguration(
        initial.memoryCacheBytes / 2,
        initial.diskCacheBytes / 2,
        cachePath));
    EXPECT_EQ(
        view.GetTileCacheOptions().memoryCacheBytes,
        initial.memoryCacheBytes / 2);
    EXPECT_EQ(
        view.GetTileCacheOptions().diskCacheBytes,
        initial.diskCacheBytes / 2);
    EXPECT_EQ(view.GetTileCacheOptions().diskCachePath, cachePath);

    {
        TileDiskCache cache(cachePath, initial.diskCacheBytes / 2);
        const std::uint8_t bytes[]{1, 2, 3, 4};
        cache.Put(
            {"openstreetmap", {0, 0, 0}},
            bytes,
            TileCacheMetadata{.storedAt = 1, .expiresAt = 2});
        EXPECT_EQ(cache.EntryCount(), 1U);
    }
    view.ClearTileCache();
    TileDiskCache reopened(cachePath, initial.diskCacheBytes / 2);
    EXPECT_EQ(reopened.EntryCount(), 0U);
}

TEST(TileLayerTest, MapViewQueuesAndClearsDiagnostics)
{
    MapView view;
    view.LogDiagnostic("first message");
    view.LogDiagnostic("second message");

    const std::vector<std::string> first = view.DrainDiagnostics();
    EXPECT_EQ(
        first,
        (std::vector<std::string>{"first message", "second message"}));
    EXPECT_TRUE(view.DrainDiagnostics().empty());

    view.LogDiagnostic("discarded");
    view.ClearDiagnostics();
    EXPECT_TRUE(view.DrainDiagnostics().empty());
}

TEST(TileLayerTest, DoesNotRepeatUnchangedSceneDiagnostics)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    UpdateCounter updates;
    std::mutex diagnosticMutex;
    std::vector<std::string> diagnostics;
    TileLayerOptions options;
    options.manager.diagnosticCallback =
        [&diagnosticMutex, &diagnostics](const std::string_view message)
        {
            const std::lock_guard lock(diagnosticMutex);
            diagnostics.emplace_back(message);
        };
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"),
        options,
        client);
    layer.SetUpdateCallback(&CountUpdate, &updates);
    Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 10000.0);
    const Projection mercator = Projection::FromEpsg(3857);

    (void)layer.Scene(viewport, mercator);
    ASSERT_TRUE(WaitFor(updates));
    {
        const std::lock_guard lock(diagnosticMutex);
        diagnostics.clear();
    }

    (void)layer.Scene(viewport, mercator);

    const std::lock_guard lock(diagnosticMutex);
    EXPECT_TRUE(std::none_of(
        diagnostics.begin(), diagnostics.end(),
        [](const std::string& message)
        {
            return message.find("Tile scene:") == 0;
        }));
}

TEST(TileLayerTest, MapViewRebuildsActiveTileLayerAfterCacheChanges)
{
    const test::TempDirectory directory;
    const auto datasetPath = directory.Path() / "tile-view.geojson";
    {
        std::ofstream output(datasetPath);
        output <<
            R"({"type":"FeatureCollection","crs":{"type":"name","properties":
{"name":"urn:ogc:def:crs:OGC:1.3:CRS84"}},"features":[
{"type":"Feature","properties":{},"geometry":{"type":"Polygon","coordinates":
[[[0,0],[1,0],[1,1],[0,1],[0,0]]]}}]})";
    }

    UpdateCounter updates;
    auto httpClient = std::make_shared<MockHttpClient>();
    httpClient->bytes = PngBytes();
    MapView view(std::move(httpClient));
    view.SetProjection(Projection::FromEpsg(4326));
    (void)view.AddLayer(VectorDataset::Open(datasetPath));
    ASSERT_TRUE(view.Resize(256, 256));
    ASSERT_TRUE(view.FitToMap());
    view.EnableTileLayer();
    view.SetTileUpdateCallback(&CountUpdate, &updates);

    (void)view.Scene();
    ASSERT_TRUE(view.GetSelectedTileMatrixLevel().has_value());
    ASSERT_TRUE(view.Resize(0, 0));
    EXPECT_FALSE(view.GetSelectedTileMatrixLevel().has_value());
    ASSERT_TRUE(view.Resize(256, 256));
    ASSERT_TRUE(view.GetSelectedTileMatrixLevel().has_value());

    const TileManagerOptions initial = view.GetTileCacheOptions();
    EXPECT_TRUE(view.SetTileCacheConfiguration(
        initial.memoryCacheBytes / 2,
        initial.diskCacheBytes / 2,
        directory.Path() / "active-tiles.sqlite"));
    EXPECT_FALSE(view.GetSelectedTileMatrixLevel().has_value());
    EXPECT_TRUE(view.IsTileLayerVisible());

    (void)view.Scene();
    EXPECT_TRUE(view.GetSelectedTileMatrixLevel().has_value());
    EXPECT_TRUE(view.IsTileLayerVisible());
    EXPECT_TRUE(view.SetTileCacheConfiguration(
        initial.memoryCacheBytes,
        initial.diskCacheBytes,
        {}));
    EXPECT_FALSE(view.GetSelectedTileMatrixLevel().has_value());
    (void)view.Scene();
    EXPECT_TRUE(view.GetSelectedTileMatrixLevel().has_value());
    EXPECT_TRUE(view.IsTileLayerVisible());
}

TEST(TileLayerTest, RejectsInvalidReprojectionConfiguration)
{
    TileLayerOptions options;
    options.reprojectionErrorPixels = 0.0;
    EXPECT_THROW(
        TileLayer(
            TileProvider::OpenStreetMap("TileLayerTests"),
            options,
            std::make_shared<MockHttpClient>()),
        InvalidArgument);
}

TEST(TileLayerTest, RefinesWorldTileAtNonMidpointInteriorPositions)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    TileLayerOptions options;
    options.reprojectionErrorPixels = 0.5;
    UpdateCounter updates;
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"),
        options,
        client);
    layer.SetUpdateCallback(&CountUpdate, &updates);

    Viewport viewport(256, 100);
    viewport.SetView({0.0, 0.0}, 360.0 / 256.0);
    const Projection geographic = Projection::FromEpsg(4326);
    (void)layer.Scene(viewport, geographic);
    ASSERT_TRUE(WaitFor(updates));

    const auto ready = layer.Scene(viewport, geographic);
    ASSERT_FALSE(ready->tiles.empty());
    const auto& vertices = ready->tiles.front().mesh->vertices;
    const auto quarter = std::find_if(
        vertices.begin(),
        vertices.end(),
        [](const rendering::TileRenderVertex& vertex)
        {
            return std::abs(vertex.u - 0.25F) <
                       std::numeric_limits<float>::epsilon() &&
                   std::abs(vertex.v - 0.25F) <
                       std::numeric_limits<float>::epsilon();
        });
    ASSERT_NE(quarter, vertices.end());
    EXPECT_NEAR(quarter->y, 66.51326044311186, 0.01);
}

TEST(TileLayerTest, RestrictsSelectedMatrixLevelToZoomRange)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    TileLayerOptions options;
    options.minimumLevel = 2;
    options.maximumLevel = 4;
    UpdateCounter updates;
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"),
        options,
        client);
    layer.SetUpdateCallback(&CountUpdate, &updates);

    // A resolution far coarser than level 2 still selects level 2.
    Viewport coarseViewport(256, 256);
    coarseViewport.SetView({0.0, 0.0}, 156543.03392804097 * 64.0);
    (void)layer.Scene(coarseViewport, Projection::FromEpsg(3857));
    EXPECT_EQ(layer.SelectedMatrixLevel(), 2);

    // A resolution far finer than level 4 selects level 4, not 19.
    Viewport fineViewport(256, 256);
    fineViewport.SetView({0.0, 0.0}, 1.0);
    (void)layer.Scene(fineViewport, Projection::FromEpsg(3857));
    EXPECT_EQ(layer.SelectedMatrixLevel(), 4);
}

TEST(TileLayerTest, RejectsInvertedZoomRange)
{
    TileLayerOptions options;
    options.minimumLevel = 5;
    options.maximumLevel = 3;
    EXPECT_THROW(
        TileLayer(
            TileProvider::OpenStreetMap("TileLayerTests"),
            options,
            std::make_shared<MockHttpClient>()),
        InvalidArgument);
}

TEST(TileLayerTest, MapViewRegistersAndSwitchesTileProviders)
{
    MapView view;
    EXPECT_EQ(view.TileProviderCount(), 1U);
    ASSERT_TRUE(view.TileProviderId(0).has_value());
    EXPECT_EQ(*view.TileProviderId(0), "openstreetmap");
    EXPECT_FALSE(view.TileProviderId(1).has_value());

    const TileProvider custom = TileProvider::WebMercator(
        "custom", "Custom", "https://tiles.example.test/{z}/{x}/{y}.png",
        "MapWinGIS6.Tests/1.0", "Custom attribution", "",
        TileAddressingScheme::Tms, 0, 15);
    EXPECT_TRUE(view.RegisterTileProvider(custom));
    EXPECT_FALSE(view.RegisterTileProvider(custom));
    EXPECT_EQ(view.TileProviderCount(), 2U);

    EXPECT_FALSE(view.SetTileProvider("missing"));
    EXPECT_EQ(view.GetTileProvider().Id(), "openstreetmap");
    EXPECT_TRUE(view.SetTileProvider("openstreetmap"));
    EXPECT_TRUE(view.SetTileProvider("custom"));
    EXPECT_EQ(view.GetTileProvider().Id(), "custom");
    EXPECT_EQ(view.GetTileProvider().AddressingScheme(), TileAddressingScheme::Tms);
    EXPECT_EQ(view.GetTileProvider().Attribution(), "Custom attribution");
}

TEST(TileLayerTest, PreservesMapViewZoomBoundsAcrossProviderChanges)
{
    MapView view;
    EXPECT_TRUE(view.SetTileZoomRange(25, 30));
    EXPECT_EQ(view.GetTileLayerOptions().minimumLevel, 25);
    EXPECT_EQ(view.GetTileLayerOptions().maximumLevel, 30);
    const std::shared_ptr<TileMemoryCache> memoryCache =
        view.GetTileCacheOptions().memoryCache;

    const double radius = 20'037'508.342789244;
    const TileProvider custom(
        "custom", "Custom", "https://tiles.example.test/{z}/{x}/{y}.png",
        "MapWinGIS6.Tests/1.0", "", "", 3857,
        TileAddressingScheme::Xyz,
        {{3, 256, 256, 8, 8, {-radius, -radius, radius, radius}},
         {7, 256, 256, 128, 128, {-radius, -radius, radius, radius}}});
    ASSERT_TRUE(view.RegisterTileProvider(custom));
    ASSERT_TRUE(view.SetTileProvider("custom"));
    EXPECT_EQ(view.GetTileLayerOptions().minimumLevel, 25);
    EXPECT_EQ(view.GetTileLayerOptions().maximumLevel, 30);
    EXPECT_EQ(view.GetTileCacheOptions().memoryCache, memoryCache);

    EXPECT_TRUE(view.SetTileZoomRange(4, 5));
    EXPECT_EQ(view.GetTileLayerOptions().minimumLevel, 4);
    EXPECT_EQ(view.GetTileLayerOptions().maximumLevel, 5);
}

TEST(TileLayerTest, MapViewAppliesZoomRangeAndResetsTileLayer)
{
    const test::TempDirectory directory;
    const auto datasetPath = directory.Path() / "zoom-range.geojson";
    {
        std::ofstream output(datasetPath);
        output <<
            R"({"type":"FeatureCollection","crs":{"type":"name","properties":
{"name":"urn:ogc:def:crs:OGC:1.3:CRS84"}},"features":[
{"type":"Feature","properties":{},"geometry":{"type":"Polygon","coordinates":
[[[-180,-85],[180,-85],[180,85],[-180,85],[-180,-85]]]}}]})";
    }

    UpdateCounter updates;
    auto httpClient = std::make_shared<MockHttpClient>();
    httpClient->bytes = PngBytes();
    MapView view(std::move(httpClient));
    view.SetTileCacheConfiguration(
        view.GetTileCacheOptions().memoryCacheBytes,
        view.GetTileCacheOptions().diskCacheBytes,
        directory.Path() / "zoom-range.sqlite");
    view.SetProjection(Projection::FromEpsg(4326));
    (void)view.AddLayer(VectorDataset::Open(datasetPath));
    ASSERT_TRUE(view.Resize(256, 256));
    ASSERT_TRUE(view.FitToMap());
    view.EnableTileLayer();
    view.SetTileUpdateCallback(&CountUpdate, &updates);

    EXPECT_TRUE(view.SetTileZoomRange(3, 5));
    EXPECT_FALSE(view.SetTileZoomRange(3, 5));
    ASSERT_TRUE(view.GetTileLayerOptions().minimumLevel.has_value());
    EXPECT_EQ(*view.GetTileLayerOptions().minimumLevel, 3);

    (void)view.Scene();
    ASSERT_TRUE(WaitFor(updates));
    ASSERT_TRUE(view.GetSelectedTileMatrixLevel().has_value());
    EXPECT_EQ(*view.GetSelectedTileMatrixLevel(), 3);

    // Changing the range discards the active layer and reselects a level.
    EXPECT_TRUE(view.SetTileZoomRange(6, 8));
    EXPECT_FALSE(view.GetSelectedTileMatrixLevel().has_value());
    (void)view.Scene();
    ASSERT_TRUE(view.GetSelectedTileMatrixLevel().has_value());
    EXPECT_EQ(*view.GetSelectedTileMatrixLevel(), 6);

    EXPECT_THROW(view.SetTileZoomRange(8, 6), InvalidArgument);
    EXPECT_TRUE(view.SetTileZoomRange({}, {}));
    EXPECT_FALSE(view.GetTileLayerOptions().minimumLevel.has_value());
}

TEST(TileLayerTest, DoesNotRetainNoStoreImageAfterViewportChange)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    client->cacheControl = "no-store";
    ASSERT_FALSE(client->bytes.empty());
    UpdateCounter updates;
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"), {}, client);
    layer.SetUpdateCallback(&CountUpdate, &updates);

    Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    (void)layer.Scene(viewport, Projection::FromEpsg(3857));
    ASSERT_TRUE(WaitForCalls(*client, 4));
    ASSERT_FALSE(layer.Scene(
        viewport, Projection::FromEpsg(3857))->tiles.empty());
    const int initialCalls = client->calls.load();
    (void)layer.Scene(viewport, Projection::FromEpsg(3857));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(client->calls.load(), initialCalls);

    viewport.SetView({1000000.0, 1000000.0}, 1.0);
    EXPECT_TRUE(layer.Scene(
        viewport, Projection::FromEpsg(3857))->Empty());
    ASSERT_TRUE(WaitForCalls(*client, initialCalls + 1));
    const int movedCalls = client->calls.load();

    viewport.SetView({0.0, 0.0}, 1.0);
    EXPECT_TRUE(layer.Scene(
        viewport, Projection::FromEpsg(3857))->Empty());
    ASSERT_TRUE(WaitForCalls(*client, movedCalls + 1));
}
