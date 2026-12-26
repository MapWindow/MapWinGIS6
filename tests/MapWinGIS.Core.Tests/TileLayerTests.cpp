// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileLayerTests.cpp
 * @brief Tests background tile delivery, visibility, and projection meshes.
 */
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <cpl_vsi.h>
#include <gdal.h>
#include <gdal_priv.h>

#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/tiles/TileLayer.h"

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
                .cacheControl = "max-age=86400",
                .etag = "\"test\"",
                .bytes = bytes};
        }

        std::atomic_int calls{0};
        std::vector<std::uint8_t> bytes;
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
}

TEST(TileLayerTest, RequestsAndPublishesDirectProjectionTiles)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    TileLayer layer(TileProvider::OpenStreetMap("TileLayerTests"), {}, client);
    UpdateCounter updates;
    layer.SetUpdateCallback(&CountUpdate, &updates);

    Viewport viewport(256, 256);
    viewport.SetView({0.0, 0.0}, 156543.03392804097);
    const Projection mercator = Projection::FromEpsg(3857);
    const auto pending = layer.Scene(viewport, mercator);
    EXPECT_TRUE(pending->Empty());
    ASSERT_TRUE(WaitFor(updates));
    EXPECT_GE(client->calls.load(), 1);

    const auto ready = layer.Scene(viewport, mercator);
    ASSERT_EQ(ready->tiles.size(), 1U);
    EXPECT_EQ(ready->tiles.front().mesh.vertices.size(), 4U);
    EXPECT_EQ(ready->tiles.front().mesh.indices.size(), 6U);
    EXPECT_EQ(ready->tiles.front().image->width, 2U);
}

TEST(TileLayerTest, BuildsAdaptiveMeshForReprojectedTiles)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    ASSERT_FALSE(client->bytes.empty());
    TileLayerOptions options;
    options.reprojectionErrorPixels = 0.1;
    TileLayer layer(
        TileProvider::OpenStreetMap("TileLayerTests"),
        options,
        client);
    UpdateCounter updates;
    layer.SetUpdateCallback(&CountUpdate, &updates);

    Viewport viewport(256, 256);
    viewport.SetView({0.0, 0.0}, 0.1);
    const Projection geographic = Projection::FromEpsg(4326);
    (void)layer.Scene(viewport, geographic);
    ASSERT_TRUE(WaitFor(updates));

    const auto ready = layer.Scene(viewport, geographic);
    ASSERT_FALSE(ready->tiles.empty());
    EXPECT_GT(ready->tiles.front().mesh.vertices.size(), 4U);
    EXPECT_EQ(ready->tiles.front().mesh.indices.size() % 3U, 0U);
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
    EXPECT_TRUE(layer.SetVisible(true));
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
