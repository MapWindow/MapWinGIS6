// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorLayerRendererTests.cpp
 * @brief Tests OpenGL rendering and the GDI fallback for vector scenes.
 *
 * Also verifies that multi-layer scenes are drawn through one shared
 * viewport and that background mesh states transition without publishing
 * stale or cancelled scenes.
 */
#include <Windows.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "OpenGlVectorLayerRenderer.h"
#include "PanBlit.h"
#include "OpenGlVectorLayerRendererTestAccess.h"
#include "VectorLayerRenderer.h"
#include "VectorSceneStyles.h"
#include "ViewTransform.h"

#include "mapwingis/core/Error.h"
#include "mapwingis/diagnostics/PerformanceDiagnostics.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/rendering/PolygonTriangulation.h"

namespace
{
    bool CountFailedWake(void* const context) noexcept
    {
        auto* const calls = static_cast<std::atomic_size_t*>(context);
        return calls->fetch_add(
            1, std::memory_order_relaxed) != 0;
    }

    struct ControlledWake final
    {
        std::atomic_size_t attempts{0};
        std::atomic_bool succeeds{false};
    };

    bool PostControlledWake(void* const context) noexcept
    {
        auto* const wake = static_cast<ControlledWake*>(context);
        wake->attempts.fetch_add(1, std::memory_order_relaxed);
        return wake->succeeds.load(std::memory_order_relaxed);
    }

    class BitmapSurface final
    {
    public:
        BitmapSurface(const int width, const int height) noexcept
        {
            _screen = GetDC(nullptr);
            if (_screen == nullptr)
            {
                return;
            }

            _memory = CreateCompatibleDC(_screen);
            if (_memory == nullptr)
            {
                return;
            }

            _bitmap = CreateCompatibleBitmap(_screen, width, height);
            if (_bitmap == nullptr)
            {
                return;
            }

            _previous = SelectObject(_memory, _bitmap);
        }

        ~BitmapSurface()
        {
            if (_previous != nullptr && _previous != HGDI_ERROR)
            {
                SelectObject(_memory, _previous);
            }
            if (_bitmap != nullptr)
            {
                DeleteObject(_bitmap);
            }
            if (_memory != nullptr)
            {
                DeleteDC(_memory);
            }
            if (_screen != nullptr)
            {
                ReleaseDC(nullptr, _screen);
            }
        }

        BitmapSurface(const BitmapSurface&) = delete;
        BitmapSurface& operator=(const BitmapSurface&) = delete;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _memory != nullptr &&
                _bitmap != nullptr &&
                _previous != nullptr &&
                _previous != HGDI_ERROR;
        }

        [[nodiscard]] HDC Get() const noexcept { return _memory; }

    private:
        HDC _screen{};
        HDC _memory{};
        HBITMAP _bitmap{};
        HGDIOBJ _previous{};
    };

    constexpr double kPadding = 12.0;
    constexpr COLORREF kFill = RGB(61, 122, 169);
    constexpr COLORREF kOutline = RGB(24, 58, 82);

    /// One polygon layer: a closed axis-aligned rectangle.
    [[nodiscard]] mwg::rendering::VectorRenderScene MakeRectangleLayer(const mwg::Extent& rectangle)
    {
        return {
            rectangle,
            1,
            0,
            {{{{rectangle.xMin, rectangle.yMin},
               {rectangle.xMax, rectangle.yMin},
               {rectangle.xMax, rectangle.yMax},
               {rectangle.xMin, rectangle.yMax},
               {rectangle.xMin, rectangle.yMin}}}}};
    }

    [[nodiscard]] mwg::rendering::VectorRenderScene MakeMultipartPolylineLayer()
    {
        mwg::rendering::VectorRenderScene layer;
        layer.extent = {0.0, 0.0, 10.0, 10.0};
        layer.sourceFeatureCount = 1;
        const std::vector<mwg::rendering::Point> coordinates{
            {1.0, 2.0}, {9.0, 2.0},
            {2.0, 3.0}, {2.0, 9.0},
            {4.0, 4.0}, {6.0, 6.0}, {9.0, 3.0},
            {6.0, 8.0}, {9.0, 8.0}};
        const std::vector<std::size_t> partEnds{2, 4, 7, 9};
        layer.polylines.AppendParts(coordinates, partEnds);
        return layer;
    }

    /// Triangulates every polygon of a layer scene, mirroring how Core
    /// prepares meshes when the scene is created. Polygons that cannot be
    /// triangulated keep a null mesh so fallback behavior stays testable.
    void TriangulateScene(mwg::rendering::VectorRenderScene& scene)
    {
        scene.fillMeshes.clear();
        scene.fillMeshes.reserve(scene.polygons.size());
        for (std::size_t index = 0; index < scene.polygons.size(); ++index)
        {
            std::optional<mwg::rendering::TriangleMesh> mesh;
            try
            {
                mesh = mwg::rendering::TriangulatePolygon(scene.polygons[index]);
            }
            catch (const mwg::CoreError&)
            {
            }
            scene.fillMeshes.push_back(std::move(mesh));
        }
    }

    /// Wraps a layer scene in the shared immutable form held by map scenes.
    [[nodiscard]] std::shared_ptr<const mwg::rendering::VectorRenderScene> Share(
        mwg::rendering::VectorRenderScene scene)
    {
        return std::make_shared<const mwg::rendering::VectorRenderScene>(std::move(scene));
    }

    /// Gives a test fixture a private, editable copy of a layer's geometry;
    /// map scenes otherwise share it immutably.
    [[nodiscard]] mwg::rendering::VectorRenderScene& Edit(mwg::rendering::LayerRenderScene& layer)
    {
        auto copy = std::make_shared<mwg::rendering::VectorRenderScene>(*layer.scene);
        mwg::rendering::VectorRenderScene& editable = *copy;
        layer.scene = std::move(copy);
        return editable;
    }

    /// A map scene with these layers, bottom first, with identities 1, 2, ...
    /// Every polygon gets its Core triangulation mesh.
    [[nodiscard]] mwg::rendering::MapRenderScene MakeMapScene(
        std::vector<mwg::rendering::VectorRenderScene> layers)
    {
        mwg::rendering::MapRenderScene scene;
        std::uint64_t id = 0;
        for (mwg::rendering::VectorRenderScene& layer : layers)
        {
            TriangulateScene(layer);
            scene.layers.push_back({mwg::LayerId{++id}, Share(std::move(layer))});
        }
        return scene;
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakePolylineScene()
    {
        return MakeMapScene({MakeMultipartPolylineLayer()});
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakeTileScene(
        const unsigned char alpha = 255)
    {
        auto image = std::make_shared<mwg::TileImage>();
        image->width = 2;
        image->height = 2;
        image->rgba = {
            200, 20, 40, alpha,
            200, 20, 40, alpha,
            200, 20, 40, alpha,
            200, 20, 40, alpha};
        auto tiles = std::make_shared<mwg::rendering::TileRenderScene>();
        tiles->tiles.push_back(
            {
                {"test", {0, 0, 0}},
                image,
                std::make_shared<const mwg::rendering::TileRenderMesh>(
                    mwg::rendering::TileRenderMesh{
                    {
                        {-32.0, 32.0, 0.0F, 0.0F},
                        {32.0, 32.0, 1.0F, 0.0F},
                        {-32.0, -32.0, 0.0F, 1.0F},
                        {32.0, -32.0, 1.0F, 1.0F}},
                    {0, 2, 1, 1, 2, 3}})});
        mwg::rendering::MapRenderScene scene;
        scene.backgroundTiles = std::move(tiles);
        return scene;
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakeNonUniformTileScene()
    {
        auto scene = MakeTileScene();
        auto image = std::make_shared<mwg::TileImage>();
        image->width = 2;
        image->height = 2;
        image->rgba = {
            200, 20, 40, 255,
            20, 180, 40, 255,
            20, 40, 180, 255,
            180, 140, 20, 255};
        auto tiles =
            std::make_shared<mwg::rendering::TileRenderScene>(
                *scene.backgroundTiles);
        tiles->tiles.front().image = std::move(image);
        scene.backgroundTiles = std::move(tiles);
        return scene;
    }

    [[nodiscard]] mwg::rendering::VectorRenderScene MakePointLayer(
        std::vector<mwg::rendering::Point> points)
    {
        mwg::rendering::VectorRenderScene layer;
        layer.extent = {0.0, 0.0, 10.0, 10.0};
        layer.sourceFeatureCount = 1;
        layer.points = std::move(points);
        return layer;
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakePointScene()
    {
        return MakeMapScene({MakePointLayer({
            {2.0, 2.0},
            {5.0, 5.0},
            {8.0, 8.0}})});
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakeCategorizedScene()
    {
        mwg::rendering::VectorRenderScene layer;
        layer.extent = {0.0, 0.0, 10.0, 10.0};
        layer.sourceFeatureCount = 2;
        layer.polygons = {
            {{{1.0, 1.0}, {3.0, 1.0}, {3.0, 3.0},
              {1.0, 3.0}, {1.0, 1.0}}},
            {{{7.0, 1.0}, {9.0, 1.0}, {9.0, 3.0},
              {7.0, 3.0}, {7.0, 1.0}}}};
        const std::vector<mwg::rendering::Point> lineCoordinates{
            {1.0, 5.0}, {3.0, 5.0},
            {7.0, 5.0}, {9.0, 5.0}};
        const std::vector<std::size_t> partEnds{2, 4};
        layer.polylines.AppendParts(lineCoordinates, partEnds);
        layer.points = {
            {2.0, 8.0}, {2.0, 8.0},
            {8.0, 8.0}, {8.0, 8.0}};

        mwg::LayerDrawingOptions firstStyle;
        firstStyle.fillColor = {220, 30, 40};
        firstStyle.outlineColor = {220, 30, 40};
        firstStyle.outlineVisible = false;
        firstStyle.lineWidth = 3;
        firstStyle.pointDiameter = 8;
        firstStyle.pointOutlineWidth = 0;
        mwg::LayerDrawingOptions secondStyle = firstStyle;
        secondStyle.fillColor = {20, 180, 70};
        secondStyle.fillTransparency = 128;
        secondStyle.outlineColor = {20, 180, 70};
        secondStyle.outlineTransparency = 96;
        layer.styles = {firstStyle, secondStyle};
        layer.features = {
            {{0, 2}, {0, 1}, {0, 1}, 0, true},
            {{2, 2}, {1, 1}, {1, 1}, 1, false}};
        return MakeMapScene({std::move(layer)});
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakeDisjointCategorizedScene()
    {
        mwg::rendering::VectorRenderScene layer =
            MakeRectangleLayer({1.0, 1.0, 3.0, 3.0});
        layer.sourceFeatureCount = 2;
        const std::vector<mwg::rendering::Point> lineCoordinates{
            {7.0, 5.0}, {9.0, 5.0}};
        const std::vector<std::size_t> partEnds{2};
        layer.polylines.AppendParts(lineCoordinates, partEnds);
        layer.points = {{2.0, 8.0}};

        mwg::LayerDrawingOptions firstStyle;
        firstStyle.fillColor = {220, 30, 40};
        firstStyle.outlineColor = {220, 30, 40};
        firstStyle.outlineVisible = false;
        firstStyle.pointDiameter = 8;
        firstStyle.pointOutlineWidth = 0;
        mwg::LayerDrawingOptions secondStyle = firstStyle;
        secondStyle.outlineColor = {20, 180, 70};
        secondStyle.lineWidth = 3;
        layer.styles = {firstStyle, secondStyle};
        layer.features = {
            {{0, 1}, {0, 0}, {0, 1}, 0, true},
            {{1, 0}, {0, 1}, {1, 0}, 1, false}};
        return MakeMapScene({std::move(layer)});
    }

    [[nodiscard]] mwg::rendering::MapRenderScene MakeConvexPolygonScene()
    {
        return MakeMapScene({MakeRectangleLayer({1.0, 1.0, 9.0, 9.0})});
    }

    /// A collinear polygon that both earcut and the GEOS fallback reject,
    /// used to force a cached triangulation failure.
    [[nodiscard]] mwg::rendering::VectorRenderScene MakeFailingPolygonLayer()
    {
        return {
            mwg::Extent{-3.0, -3.0, 3.0, 3.0},
            1,
            0,
            {{{{0.0, 0.0}, {1.0, 0.0}, {2.0, 0.0},
               {0.0, 0.0}}}}};
    }

    /// Rebuilds the single-polygon fixture with one additional interior ring.
    void AddInteriorRing(mwg::rendering::MapRenderScene& scene, mwg::rendering::Ring ring)
    {
        auto& buffer = Edit(scene.layers.front()).polygons;
        const auto view = buffer.front();
        mwg::rendering::Polygon polygon;
        for (std::size_t index = 0; index < view.size(); ++index)
        {
            const auto points = view[index];
            polygon.emplace_back(points.begin(), points.end());
        }
        polygon.push_back(std::move(ring));
        buffer = {polygon};
    }

    /// A viewport of the bounds' size fitted to extent, as the control does.
    [[nodiscard]] mwg::Viewport FitViewport(const RECT& bounds, const mwg::Extent& extent)
    {
        mwg::Viewport viewport(bounds.right - bounds.left, bounds.bottom - bounds.top);
        EXPECT_TRUE(viewport.FitExtent(extent, kPadding));
        return viewport;
    }

    [[nodiscard]] mwg::Viewport FitViewport(const RECT& bounds)
    {
        return FitViewport(bounds, mwg::Extent{0.0, 0.0, 10.0, 10.0});
    }

    /// Color of the pixel that contains a map point.
    [[nodiscard]] COLORREF MapPixel(
        const HDC surface,
        const mwg::Viewport& viewport,
        const double x,
        const double y)
    {
        const auto screen = viewport.MapToScreen({x, y});
        const auto pixel = screen.has_value() ? mwg::ToPixel(*screen) : std::nullopt;
        EXPECT_TRUE(pixel.has_value()) << "map point (" << x << ", " << y << ")";
        return pixel.has_value() ? GetPixel(surface, pixel->x, pixel->y) : CLR_INVALID;
    }

    void ExpectColorNear(
        const COLORREF actual,
        const COLORREF expected,
        const int tolerance = 2)
    {
        EXPECT_NEAR(GetRValue(actual), GetRValue(expected), tolerance);
        EXPECT_NEAR(GetGValue(actual), GetGValue(expected), tolerance);
        EXPECT_NEAR(GetBValue(actual), GetBValue(expected), tolerance);
    }

    [[nodiscard]] COLORREF BlendOver(
        const COLORREF foreground,
        const COLORREF background,
        const std::uint8_t transparency) noexcept
    {
        const int opacity = 255 - transparency;
        const auto component = [opacity](
                                   const int foregroundComponent,
                                   const int backgroundComponent)
        {
            return foregroundComponent * opacity / 255 +
                backgroundComponent * (255 - opacity) / 255;
        };
        return RGB(
            component(GetRValue(foreground), GetRValue(background)),
            component(GetGValue(foreground), GetGValue(background)),
            component(GetBValue(foreground), GetBValue(background)));
    }

    /// Two layers with different extents and a gap between them.
    [[nodiscard]] mwg::rendering::MapRenderScene MakeTwoLayerScene()
    {
        return MakeMapScene({
            MakeRectangleLayer({0.0, 0.0, 2.0, 2.0}),
            MakeRectangleLayer({8.0, 3.0, 10.0, 5.0})});
    }

    constexpr mwg::Extent kTwoLayerExtent{0.0, 0.0, 10.0, 5.0};

    class PerformanceCapture final
    {
    public:
        PerformanceCapture()
        {
            mwg::diagnostics::PerformanceDiagnostics::SetEnabled(false);
            mwg::diagnostics::PerformanceDiagnostics::Reset();
            mwg::diagnostics::PerformanceDiagnostics::SetEnabled(true);
        }

        ~PerformanceCapture()
        {
            mwg::diagnostics::PerformanceDiagnostics::SetEnabled(false);
            mwg::diagnostics::PerformanceDiagnostics::Reset();
        }
    };

    class LogHandlerScope final
    {
    public:
        explicit LogHandlerScope(mwg::LogHandler handler)
        {
            mwg::GdalEnvironment::SetLogHandler(std::move(handler));
        }

        ~LogHandlerScope()
        {
            mwg::GdalEnvironment::SetLogHandler({});
        }
    };

    /// Checks the pixels of MakeTwoLayerScene drawn through viewport.
    void ExpectTwoLayerPixels(const HDC surface, const mwg::Viewport& viewport)
    {
        const COLORREF background = GetSysColor(COLOR_WINDOW);
        EXPECT_EQ(MapPixel(surface, viewport, 1.0, 1.0), kFill) << "first layer";
        EXPECT_EQ(MapPixel(surface, viewport, 9.0, 4.0), kFill) << "second layer";
        EXPECT_EQ(MapPixel(surface, viewport, 5.0, 2.5), background) << "gap";
        EXPECT_EQ(MapPixel(surface, viewport, 1.0, 4.0), background) << "above first layer";
        EXPECT_EQ(MapPixel(surface, viewport, 9.0, 1.0), background) << "below second layer";
    }

    [[nodiscard]] std::size_t CountPixels(
        const HDC surface,
        const RECT& bounds,
        const COLORREF color)
    {
        std::size_t count = 0;
        for (int y = bounds.top; y < bounds.bottom; ++y)
        {
            for (int x = bounds.left; x < bounds.right; ++x)
            {
                count += GetPixel(surface, x, y) == color;
            }
        }
        return count;
    }

    [[nodiscard]] RECT NonBackgroundBounds(
        const HDC surface,
        const RECT& bounds)
    {
        const COLORREF background = GetSysColor(COLOR_WINDOW);
        RECT result{
            bounds.right,
            bounds.bottom,
            bounds.left,
            bounds.top};
        for (int y = bounds.top; y < bounds.bottom; ++y)
        {
            for (int x = bounds.left; x < bounds.right; ++x)
            {
                if (GetPixel(surface, x, y) == background)
                {
                    continue;
                }
                result.left = std::min(result.left, static_cast<LONG>(x));
                result.top = std::min(result.top, static_cast<LONG>(y));
                result.right = std::max(result.right, static_cast<LONG>(x + 1));
                result.bottom =
                    std::max(result.bottom, static_cast<LONG>(y + 1));
            }
        }
        return result;
    }
}

TEST(VectorLayerRenderer, GdiRendersOpaqueBackgroundTileWithoutVectorLayers)
{
    const mwg::rendering::MapRenderScene scene = MakeTileScene();
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    ASSERT_NE(
        FillRect(
            surface.Get(),
            &bounds,
            static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH))),
        0);

    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Gdi);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 32, 32), RGB(200, 20, 40));
}

TEST(VectorLayerRenderer, GdiPreservesBackgroundForTransparentTile)
{
    const mwg::rendering::MapRenderScene scene = MakeTileScene(0);
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    ASSERT_NE(
        FillRect(
            surface.Get(),
            &bounds,
            static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH))),
        0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 32, 32), RGB(255, 255, 255));
}

TEST(VectorLayerRenderer, GdiSamplesTheFullTileImageRange)
{
    const mwg::rendering::MapRenderScene scene = MakeNonUniformTileScene();
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    ASSERT_NE(
        FillRect(
            surface.Get(),
            &bounds,
            static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH))),
        0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 16, 16), RGB(200, 20, 40));
    EXPECT_EQ(GetPixel(surface.Get(), 48, 16), RGB(20, 180, 40));
    EXPECT_EQ(GetPixel(surface.Get(), 16, 48), RGB(20, 40, 180));
    EXPECT_EQ(GetPixel(surface.Get(), 48, 48), RGB(180, 140, 20));
}

TEST(VectorLayerRenderer, OpenGlReusesUploadedTileTexture)
{
    const mwg::rendering::MapRenderScene scene = MakeTileScene();
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT first =
        renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (first != S_OK)
    {
        GTEST_SKIP() << "OpenGL tile rendering is unavailable on this host.";
    }
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    using Access =
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    EXPECT_EQ(Access::TileTextureCacheSize(renderer), 1U);
    EXPECT_EQ(Access::TileTextureUploadCount(renderer), 1U);
}

TEST(VectorLayerRenderer, OpenGlTextureCacheDoesNotRetainCpuTileImage)
{
    auto scene = MakeTileScene();
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    std::weak_ptr<const mwg::TileImage> image =
        scene.backgroundTiles->tiles.front().image;
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    if (renderer.Draw(surface.Get(), bounds, scene, viewport) != S_OK)
    {
        GTEST_SKIP() << "OpenGL tile rendering is unavailable on this host.";
    }

    scene.backgroundTiles.reset();
    EXPECT_TRUE(image.expired());
}

TEST(VectorLayerRenderer, OpenGlUploadsReplacementForNonLastTile)
{
    auto scene = MakeTileScene();
    auto firstTiles =
        std::make_shared<mwg::rendering::TileRenderScene>(
            *scene.backgroundTiles);
    firstTiles->tiles.push_back(firstTiles->tiles.front());
    firstTiles->tiles.back().key.coordinate.column = 1;
    scene.backgroundTiles = std::move(firstTiles);
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    if (renderer.Draw(surface.Get(), bounds, scene, viewport) != S_OK)
    {
        GTEST_SKIP() << "OpenGL tile rendering is unavailable on this host.";
    }

    auto replacement = MakeTileScene();
    auto replacementTiles =
        std::make_shared<mwg::rendering::TileRenderScene>(
            *replacement.backgroundTiles);
    replacementTiles->tiles.push_back(replacementTiles->tiles.back());
    replacementTiles->tiles.back().key.coordinate.column = 1;
    replacement.backgroundTiles = std::move(replacementTiles);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, replacement, viewport), S_OK);

    using Access =
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    EXPECT_EQ(Access::TileTextureCacheSize(renderer), 2U);
    EXPECT_EQ(Access::TileTextureUploadCount(renderer), 4U);
}

TEST(VectorLayerRenderer, OpenGlResetsColorBeforeDrawingTileAfterVectors)
{
    const auto vectors = MakeConvexPolygonScene();
    const auto tiles = MakeTileScene();
    mwg::Viewport viewport(64, 64);
    viewport.SetView({0.0, 0.0}, 1.0);
    BitmapSurface surface(64, 64);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 64, 64};
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    if (renderer.Draw(surface.Get(), bounds, vectors, viewport) != S_OK)
    {
        GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
    }
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, tiles, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 32, 32), RGB(200, 20, 40));
}

TEST(VectorLayerRenderer, GdiDrawsPointsAndMultiPointMembers)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    const mwg::rendering::MapRenderScene scene = MakePointScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), kFill);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 8.0, 8.0), kFill);
}

TEST(VectorLayerRenderer, GdiAppliesLayerFillColorAndTransparency)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    scene.layers[0].drawingOptions.fillColor = {120, 60, 200};
    scene.layers[0].drawingOptions.fillTransparency = 204;
    scene.layers[0].drawingOptions.outlineVisible = false;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    const COLORREF expected = RGB(
        120 * 51 / 255 + GetRValue(background) * 204 / 255,
        60 * 51 / 255 + GetGValue(background) * 204 / 255,
        200 * 51 / 255 + GetBValue(background) * 204 / 255);
    ExpectColorNear(MapPixel(surface.Get(), viewport, 5.0, 5.0), expected);
}

TEST(VectorLayerRenderer, OpenGlAppliesLayerFillColorAndTransparency)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    scene.layers[0].drawingOptions.fillColor = {120, 60, 200};
    scene.layers[0].drawingOptions.fillTransparency = 204;
    scene.layers[0].drawingOptions.outlineVisible = false;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result =
        renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
    }
    ASSERT_EQ(result, S_OK);

    const COLORREF background = GetSysColor(COLOR_WINDOW);
    const COLORREF expected = RGB(
        120 * 51 / 255 + GetRValue(background) * 204 / 255,
        60 * 51 / 255 + GetGValue(background) * 204 / 255,
        200 * 51 / 255 + GetBValue(background) * 204 / 255);
    ExpectColorNear(MapPixel(surface.Get(), viewport, 5.0, 5.0), expected);
}

TEST(VectorLayerRenderer, GdiUsesResolvedStylesForEachGeometryType)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene = MakeCategorizedScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), RGB(220, 30, 40));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 5.0), RGB(220, 30, 40));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 8.0), RGB(220, 30, 40));
    ExpectColorNear(
        MapPixel(surface.Get(), viewport, 8.0, 2.0),
        BlendOver(RGB(20, 180, 70), background, 128));
    ExpectColorNear(
        MapPixel(surface.Get(), viewport, 8.0, 5.0),
        BlendOver(RGB(20, 180, 70), background, 96));
    ExpectColorNear(
        MapPixel(surface.Get(), viewport, 8.0, 8.0),
        BlendOver(
            RGB(20, 180, 70),
            BlendOver(RGB(20, 180, 70), background, 128),
            128));
}

TEST(VectorLayerRenderer, OpenGlUsesResolvedStylesForEachGeometryType)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene = MakeCategorizedScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result =
        renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
    }
    ASSERT_EQ(result, S_OK);

    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), RGB(220, 30, 40));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 5.0), RGB(220, 30, 40));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 8.0), RGB(220, 30, 40));
    ExpectColorNear(
        MapPixel(surface.Get(), viewport, 8.0, 2.0),
        BlendOver(RGB(20, 180, 70), background, 128));
    ExpectColorNear(
        MapPixel(surface.Get(), viewport, 8.0, 5.0),
        BlendOver(RGB(20, 180, 70), background, 96));
    ExpectColorNear(
        MapPixel(surface.Get(), viewport, 8.0, 8.0),
        BlendOver(
            RGB(20, 180, 70),
            BlendOver(RGB(20, 180, 70), background, 128),
            128));
}

TEST(VectorLayerRenderer, BackendsHandleDisjointCategorizedGeometryRanges)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    const RECT bounds{0, 0, 120, 100};
    const mwg::Viewport viewport = FitViewport(bounds);
    const auto scene = MakeDisjointCategorizedScene();

    BitmapSurface gdiSurface(120, 100);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_NE(
        FillRect(
            gdiSurface.Get(),
            &bounds,
            GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(gdi.Draw(gdiSurface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(MapPixel(gdiSurface.Get(), viewport, 2.0, 2.0), RGB(220, 30, 40));
    EXPECT_EQ(MapPixel(gdiSurface.Get(), viewport, 8.0, 5.0), RGB(20, 180, 70));
    EXPECT_EQ(MapPixel(gdiSurface.Get(), viewport, 2.0, 8.0), RGB(220, 30, 40));

    for (const bool disableGpuBuffers : {false, true})
    {
        BitmapSurface openGlSurface(120, 100);
        ASSERT_TRUE(openGlSurface.IsValid());
        ASSERT_NE(
            FillRect(
                openGlSurface.Get(),
                &bounds,
                GetSysColorBrush(COLOR_WINDOW)),
            0);
        mwg::activex::OpenGlVectorLayerRenderer openGl;
        const HRESULT warmUp = openGl.WarmUp(120, 100);
        if (warmUp == S_FALSE)
        {
            GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
        }
        ASSERT_EQ(warmUp, S_OK);
        if (disableGpuBuffers)
        {
            Access::DisableGpuBuffers(openGl);
        }
        ASSERT_EQ(
            openGl.Draw(openGlSurface.Get(), bounds, scene, viewport),
            S_OK);
        EXPECT_EQ(
            MapPixel(openGlSurface.Get(), viewport, 2.0, 2.0),
            RGB(220, 30, 40));
        EXPECT_EQ(
            MapPixel(openGlSurface.Get(), viewport, 8.0, 5.0),
            RGB(20, 180, 70));
        EXPECT_EQ(
            MapPixel(openGlSurface.Get(), viewport, 2.0, 8.0),
            RGB(220, 30, 40));
    }
}

TEST(VectorLayerRenderer, StyleMapRejectsIncompleteOrConflictingRanges)
{
    auto validScene = MakeRectangleLayer({1.0, 1.0, 3.0, 3.0});
    validScene.polygons.AppendPolygon(
        mwg::rendering::Polygon{
            {{7.0, 1.0}, {9.0, 1.0}, {9.0, 3.0},
             {7.0, 3.0}, {7.0, 1.0}}});
    validScene.styles = {mwg::LayerDrawingOptions{}};

    auto withGap = validScene;
    withGap.features = {
        {{0, 0}, {0, 0}, {0, 1}, 0, true}};
    EXPECT_FALSE(
        mwg::activex::detail::BuildVectorSceneStyleMap(withGap).has_value());

    auto withOverlap = validScene;
    withOverlap.features = {
        {{0, 0}, {0, 0}, {0, 1}, 0, true},
        {{0, 0}, {0, 0}, {0, 1}, 0, true}};
    EXPECT_FALSE(
        mwg::activex::detail::BuildVectorSceneStyleMap(withOverlap)
            .has_value());

    auto withOutOfBoundsRange = validScene;
    withOutOfBoundsRange.features = {
        {{0, 0}, {0, 0}, {1, 2}, 0, true}};
    EXPECT_FALSE(
        mwg::activex::detail::BuildVectorSceneStyleMap(
            withOutOfBoundsRange)
            .has_value());

    auto withInvalidStyle = validScene;
    withInvalidStyle.features = {
        {{0, 0}, {0, 0}, {0, 2}, 1, true}};
    EXPECT_FALSE(
        mwg::activex::detail::BuildVectorSceneStyleMap(withInvalidStyle)
            .has_value());

    auto withOutOfOrderRanges = validScene;
    withOutOfOrderRanges.features = {
        {{0, 0}, {0, 0}, {1, 1}, 0, true},
        {{0, 0}, {0, 0}, {0, 1}, 0, true}};
    EXPECT_FALSE(
        mwg::activex::detail::BuildVectorSceneStyleMap(
            withOutOfOrderRanges)
            .has_value());

    auto withTrailingOverlap = MakeRectangleLayer({1.0, 1.0, 3.0, 3.0});
    withTrailingOverlap.styles = {mwg::LayerDrawingOptions{}};
    withTrailingOverlap.features = {
        {{0, 0}, {0, 0}, {0, 1}, 0, true},
        {{0, 0}, {0, 0}, {0, 1}, 0, true}};
    mwg::activex::detail::VectorSceneStyleCursor cursor(
        withTrailingOverlap,
        mwg::LayerDrawingOptions{},
        mwg::activex::detail::VectorSceneStyleCursor::GeometryKind::Polygon);
    ASSERT_TRUE(cursor.Next().has_value());
    EXPECT_FALSE(cursor.Complete());
}

TEST(VectorLayerRenderer, StyleMapUsesResolvedCategoryFillState)
{
    auto scene = MakeRectangleLayer({1.0, 1.0, 3.0, 3.0});
    scene.features = {
        {{0, 0}, {0, 0}, {0, 1}, 0, true}};
    mwg::LayerDrawingOptions categoryStyle;
    categoryStyle.fillVisible = true;
    categoryStyle.fillTransparency = 0;
    scene.styles = {categoryStyle};
    mwg::LayerDrawingOptions layerStyle;
    layerStyle.fillVisible = false;

    const auto styleMap =
        mwg::activex::detail::BuildVectorSceneStyleMap(scene);
    ASSERT_TRUE(styleMap.has_value());
    EXPECT_EQ(styleMap->polygonStyles, (std::vector<std::size_t>{0}));
    EXPECT_TRUE(
        mwg::activex::detail::NeedsFeatureFill(scene, layerStyle));

    scene.features.clear();
    scene.styles.clear();
    const auto fallbackMap =
        mwg::activex::detail::BuildVectorSceneStyleMap(scene);
    ASSERT_TRUE(fallbackMap.has_value());
    EXPECT_EQ(fallbackMap->polygonStyles, (std::vector<std::size_t>{0}));
    EXPECT_FALSE(
        mwg::activex::detail::NeedsFeatureFill(scene, layerStyle));
}

TEST(VectorLayerRenderer, GdiRejectsInvalidStyleMapBeforeDrawingLayer)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    auto invalidLayer = MakeRectangleLayer({1.0, 1.0, 3.0, 3.0});
    invalidLayer.styles = {mwg::LayerDrawingOptions{}};
    invalidLayer.features = {
        {{0, 0}, {0, 0}, {1, 1}, 0, true}};
    auto scene = MakeMapScene({
        std::move(invalidLayer),
        MakeRectangleLayer({7.0, 1.0, 9.0, 3.0})});
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    ASSERT_EQ(renderer.GetFailedLayers().size(), 1U);
    EXPECT_EQ(renderer.GetFailedLayers().front(), scene.layers[0].layerId);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 2.0, 2.0),
        background);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 8.0, 2.0),
        kFill);
}

TEST(VectorLayerRenderer, OpenGlRejectsUnsupportedCategoryPointSizeBeforeDrawing)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    auto layer = MakePointLayer({{2.0, 5.0}, {8.0, 5.0}});
    mwg::LayerDrawingOptions validStyle;
    mwg::LayerDrawingOptions invalidStyle = validStyle;
    invalidStyle.pointDiameter = std::numeric_limits<int>::max();
    layer.styles = {validStyle, invalidStyle};
    layer.features = {
        {{0, 1}, {0, 0}, {0, 0}, 0, true},
        {{1, 1}, {0, 0}, {0, 0}, 1, true}};
    const auto scene = MakeMapScene({std::move(layer)});
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
    }
    ASSERT_EQ(warmUp, S_OK);
    EXPECT_EQ(
        renderer.Draw(surface.Get(), bounds, scene, viewport),
        E_ABORT);
    EXPECT_EQ(
        renderer.GetLastFailureReason(),
        std::wstring_view{
            L"An OpenGL point size is outside the supported range; "
            L"this frame was rendered with GDI."});
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 5.0), background);
}

TEST(VectorLayerRenderer, OpenGlNonBufferedPointsIgnoreHardwarePointSizeRange)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    const RECT bounds{0, 0, 120, 100};
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());

    auto scene = MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    scene.layers.front().drawingOptions.pointDiameter = 100000;
    scene.layers.front().drawingOptions.pointOutlineWidth = 0;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
    }
    ASSERT_EQ(warmUp, S_OK);
    Access::DisableGpuBuffers(renderer);
    EXPECT_EQ(
        renderer.Draw(surface.Get(), bounds, scene, viewport),
        S_OK);
}

TEST(VectorLayerRenderer, GdiCompositesOverlappingTranslucentLinesInSceneOrder)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 5.0, 10.0, 5.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {1.0, 5.0}, {9.0, 5.0},
        {1.0, 5.0}, {9.0, 5.0}};
    const std::vector<std::size_t> partEnds{2, 4};
    layer.polylines.AppendParts(coordinates, partEnds);
    auto scene = MakeMapScene({std::move(layer)});
    scene.layers[0].drawingOptions.lineWidth = 4;
    scene.layers[0].drawingOptions.outlineColor = {40, 120, 210};
    scene.layers[0].drawingOptions.outlineTransparency = 128;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    const COLORREF once =
        BlendOver(RGB(40, 120, 210), background, 128);
    const COLORREF expected =
        BlendOver(RGB(40, 120, 210), once, 128);
    ExpectColorNear(MapPixel(surface.Get(), viewport, 5.0, 5.0), expected);
}

TEST(VectorLayerRenderer, GdiKeepsVeryWideTranslucentStrokeVisibleAtViewportBoundary)
{
    BitmapSurface surface(80, 80);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 80, 80};
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-130.0, -100.0, -130.0, 100.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-130.0, -100.0}, {-130.0, 100.0}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    auto scene = MakeMapScene({std::move(layer)});
    scene.layers[0].drawingOptions.lineWidth = 200;
    scene.layers[0].drawingOptions.outlineColor = {40, 120, 210};
    scene.layers[0].drawingOptions.outlineTransparency = 128;
    mwg::Viewport viewport(80, 80);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    ExpectColorNear(
        GetPixel(surface.Get(), 5, 40),
        BlendOver(RGB(40, 120, 210), background, 128));
}

TEST(VectorLayerRenderer, GdiKeepsDefaultPointOutlineVisible)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_GT(CountPixels(surface.Get(), bounds, kOutline), 0U);
    EXPECT_GT(CountPixels(surface.Get(), bounds, kFill), 0U);
}

TEST(VectorLayerRenderer, ExplicitDefaultPointStyleOverridesLayerOptions)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    auto scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    scene.layers[0].drawingOptions.pointVisible = false;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(
                  surface.Get(),
                  bounds,
                  scene,
                  viewport,
                  true,
                  mwg::activex::VectorRenderMode::Fill,
                  mwg::activex::PointSymbolStyle{}),
              S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill);
}

TEST(VectorLayerRenderer, BackendsCompositeCoincidentTranslucentPoints)
{
    const RECT bounds{0, 0, 120, 100};
    const mwg::Viewport viewport = FitViewport(bounds);
    const auto scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}, {5.0, 5.0}})});
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 10;
    style.fillColor = RGB(30, 150, 220);
    style.fillTransparency = 128;
    style.outlineWidth = 0;
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    const COLORREF expected = BlendOver(
        style.fillColor,
        BlendOver(style.fillColor, background, 128),
        128);

    BitmapSurface gdiSurface(120, 100);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_NE(
        FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(gdi.Draw(
                  gdiSurface.Get(),
                  bounds,
                  scene,
                  viewport,
                  true,
                  mwg::activex::VectorRenderMode::Fill,
                  style),
              S_OK);
    ExpectColorNear(
        MapPixel(gdiSurface.Get(), viewport, 5.0, 5.0),
        expected);

    BitmapSurface openGlSurface(120, 100);
    ASSERT_TRUE(openGlSurface.IsValid());
    ASSERT_NE(
        FillRect(openGlSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::activex::OpenGlVectorLayerRenderer openGl;
    const HRESULT result = openGl.Draw(
        openGlSurface.Get(),
        bounds,
        scene,
        viewport,
        true,
        mwg::activex::VectorRenderMode::Fill,
        style);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "OpenGL vector rendering is unavailable on this host.";
    }
    ASSERT_EQ(result, S_OK);
    ExpectColorNear(
        MapPixel(openGlSurface.Get(), viewport, 5.0, 5.0),
        expected);
}

TEST(VectorLayerRenderer, TransparentPointFillPreservesHollowOutline)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    const RECT bounds{0, 0, 80, 80};
    const mwg::Viewport viewport = FitViewport(bounds);
    const auto scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 12;
    style.fillColor = RGB(20, 190, 70);
    style.fillTransparency = 255;
    style.outlineColor = RGB(170, 20, 190);
    style.outlineTransparency = 0;
    style.outlineWidth = 3;
    const COLORREF background = GetSysColor(COLOR_WINDOW);

    BitmapSurface gdiSurface(80, 80);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_NE(
        FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(gdi.Draw(
                  gdiSurface.Get(),
                  bounds,
                  scene,
                  viewport,
                  true,
                  mwg::activex::VectorRenderMode::Fill,
                  style),
              S_OK);
    EXPECT_EQ(MapPixel(gdiSurface.Get(), viewport, 5.0, 5.0), background);
    EXPECT_GT(CountPixels(gdiSurface.Get(), bounds, style.outlineColor), 0U);

    for (const bool disableGpuBuffers : {false, true})
    {
        BitmapSurface openGlSurface(80, 80);
        ASSERT_TRUE(openGlSurface.IsValid());
        ASSERT_NE(
            FillRect(
                openGlSurface.Get(),
                &bounds,
                GetSysColorBrush(COLOR_WINDOW)),
            0);
        mwg::activex::OpenGlVectorLayerRenderer openGl;
        const HRESULT warmUp = openGl.WarmUp(80, 80);
        if (warmUp == S_FALSE)
        {
            GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
        }
        ASSERT_EQ(warmUp, S_OK);
        if (disableGpuBuffers)
        {
            Access::DisableGpuBuffers(openGl);
        }
        ASSERT_EQ(openGl.Draw(
                      openGlSurface.Get(),
                      bounds,
                      scene,
                      viewport,
                      true,
                      mwg::activex::VectorRenderMode::Fill,
                      style),
                  S_OK);
        EXPECT_EQ(
            MapPixel(openGlSurface.Get(), viewport, 5.0, 5.0),
            background)
            << "GPU buffers disabled: " << disableGpuBuffers;
        EXPECT_GT(
            CountPixels(openGlSurface.Get(), bounds, style.outlineColor),
            0U)
            << "GPU buffers disabled: " << disableGpuBuffers;
    }
}

TEST(VectorLayerRenderer, GdiHandlesOversizedPointOutlineWithoutFillOverflow)
{
    BitmapSurface surface(80, 80);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 80, 80};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const auto scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 6;
    style.outlineWidth = std::numeric_limits<int>::max();
    style.fillTransparency = 128;
    style.outlineColor = RGB(170, 20, 190);

    mwg::activex::GdiVectorLayerRenderer renderer;
    EXPECT_EQ(renderer.Draw(
                  surface.Get(),
                  bounds,
                  scene,
                  viewport,
                  true,
                  mwg::activex::VectorRenderMode::Fill,
                  style),
              S_OK);
    EXPECT_GT(CountPixels(surface.Get(), bounds, style.outlineColor), 0U);
}

TEST(VectorLayerRenderer, GdiSkipsInvalidPointLayerAndDrawsLaterLayers)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    auto scene = MakeMapScene({
        MakePointLayer({{5.0, 5.0}}),
        MakeRectangleLayer({1.0, 1.0, 9.0, 9.0})});
    scene.layers[0].drawingOptions.pointDiameter =
        std::numeric_limits<int>::max();
    scene.layers[1].drawingOptions.fillTransparency = 0;
    scene.layers[1].drawingOptions.outlineVisible = false;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    ASSERT_EQ(renderer.GetFailedLayers().size(), 1U);
    EXPECT_EQ(renderer.GetFailedLayers().front(), scene.layers[0].layerId);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill);
}

TEST(VectorLayerRenderer, GdiAppliesPointStyleAndVisibility)
{
    BitmapSurface small(120, 100);
    BitmapSurface large(120, 100);
    BitmapSurface hidden(120, 100);
    ASSERT_TRUE(small.IsValid());
    ASSERT_TRUE(large.IsValid());
    ASSERT_TRUE(hidden.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(small.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_NE(FillRect(large.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_NE(FillRect(hidden.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    const mwg::Viewport viewport = FitViewport(bounds);
    const COLORREF customFill = RGB(12, 210, 90);
    const COLORREF customOutline = RGB(180, 20, 200);
    mwg::activex::PointSymbolStyle smallStyle{};
    smallStyle.diameter = 4;
    smallStyle.outlineWidth = 0;
    mwg::activex::PointSymbolStyle largeStyle = smallStyle;
    largeStyle.diameter = 14;
    largeStyle.fillColor = customFill;
    largeStyle.outlineColor = customOutline;
    largeStyle.outlineWidth = 2;

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(
        renderer.Draw(
            small.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            smallStyle),
        S_OK);
    ASSERT_EQ(
        renderer.Draw(
            large.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            largeStyle),
        S_OK);
    mwg::activex::PointSymbolStyle hiddenStyle = largeStyle;
    hiddenStyle.visible = false;
    ASSERT_EQ(
        renderer.Draw(
            hidden.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            hiddenStyle),
        S_OK);

    EXPECT_LT(
        CountPixels(small.Get(), bounds, kFill),
        CountPixels(large.Get(), bounds, customFill));
    EXPECT_EQ(MapPixel(large.Get(), viewport, 5.0, 5.0), customFill);
    EXPECT_GT(CountPixels(large.Get(), bounds, customOutline), 0U);
    EXPECT_EQ(CountPixels(hidden.Get(), bounds, customFill), 0U);
    EXPECT_EQ(CountPixels(hidden.Get(), bounds, customOutline), 0U);
}

TEST(VectorLayerRenderer, GdiClipsPointsOutsideTheViewport)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakePointLayer({
            {5.0, 5.0},
            {std::numeric_limits<double>::max(),
             std::numeric_limits<double>::max()}})});
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill);
}

TEST(VectorLayerRenderer, GdiPointFillTransparencyKeepsTheSameFootprint)
{
    BitmapSurface opaque(80, 80);
    BitmapSurface translucent(80, 80);
    ASSERT_TRUE(opaque.IsValid());
    ASSERT_TRUE(translucent.IsValid());
    const RECT bounds{0, 0, 80, 80};
    ASSERT_NE(FillRect(opaque.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_NE(
        FillRect(translucent.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    const auto scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 10;
    style.outlineWidth = 2;
    mwg::activex::PointSymbolStyle translucentStyle = style;
    translucentStyle.fillTransparency = 128;

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(
                  opaque.Get(),
                  bounds,
                  scene,
                  viewport,
                  true,
                  mwg::activex::VectorRenderMode::Fill,
                  style),
              S_OK);
    ASSERT_EQ(renderer.Draw(
                  translucent.Get(),
                  bounds,
                  scene,
                  viewport,
                  true,
                  mwg::activex::VectorRenderMode::Fill,
                  translucentStyle),
              S_OK);
    const RECT opaqueBounds = NonBackgroundBounds(opaque.Get(), bounds);
    const RECT translucentBounds =
        NonBackgroundBounds(translucent.Get(), bounds);
    EXPECT_TRUE(EqualRect(&opaqueBounds, &translucentBounds));
}

TEST(VectorLayerRenderer, BackendsKeepWidePointOutlineInsideTheDiameter)
{
    BitmapSurface gdiSurface(80, 80);
    BitmapSurface openGlSurface(80, 80);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_TRUE(openGlSurface.IsValid());
    const RECT bounds{0, 0, 80, 80};
    ASSERT_NE(
        FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    ASSERT_NE(
        FillRect(
            openGlSurface.Get(),
            &bounds,
            GetSysColorBrush(COLOR_WINDOW)),
        0);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakePointLayer({{5.0, 5.0}})});
    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 12;
    style.fillColor = RGB(15, 200, 80);
    style.outlineColor = RGB(160, 10, 180);
    style.outlineWidth = 4;

    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(
        gdi.Draw(
            gdiSurface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            style),
        S_OK);
    mwg::activex::OpenGlVectorLayerRenderer openGl;
    const HRESULT warmUp = openGl.WarmUp(80, 80);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    ASSERT_EQ(
        openGl.Draw(
            openGlSurface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            style),
        S_OK);

    const RECT gdiFootprint = NonBackgroundBounds(gdiSurface.Get(), bounds);
    const RECT openGlFootprint =
        NonBackgroundBounds(openGlSurface.Get(), bounds);
    EXPECT_LE(gdiFootprint.right - gdiFootprint.left, style.diameter + 1);
    EXPECT_LE(gdiFootprint.bottom - gdiFootprint.top, style.diameter + 1);
    EXPECT_LE(
        std::abs(
            (gdiFootprint.right - gdiFootprint.left) -
            (openGlFootprint.right - openGlFootprint.left)),
        1);
    EXPECT_LE(
        std::abs(
            (gdiFootprint.bottom - gdiFootprint.top) -
            (openGlFootprint.bottom - openGlFootprint.top)),
        1);
}

TEST(VectorLayerRenderer, OpenGlPreservesPointSymbolsAcrossViewportEdges)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    for (const bool disableGpuBuffers : {false, true})
    {
        BitmapSurface surface(40, 30);
        ASSERT_TRUE(surface.IsValid());
        const RECT bounds{0, 0, 40, 30};
        ASSERT_NE(
            FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
            0);
        mwg::rendering::VectorRenderScene layer;
        layer.extent = {-21.0, 0.0, -21.0, 0.0};
        layer.sourceFeatureCount = 1;
        layer.points = {{-21.0, 0.0}};
        const mwg::rendering::MapRenderScene scene =
            MakeMapScene({std::move(layer)});
        mwg::Viewport viewport(40, 30);
        viewport.SetView({0.0, 0.0}, 1.0);
        mwg::activex::PointSymbolStyle style{};
        style.diameter = 8;
        style.outlineWidth = 2;

        mwg::activex::OpenGlVectorLayerRenderer renderer;
        const HRESULT warmUp = renderer.WarmUp(40, 30);
        if (warmUp == S_FALSE)
        {
            GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
        }
        ASSERT_EQ(warmUp, S_OK);
        if (disableGpuBuffers)
        {
            Access::DisableGpuBuffers(renderer);
        }
        ASSERT_EQ(
            renderer.Draw(
                surface.Get(),
                bounds,
                scene,
                viewport,
                true,
                mwg::activex::VectorRenderMode::Fill,
                style),
            S_OK)
            << "GPU buffers disabled: " << disableGpuBuffers;
        const RECT edge{0, 10, 4, 21};
        EXPECT_GT(
            CountPixels(surface.Get(), edge, style.outlineColor),
            0U)
            << "GPU buffers disabled: " << disableGpuBuffers;
    }
}

TEST(VectorLayerRenderer, OpenGlKeepsLaterPointOutlineAboveEarlierFill)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    for (const bool disableGpuBuffers : {false, true})
    {
        BitmapSurface surface(40, 30);
        ASSERT_TRUE(surface.IsValid());
        const RECT bounds{0, 0, 40, 30};
        ASSERT_NE(
            FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
            0);
        mwg::rendering::VectorRenderScene layer;
        layer.extent = {-2.0, 0.0, 2.0, 0.0};
        layer.sourceFeatureCount = 1;
        layer.points = {{-2.0, 0.0}, {2.0, 0.0}};
        const mwg::rendering::MapRenderScene scene =
            MakeMapScene({std::move(layer)});
        mwg::Viewport viewport(40, 30);
        viewport.SetView({0.0, 0.0}, 1.0);
        mwg::activex::PointSymbolStyle style{};
        style.diameter = 12;
        style.fillColor = RGB(20, 190, 70);
        style.outlineColor = RGB(170, 20, 190);
        style.outlineWidth = 3;

        mwg::activex::OpenGlVectorLayerRenderer renderer;
        const HRESULT warmUp = renderer.WarmUp(40, 30);
        if (warmUp == S_FALSE)
        {
            GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
        }
        ASSERT_EQ(warmUp, S_OK);
        if (disableGpuBuffers)
        {
            Access::DisableGpuBuffers(renderer);
        }
        ASSERT_EQ(
            renderer.Draw(
                surface.Get(),
                bounds,
                scene,
                viewport,
                true,
                mwg::activex::VectorRenderMode::Fill,
                style),
            S_OK);
        EXPECT_EQ(GetPixel(surface.Get(), 17, 15), style.outlineColor)
            << "GPU buffers disabled: " << disableGpuBuffers;
    }
}

TEST(VectorLayerRenderer, OpenGlKeepsPointDevicePositionAfterPolylineLayer)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(40, 30);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 40, 30};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::rendering::VectorRenderScene lineLayer;
    lineLayer.extent = {-10.0, -5.0, 10.0, 5.0};
    lineLayer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> lineCoordinates{
        {-10.0, -5.0},
        {10.0, 5.0}};
    const std::vector<std::size_t> lineEnds{2};
    lineLayer.polylines.AppendParts(lineCoordinates, lineEnds);
    mwg::rendering::VectorRenderScene pointLayer =
        MakePointLayer({{0.0, 0.0}});
    pointLayer.extent = {0.0, 0.0, 0.0, 0.0};
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(lineLayer), std::move(pointLayer)});
    mwg::Viewport viewport(40, 30);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(40, 30);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "The OpenGL context does not expose vertex buffer objects.";
    }
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 0.0, 0.0), kFill);
}

TEST(VectorLayerRenderer, OpenGlDrawsVisiblePointsFromImpreciseCachedRun)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(40, 30);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 40, 30};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 0.0, 100000000.0, 0.0};
    layer.sourceFeatureCount = 1;
    layer.points = {{0.0, 0.0}, {100000000.0, 0.0}};
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(40, 30);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(40, 30);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "The OpenGL context does not expose vertex buffer objects.";
    }
    EXPECT_GT(Access::GpuBufferUploadCount(renderer), 0U);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 0.0, 0.0), kFill);
}

TEST(VectorLayerRenderer, OpenGlFallsBackWithinBackendForUnlocalizablePoint)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(40, 30);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 40, 30};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    constexpr double coordinate = 1.0e40;
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {coordinate, coordinate, coordinate, coordinate};
    layer.sourceFeatureCount = 1;
    layer.points = {{coordinate, coordinate}};
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(40, 30);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(40, 30);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    if (!Access::HasGpuBufferFunctions(renderer))
    {
        GTEST_SKIP() << "The OpenGL context does not expose vertex buffer objects.";
    }
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(CountPixels(surface.Get(), bounds, kFill), 0U);
    EXPECT_EQ(CountPixels(surface.Get(), bounds, kOutline), 0U);
}

TEST(VectorLayerRenderer, BackendsDrawLargePointDatasets)
{
    std::vector<mwg::rendering::Point> points;
    points.reserve(10000U);
    for (int y = 0; y < 100; ++y)
    {
        for (int x = 0; x < 100; ++x)
        {
            points.push_back({
                static_cast<double>(x) / 10.0,
                static_cast<double>(y) / 10.0});
        }
    }
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakePointLayer(std::move(points))});
    const RECT bounds{0, 0, 120, 100};
    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 2;
    style.outlineWidth = 0;

    BitmapSurface gdiSurface(120, 100);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_NE(
        FillRect(
            gdiSurface.Get(),
            &bounds,
            GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(
        gdi.Draw(
            gdiSurface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            style),
        S_OK);
    EXPECT_GT(CountPixels(gdiSurface.Get(), bounds, kFill), 0U);

    BitmapSurface openGlSurface(120, 100);
    ASSERT_TRUE(openGlSurface.IsValid());
    ASSERT_NE(
        FillRect(
            openGlSurface.Get(),
            &bounds,
            GetSysColorBrush(COLOR_WINDOW)),
        0);
    mwg::activex::OpenGlVectorLayerRenderer openGl;
    const HRESULT warmUp = openGl.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    ASSERT_EQ(
        openGl.Draw(
            openGlSurface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            style),
        S_OK);
    EXPECT_GT(CountPixels(openGlSurface.Get(), bounds, kFill), 0U);
}

TEST(VectorLayerRenderer, GdiDrawsPolylinePartsWithoutConnectingThem)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene = MakePolylineScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 2.0), kOutline);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 6.0), kOutline);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 6.0, 6.0), kOutline);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.5, 8.0), kOutline);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 5.0, 5.0),
        GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, GdiClipsLongPolylinesToTheViewport)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 0.0, 10.0, 10.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e100, 5.0}, {1.0e100, 5.0},
        {20.0, 20.0}, {30.0, 30.0}};
    const std::vector<std::size_t> partEnds{2, 4};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene = MakeMapScene({std::move(layer)});
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kOutline);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 5.0, 9.0),
        GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, GdiPreservesViewportOffsetForDistantDiagonal)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0, -1.0, 1.0, 1.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e100, -1.0e100}, {1.0e100, 1.0e100}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, GdiClipsFiniteEndpointsBeforeDeviceConversion)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0, 0.0, 1.0, 10.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e308, 5.0}, {1.0e308, 5.0}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 60, 45), kOutline);
}

TEST(VectorLayerRenderer, GdiPreservesAsymmetricDistantDiagonalOffset)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0, -1.0, 1.0, 1.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e100, -2.0e100}, {2.0e100, 4.0e100}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, GdiPreservesNonzeroInterceptAtExtremeCoordinates)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0e-6, 0.0, 1.0e-6, 1.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e12, -1.0e12}, {1.0e12, 1.0e12 + 1.0}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.5}, 1.0e-6);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, GdiClipsSteepFinitePolylineWithOverflowingSlope)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0e-7, -1.0e307, 1.0e-7, 1.0e307};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e-7, -1.0e307}, {1.0e-7, 1.0e307}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0e-10);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, OpenGlDrawsAndReusesStyledPoints)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(
        FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)),
        0);
    const mwg::rendering::MapRenderScene scene = MakePointScene();
    mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::PointSymbolStyle style{};
    style.diameter = 10;
    style.fillColor = RGB(15, 200, 80);
    style.outlineColor = RGB(160, 10, 180);
    style.outlineWidth = 2;

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }

    ASSERT_EQ(warmUp, S_OK);
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            style),
        S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "The OpenGL context does not expose vertex buffer objects.";
    }

    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), style.fillColor);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), style.fillColor);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 8.0, 8.0), style.fillColor);
    const std::size_t uploads = Access::GpuBufferUploadCount(renderer);
    ASSERT_GT(uploads, 0U);
    ASSERT_TRUE(viewport.Pan(0.5, 0.0));
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Fill,
            style),
        S_OK);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), style.fillColor);
}

TEST(VectorLayerRenderer, OpenGlBlendsPointOutlineWhenFillIsOpaque)
{
    BitmapSurface surface(80, 80);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 80, 80};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const auto scene = MakePointScene();
    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::PointSymbolStyle style;
    style.diameter = 10;
    style.outlineWidth = 2;
    style.fillColor = RGB(20, 180, 60);
    style.outlineColor = RGB(180, 30, 210);
    style.fillTransparency = 0;
    style.outlineTransparency = 204;

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::DisableGpuBuffers(
        renderer);
    const HRESULT result = renderer.Draw(
        surface.Get(),
        bounds,
        scene,
        viewport,
        true,
        mwg::activex::VectorRenderMode::Fill,
        style);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "OpenGL point rendering is unavailable on this host.";
    }
    ASSERT_EQ(result, S_OK);

    EXPECT_GT(CountPixels(surface.Get(), bounds, style.fillColor), 0U);
    EXPECT_EQ(CountPixels(surface.Get(), bounds, style.outlineColor), 0U);
    std::size_t blendedOutlinePixels = 0;
    const COLORREF background = GetSysColor(COLOR_WINDOW);
    for (int y = bounds.top; y < bounds.bottom; ++y)
    {
        for (int x = bounds.left; x < bounds.right; ++x)
        {
            const COLORREF pixel = GetPixel(surface.Get(), x, y);
            blendedOutlinePixels +=
                pixel != background && pixel != style.fillColor;
        }
    }
    EXPECT_GT(blendedOutlinePixels, 0U);
}

TEST(VectorLayerRenderer, OpenGlRejectsNonFinitePointCoordinates)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene = MakePointScene();
    Edit(scene.layers.front()).points.front().x =
        std::numeric_limits<double>::infinity();

    EXPECT_FALSE(Access::IsSceneSupported(scene));
    EXPECT_FALSE(Access::IsSceneSupported(
        scene,
        mwg::activex::VectorRenderMode::Outline));
}

TEST(VectorLayerRenderer, OpenGlDrawsAndReusesMultipartPolylines)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene = MakePolylineScene();
    mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUp = renderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "The OpenGL context does not expose vertex buffer objects.";
    }
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 2.0), kOutline);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 6.0), kOutline);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 5.0, 5.0),
        GetSysColor(COLOR_WINDOW));
    const std::size_t uploads = Access::GpuBufferUploadCount(renderer);
    ASSERT_GT(uploads, 0U);

    ASSERT_TRUE(viewport.Pan(0.5, 0.0));
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 2.0), kOutline);
}

TEST(VectorLayerRenderer, OpenGlPreservesLocalDetailAfterDistantPolylineVertex)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-0.00002, -0.00002, 0.00002, 0.00002};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {1.0e12, 1.0e12}, {-2.0e-5, 0.0}, {2.0e-5, 0.0}};
    const std::vector<std::size_t> partEnds{3};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0e-6);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT warmUp = openGlRenderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    EXPECT_EQ(
        openGlRenderer.Draw(surface.Get(), bounds, scene, viewport),
        E_ABORT);

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(
        mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, OpenGlPreservesLocalDetailAtSinglePrecision)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0, -1.0, 1.0, 1.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {1.0e12, 1.0e12}, {-1.0, 0.0}, {1.0, 0.0}};
    const std::vector<std::size_t> partEnds{3};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 0.02);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT warmUp = openGlRenderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    EXPECT_EQ(
        openGlRenderer.Draw(surface.Get(), bounds, scene, viewport),
        E_ABORT);

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(
        mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, OpenGlFallsBackWhenViewportTransformLosesPrecision)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    constexpr double farX = 549755813888.0;
    layer.extent = {0.0, -1.0, farX, 1.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {0.0, 0.0}, {farX, 0.0}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({farX, 0.0}, 128.0);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT warmUp = openGlRenderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    EXPECT_EQ(
        openGlRenderer.Draw(surface.Get(), bounds, scene, viewport),
        E_ABORT);

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(
        mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    const RECT center{55, 45, 66, 56};
    EXPECT_GT(CountPixels(surface.Get(), center, kOutline), 0U);
}

TEST(VectorLayerRenderer, OpenGlFallsBackWhenInteriorVertexLosesPrecision)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(128, 128);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 128, 128};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 0.0, 16777216.0, 0.25};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {0.0, 0.0},
        {16777215.75, 0.0},
        {16777215.75, 0.25},
        {16777216.0, 0.25}};
    const std::vector<std::size_t> partEnds{4};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(128, 128);
    viewport.SetView({16777216.0, 0.0}, 1.0 / 64.0);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT warmUp = openGlRenderer.WarmUp(128, 128);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    if (!Access::HasGpuBufferFunctions(openGlRenderer))
    {
        GTEST_SKIP() << "The OpenGL context does not expose vertex buffer objects.";
    }
    EXPECT_EQ(
        openGlRenderer.Draw(surface.Get(), bounds, scene, viewport),
        E_ABORT);

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(
        mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    const RECT stroke{43, 43, 54, 70};
    EXPECT_GT(CountPixels(surface.Get(), stroke, kOutline), 0U);
}

TEST(VectorLayerRenderer, OpenGlClientPathRejectsInfiniteTransformedPolylines)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0e308, 0.0, 1.0e308, 0.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e308, 0.0}, {1.0e308, 0.0}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0e-6);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT warmUp = openGlRenderer.WarmUp(120, 100);
    if (warmUp == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUp, S_OK);
    Access::DisableGpuBuffers(openGlRenderer);
    EXPECT_EQ(
        openGlRenderer.Draw(surface.Get(), bounds, scene, viewport),
        E_ABORT);

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(
        mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), kOutline);
}

TEST(VectorLayerRenderer, OpenGlRejectsNonFinitePolylineCoordinates)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene = MakePolylineScene();
    Edit(scene.layers.front()).polylines.Coordinates().front().x =
        std::numeric_limits<double>::infinity();

    EXPECT_FALSE(Access::IsSceneSupported(scene));
    EXPECT_FALSE(Access::IsSceneSupported(
        scene,
        mwg::activex::VectorRenderMode::Outline));
}

TEST(VectorLayerRenderer, OpenGlRejectsUnrepresentablePolylineDifferences)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-1.0, 0.0, 1.0, 10.0};
    layer.sourceFeatureCount = 1;
    const std::vector<mwg::rendering::Point> coordinates{
        {-1.0e308, 5.0}, {1.0e308, 5.0}};
    const std::vector<std::size_t> partEnds{2};
    layer.polylines.AppendParts(coordinates, partEnds);
    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({std::move(layer)});

    EXPECT_FALSE(Access::IsSceneSupported(scene));
    EXPECT_FALSE(Access::IsSceneSupported(
        scene,
        mwg::activex::VectorRenderMode::Outline));
}

TEST(VectorLayerRenderer, RecordsGdiFrameDurationWhenDiagnosticsAreEnabled)
{
    PerformanceCapture diagnostics;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());

    const RECT bounds{0, 0, 120, 100};
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Gdi);

    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    const mwg::diagnostics::PerformanceSnapshot snapshot =
        mwg::diagnostics::PerformanceDiagnostics::Snapshot();
    const mwg::diagnostics::PerformanceTiming& frame =
        snapshot.Timing(mwg::diagnostics::PerformanceOperation::FrameRender);
    EXPECT_EQ(frame.callCount, 1);
    EXPECT_GE(frame.durationNanoseconds, 0);
}

TEST(VectorLayerRenderer, UsesOpenGlForLazyConvexPolygonWhenAvailable)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));

    const RECT bounds{0, 0, 120, 100};
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport = FitViewport(bounds);

    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult =
        availabilityProbe.Draw(
            probeSurface.Get(),
            bounds,
            MakeConvexPolygonScene(),
            viewport);
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT openGlResult = openGlRenderer.Draw(surface.Get(), bounds, scene, viewport);
    ASSERT_EQ(openGlResult, S_OK);
    EXPECT_TRUE(scene.layers.front().scene->fillMeshes.empty());
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), kFill);
    EXPECT_EQ(GetPixel(surface.Get(), 5, 5), GetSysColor(COLOR_WINDOW));

    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    mwg::activex::VectorLayerRenderer renderer;
    // The explicit OpenGL preference keeps the lazy on-draw triangulation;
    // Automatic instead paints the first frame with GDI (see
    // AutomaticFillPaintsGdiWhileFillMeshesArePending).
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::OpenGL);
    EXPECT_EQ(renderer.GetDiagnostic(), L"OpenGL rendered the frame successfully.");
    EXPECT_TRUE(renderer.GetFailedLayers().empty());
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), kFill);
    EXPECT_EQ(GetPixel(surface.Get(), 5, 5), GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, AutomaticFillPaintsGdiWhileFillMeshesArePending)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport = FitViewport(bounds);
    PerformanceCapture diagnostics;

    mwg::activex::OpenGlVectorLayerRenderer readinessProbe;
    ASSERT_EQ(
        readinessProbe.GetFillMeshReadiness(scene),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshReadiness::Pending);

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    // The Automatic preference must not triangulate on the paint path: the
    // first frame is painted with GDI while the meshes are pending.
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(
        renderer.GetDiagnostic(),
        L"GDI rendered the frame; the Automatic preference paints with GDI "
        L"until the OpenGL fill meshes are prepared.");
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill);
    EXPECT_TRUE(scene.layers.front().scene->fillMeshes.empty());
}

TEST(VectorLayerRenderer, AutomaticFillSwitchesToOpenGlOnceFillMeshesExist)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport = FitViewport(bounds);

    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        viewport);
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);

    for (int attempt = 0;
         attempt < 100 &&
         renderer.GetActiveBackend() !=
             mwg::activex::VectorRenderBackendKind::OpenGL;
         ++attempt)
    {
        ::Sleep(1);
        ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    }
    EXPECT_EQ(
        renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::OpenGL);
    EXPECT_EQ(renderer.GetDiagnostic(), L"OpenGL rendered the frame successfully.");
}

TEST(VectorLayerRenderer, AutomaticFillWithSceneMeshesUsesOpenGl)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    // Scene-provided meshes make the Automatic frame OpenGL-eligible
    // immediately; nothing is pending.
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    // Run the probe through the coordinator itself so the assertion only
    // applies where OpenGL can actually present a frame. The coordinator
    // returns the successful GDI fallback's S_OK when OpenGL is unavailable,
    // so the active backend decides, not the HRESULT.
    mwg::activex::VectorLayerRenderer probe;
    probe.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    const HRESULT probeResult =
        probe.Draw(surface.Get(), bounds, scene, viewport);
    if (probeResult == S_FALSE ||
        probe.GetActiveBackend() !=
            mwg::activex::VectorRenderBackendKind::OpenGL)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::OpenGL);
    EXPECT_EQ(renderer.GetDiagnostic(), L"OpenGL rendered the frame successfully.");
}

TEST(VectorLayerRenderer, AutomaticFillStaysOnGdiAfterPreparationFails)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeFailingPolygonLayer()});
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport =
        FitViewport(bounds, {-3.0, -3.0, 3.0, 3.0});
    mwg::activex::VectorLayerRenderer renderer;

    for (int frame = 0; frame < 3; ++frame)
    {
        ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK)
            << "frame " << frame;
        EXPECT_EQ(
            renderer.GetActiveBackend(),
            mwg::activex::VectorRenderBackendKind::Gdi)
            << "frame " << frame;
    }
}

TEST(VectorLayerRenderer, AutomaticFillTreatsAnEmptyLayerAsReady)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    mwg::rendering::VectorRenderScene empty;
    empty.extent = {20.0, 0.0, 30.0, 10.0};
    empty.sourceFeatureCount = 0;
    scene.layers.push_back({mwg::LayerId{2}, Share(std::move(empty))});
    const mwg::Viewport viewport = FitViewport(bounds);

    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        FitViewport(bounds));
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::OpenGL);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill);
}

TEST(VectorLayerRenderer, AutomaticFillDoesNotTriangulateWhenAFailedLayerPrecedesAPendingLayer)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeFailingPolygonLayer(),
        MakeRectangleLayer({10.0, 0.0, 20.0, 10.0})});
    Edit(scene.layers[0]).fillMeshes.clear();
    Edit(scene.layers[1]).fillMeshes.clear();
    const mwg::Viewport viewport =
        FitViewport(bounds, {-3.0, -3.0, 20.0, 10.0});
    PerformanceCapture diagnostics;

    // OpenGL is needed to prime a failed cache entry.
    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        FitViewport(bounds));
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);
    mwg::diagnostics::PerformanceDiagnostics::Reset();

    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    {
        LogHandlerScope throwingLogHandler(
            [](const mwg::LogLevel, const std::string_view)
            {
                throw std::runtime_error("Test GDAL logger failure");
            });
        ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    }
    // Priming: the failing layer recorded its failed attempt; the rectangle
    // triangulated successfully.
    const std::int64_t primed = mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
        mwg::diagnostics::PerformanceCounter::PolygonsTriangulated);
    ASSERT_EQ(primed, 1);

    // A new mesh-free layer behind the failed one must not be triangulated
    // on the Automatic paint path.
    scene.layers.push_back(
        {mwg::LayerId{3}, Share(MakeRectangleLayer({30.0, 0.0, 40.0, 10.0}))});
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Automatic);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(
        renderer.GetDiagnostic(),
        L"The OpenGL backend could not triangulate a polygon for fill "
        L"rendering; this frame was rendered with GDI.");
}

TEST(VectorLayerRenderer, AutomaticFillDoesNotTriangulateAfterAFailedLayerSceneIsReplaced)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeFailingPolygonLayer(),
        MakeRectangleLayer({10.0, 0.0, 20.0, 10.0})});
    Edit(scene.layers[0]).fillMeshes.clear();
    Edit(scene.layers[1]).fillMeshes.clear();
    const mwg::Viewport viewport =
        FitViewport(bounds, {-3.0, -3.0, 20.0, 10.0});
    PerformanceCapture diagnostics;

    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        FitViewport(bounds));
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);
    mwg::diagnostics::PerformanceDiagnostics::Reset();

    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    {
        LogHandlerScope throwingLogHandler(
            [](const mwg::LogLevel, const std::string_view)
            {
                throw std::runtime_error("Test GDAL logger failure");
            });
        ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    }
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        1);

    // Replacing the failed layer's scene with a fresh mesh-free one keeps the
    // Automatic paint path free of triangulation.
    scene.layers.front().scene = Share(MakeRectangleLayer({0.0, 0.0, 10.0, 10.0}));
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Automatic);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(
        renderer.GetDiagnostic(),
        L"GDI rendered the frame; the Automatic preference paints with GDI "
        L"until the OpenGL fill meshes are prepared.");
}


TEST(VectorLayerRenderer, OpenGlRecreatesLostContextOnLaterDraw)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT firstResult = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (firstResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(firstResult, S_OK);

    mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::
        SimulateContextLoss(renderer);
    EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), E_FAIL);
    EXPECT_EQ(
        renderer.GetLastFailureReason(),
        L"OpenGL could not activate its rendering context.");

    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), kFill);
    EXPECT_EQ(GetPixel(surface.Get(), 5, 5), GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, OpenGlWarmUpCreatesTheTargetBeforeDrawing)
{
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT warmUpResult = renderer.WarmUp(120, 100);
    if (warmUpResult == S_FALSE || FAILED(warmUpResult))
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(warmUpResult, S_OK);
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::
            IsWarmedUp(renderer, 120, 100));
}

TEST(VectorLayerRenderer, OpenGlWarmUpIgnoresAnUnsizedTarget)
{
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const std::wstring_view initialReason = renderer.GetLastFailureReason();
    EXPECT_EQ(renderer.WarmUp(0, 0), S_FALSE);
    EXPECT_EQ(renderer.GetLastFailureReason(), initialReason);

    const HRESULT warmUpResult = renderer.WarmUp(120, 100);
    if (warmUpResult == S_FALSE || FAILED(warmUpResult))
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    EXPECT_EQ(warmUpResult, S_OK);
}

TEST(VectorLayerRenderer, OpenGlWarmUpKeepsTheDrawRetryDelay)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    Access::SimulateFailedRecovery(renderer, 120, 100);
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        EXPECT_EQ(renderer.WarmUp(120, 100), S_FALSE);
    }
    EXPECT_EQ(Access::RetryDrawsRemaining(renderer), 60U);
    EXPECT_EQ(
        renderer.GetLastFailureReason(),
        L"Simulated context initialization failure.");
}

TEST(VectorLayerRenderer, AutomaticFillLeavesPublicationToTheOwnerWake)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport = FitViewport(bounds);
    ControlledWake wake;
    wake.succeeds.store(true, std::memory_order_relaxed);

    mwg::activex::VectorLayerRenderer renderer;
    renderer.ConfigureFillMeshPreparation(PostControlledWake, &wake);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    for (int attempt = 0;
         attempt < 500 && !renderer.HasCompletedFillMeshPreparation();
         ++attempt)
    {
        ::Sleep(10);
    }
    ASSERT_TRUE(renderer.HasCompletedFillMeshPreparation());

    // A repaint before the owner handles the wake must not publish the
    // meshes and switch to a cold OpenGL target.
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_TRUE(renderer.HasCompletedFillMeshPreparation());
    EXPECT_TRUE(renderer.PublishPreparedFillMeshes());
}

TEST(VectorLayerRenderer, OpenGlRendersConcavePolygonWithDuplicateVertex)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    const RECT bounds{0, 0, 120, 100};

    // Concave corner with a consecutive duplicate vertex; Core
    // triangulation tolerates the duplicate and produces the fill mesh.
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).polygons = {{{
        {0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {5.0, 5.0}, {5.0, 5.0}, {0.0, 10.0}, {0.0, 0.0}}}};
    TriangulateScene(Edit(scene.layers.front()));

    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 3.0, 3.0), kFill) << "inside the body";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 3.0, 9.0), GetSysColor(COLOR_WINDOW))
        << "concave notch stays unfilled";
}

TEST(VectorLayerRenderer, OpenGlRejectsPolygonWithoutFillMesh)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};

    // A triangulation failure leaves the mesh empty while the original
    // rings remain; OpenGL must decline the frame instead of approximating
    // the fill so the coordinator falls back to GDI.
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.front().reset();

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), S_FALSE);
    EXPECT_EQ(
        renderer.GetLastFailureReason(),
        L"The OpenGL backend requires a triangulated fill mesh for "
        L"every polygon; this frame was rendered with GDI.");
}

TEST(VectorLayerRenderer, OpenGlLazilyTriangulatesAndReusesFillMeshes)
{
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    PerformanceCapture diagnostics;

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    ASSERT_EQ(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::PrepareFillMeshes(
            renderer,
            scene),
        S_OK);
    ASSERT_EQ(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::PrepareFillMeshes(
            renderer,
            scene),
        S_OK);

    const mwg::diagnostics::PerformanceSnapshot snapshot =
        mwg::diagnostics::PerformanceDiagnostics::Snapshot();
    EXPECT_EQ(
        snapshot.Timing(
            mwg::diagnostics::PerformanceOperation::PolygonTriangulation).callCount,
        1);
    EXPECT_EQ(
        snapshot.Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        1);
    EXPECT_TRUE(scene.layers.front().scene->fillMeshes.empty());
}

TEST(VectorLayerRenderer, BackgroundPreparationPublishesReadyMeshes)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeRectangleLayer({0.0, 0.0, 10.0, 10.0})});
    Edit(scene.layers.front()).fillMeshes.clear();
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    Access::PrepareFillMeshesInBackground(renderer, scene);
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Pending);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Ready);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 1U);
}

TEST(VectorLayerRenderer, BackgroundPreparationPublishesFailedState)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeFailingPolygonLayer()});
    Edit(scene.layers.front()).fillMeshes.clear();
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Failed);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 0U);
}

TEST(VectorLayerRenderer, BackgroundPreparationDiscardsCancelledLayer)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeRectangleLayer({0.0, 0.0, 10.0, 10.0})});
    Edit(scene.layers.front()).fillMeshes.clear();
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Pending);
    Access::InvalidateLayerSceneCache(renderer, scene.layers.front().layerId);
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::NotStarted);
    EXPECT_FALSE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 0U);
}

TEST(VectorLayerRenderer, InvisiblePolygonFillsDoNotRequireOrPrepareMeshes)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    for (const bool fullyTransparent : {false, true})
    {
        auto scene = MakeMapScene({
            MakeRectangleLayer({20.0, 20.0, 80.0, 70.0})});
        Edit(scene.layers.front()).fillMeshes.clear();
        if (fullyTransparent)
        {
            scene.layers.front().drawingOptions.fillTransparency = 255;
        }
        else
        {
            scene.layers.front().drawingOptions.fillVisible = false;
        }
        mwg::activex::OpenGlVectorLayerRenderer renderer;

        EXPECT_EQ(
            renderer.GetFillMeshReadiness(scene),
            mwg::activex::OpenGlVectorLayerRenderer::FillMeshReadiness::Ready);
        Access::PrepareFillMeshesInBackground(renderer, scene);
        EXPECT_EQ(Access::FillMeshCacheSize(renderer), 0U);
        EXPECT_EQ(
            Access::FillMeshPreparationState(renderer, scene.layers.front()),
            mwg::activex::OpenGlVectorLayerRenderer::
                FillMeshPreparationState::NotStarted);
    }
}

TEST(VectorLayerRenderer, BackgroundPreparationDiscardsReplacedScene)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeRectangleLayer({0.0, 0.0, 10.0, 10.0})});
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::LayerId layerId = scene.layers.front().layerId;
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    Access::PrepareFillMeshesInBackground(renderer, scene);
    scene.layers.front().scene =
        Share(MakeRectangleLayer({20.0, 0.0, 30.0, 10.0}));
    Edit(scene.layers.front()).fillMeshes.clear();
    Access::PrepareFillMeshesInBackground(renderer, scene);

    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(scene.layers.front().layerId, layerId);
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Ready);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 1U);
}

TEST(VectorLayerRenderer, BackgroundPreparationReplacesLowerIdWithoutOverwritingHigherId)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeRectangleLayer({0.0, 0.0, 10.0, 10.0}),
        MakeRectangleLayer({20.0, 0.0, 30.0, 10.0})});
    Edit(scene.layers[0]).fillMeshes.clear();
    Edit(scene.layers[1]).fillMeshes.clear();
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    ASSERT_TRUE(Access::PublishPreparedFillMeshes(renderer));

    scene.layers.resize(1);
    scene.layers.front().scene =
        Share(MakeRectangleLayer({40.0, 0.0, 50.0, 10.0}));
    Edit(scene.layers.front()).fillMeshes.clear();
    Access::PrepareFillMeshesInBackground(renderer, scene);

    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Ready);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 2U);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 2U);
}

TEST(VectorLayerRenderer, BackgroundPreparationRetriesWakeAfterEachFailedPost)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeRectangleLayer({0.0, 0.0, 10.0, 10.0}),
        MakeRectangleLayer({20.0, 0.0, 30.0, 10.0})});
    Edit(scene.layers[0]).fillMeshes.clear();
    Edit(scene.layers[1]).fillMeshes.clear();
    std::atomic_size_t wakeAttempts = 0;
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    renderer.ConfigureFillMeshPreparation(
        CountFailedWake,
        &wakeAttempts);

    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));

    EXPECT_GE(wakeAttempts.load(std::memory_order_relaxed), 2U);
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
}

TEST(VectorLayerRenderer, BackgroundPreparationStopsWakeRetryAfterCancellation)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeRectangleLayer({0.0, 0.0, 10.0, 10.0})});
    Edit(scene.layers.front()).fillMeshes.clear();
    ControlledWake wake;
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    renderer.ConfigureFillMeshPreparation(PostControlledWake, &wake);

    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    Access::InvalidateLayerSceneCache(renderer, scene.layers.front().layerId);

    scene.layers.front().scene =
        Share(MakeRectangleLayer({20.0, 0.0, 30.0, 10.0}));
    Edit(scene.layers.front()).fillMeshes.clear();
    wake.succeeds.store(true, std::memory_order_relaxed);
    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));

    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Ready);
    EXPECT_GE(wake.attempts.load(std::memory_order_relaxed), 2U);
}

TEST(VectorLayerRenderer, BackgroundPreparationContinuesDuringOpenGlRecovery)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeRectangleLayer({0.0, 0.0, 10.0, 10.0})});
    Edit(scene.layers.front()).fillMeshes.clear();
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    Access::SimulateFailedRecovery(renderer, 120, 100);

    Access::PrepareFillMeshesInBackground(renderer, scene);

    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Pending);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Ready);
}

TEST(VectorLayerRenderer, ExplicitOpenGlDoesNotDuplicatePendingBackgroundPreparation)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeRectangleLayer({0.0, 0.0, 10.0, 10.0})});
    Edit(scene.layers.front()).fillMeshes.clear();
    PerformanceCapture diagnostics;
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    Access::PrepareFillMeshesInBackground(renderer, scene);
    ASSERT_EQ(
        Access::FillMeshPreparationState(renderer, scene.layers.front()),
        mwg::activex::OpenGlVectorLayerRenderer::FillMeshPreparationState::Pending);
    EXPECT_EQ(Access::PrepareFillMeshes(renderer, scene), S_FALSE);
    ASSERT_TRUE(Access::WaitForFillMeshPreparation(renderer));
    EXPECT_TRUE(Access::PublishPreparedFillMeshes(renderer));
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        1);
}

TEST(VectorLayerRenderer, OpenGlCachesLazyMeshesPerLayerAcrossSceneChanges)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeRectangleLayer({0.0, 0.0, 10.0, 10.0}),
        MakeRectangleLayer({20.0, 0.0, 30.0, 10.0})});
    Edit(scene.layers[0]).fillMeshes.clear();
    Edit(scene.layers[1]).fillMeshes.clear();
    const mwg::LayerId firstId = scene.layers[0].layerId;
    const mwg::LayerId secondId = scene.layers[1].layerId;
    PerformanceCapture diagnostics;
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    ASSERT_EQ(Access::PrepareFillMeshes(renderer, scene), S_OK);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 2U);
    const std::size_t allLayersBytes =
        Access::CachedGeneratedMeshStorageBytes(renderer);
    EXPECT_GT(allLayersBytes, 0U);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 2U);

    std::swap(scene.layers[0], scene.layers[1]);
    ASSERT_EQ(Access::PrepareFillMeshes(renderer, scene), S_OK);
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        2);

    const std::shared_ptr<const mwg::rendering::VectorRenderScene> hiddenScene =
        scene.layers[1].scene;
    ASSERT_NE(hiddenScene, nullptr);
    scene.skippedLayers.push_back(
        {firstId, mwg::rendering::LayerSkipReason::Hidden, {}});
    scene.layers.erase(scene.layers.begin() + 1);
    ASSERT_EQ(Access::PrepareFillMeshes(renderer, scene), S_OK);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 2U);
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        2);

    scene.skippedLayers.clear();
    ASSERT_EQ(Access::PrepareFillMeshes(renderer, scene), S_OK);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 1U);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 1U);
    EXPECT_LT(
        Access::CachedGeneratedMeshStorageBytes(renderer),
        allLayersBytes);
    EXPECT_EQ(scene.layers.front().layerId, secondId);

    (void)Edit(scene.layers.front());
    ASSERT_EQ(Access::PrepareFillMeshes(renderer, scene), S_OK);
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        3);
    Access::InvalidateLayerSceneCache(renderer, secondId);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 0U);
    ASSERT_EQ(Access::PrepareFillMeshes(renderer, scene), S_OK);
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        4);
}

TEST(VectorLayerRenderer, OpenGlRejectsAnInvalidatedInFlightLayerWithoutClearingOthers)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeFailingPolygonLayer(),
        MakeRectangleLayer({10.0, 0.0, 20.0, 10.0}),
        MakeRectangleLayer({30.0, 0.0, 40.0, 10.0})});
    for (mwg::rendering::LayerRenderScene& layer : scene.layers)
    {
        Edit(layer).fillMeshes.clear();
    }

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    mwg::rendering::MapRenderScene retainedScene;
    retainedScene.layers.push_back(scene.layers[1]);
    retainedScene.layers.push_back(scene.layers[2]);
    ASSERT_EQ(Access::PrepareFillMeshes(renderer, retainedScene), S_OK);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 2U);

    const mwg::LayerId invalidatedId = scene.layers.front().layerId;
    bool callbackRan = false;
    LogHandlerScope reentrantHandler(
        [&renderer, &invalidatedId, &callbackRan](
            const mwg::LogLevel,
            const std::string_view)
        {
            if (!callbackRan)
            {
                callbackRan = true;
                Access::InvalidateLayerSceneCache(renderer, invalidatedId);
            }
        });

    EXPECT_EQ(Access::PrepareFillMeshes(renderer, scene), S_FALSE);
    EXPECT_TRUE(callbackRan);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 2U);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(renderer), 2U);
}

TEST(VectorLayerRenderer, OpenGlSharesLazyMeshesWithTemporaryRenderers)
{
    BitmapSurface surface(240, 201);
    ASSERT_TRUE(surface.IsValid());
    const RECT screenBounds{0, 0, 120, 100};
    const RECT scaledBounds{0, 0, 240, 201};
    const auto screenViewport = FitViewport(screenBounds);
    const auto scaledViewport = FitViewport(scaledBounds);

    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const auto probeScene = MakeConvexPolygonScene();
    const HRESULT probeResult = availabilityProbe.Draw(
        surface.Get(),
        screenBounds,
        probeScene,
        screenViewport);
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    auto normalFirstScene = MakeConvexPolygonScene();
    Edit(normalFirstScene.layers.front()).fillMeshes.clear();
    auto temporaryFirstScene = MakeConvexPolygonScene();
    Edit(temporaryFirstScene.layers.front()).fillMeshes.clear();
    PerformanceCapture diagnostics;
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            screenBounds,
            normalFirstScene,
            screenViewport),
        S_OK);
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            scaledBounds,
            normalFirstScene,
            scaledViewport,
            false),
        S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), scaledViewport, 5.0, 5.0), kFill);
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            screenBounds,
            normalFirstScene,
            screenViewport),
        S_OK);

    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            scaledBounds,
            temporaryFirstScene,
            scaledViewport,
            false),
        S_OK);
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            screenBounds,
            temporaryFirstScene,
            screenViewport),
        S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), screenViewport, 5.0, 5.0), kFill);

    const auto snapshot = mwg::diagnostics::PerformanceDiagnostics::Snapshot();
    EXPECT_EQ(
        snapshot.Timing(
            mwg::diagnostics::PerformanceOperation::PolygonTriangulation).callCount,
        2);
}

TEST(VectorLayerRenderer, OpenGlLazyTriangulationFailureFallsBackAndPreservesOutlines)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::MapRenderScene scene =
        MakeMapScene({MakeFailingPolygonLayer()});
    Edit(scene.layers.front()).fillMeshes.clear();
    const auto viewport = FitViewport(bounds, {-3.0, -3.0, 3.0, 3.0});
    PerformanceCapture diagnostics;
    LogHandlerScope throwingLogHandler(
        [](const mwg::LogLevel, const std::string_view)
        {
            throw std::runtime_error("Test GDAL logger failure");
        });

    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    mwg::activex::OpenGlVectorLayerRenderer cacheProbe;
    ASSERT_EQ(
        Access::PrepareFillMeshes(cacheProbe, scene),
        S_FALSE);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(cacheProbe), 0U);
    ASSERT_EQ(
        Access::PrepareFillMeshes(cacheProbe, scene),
        S_FALSE);
    EXPECT_EQ(Access::CachedGeneratedMeshStorage(cacheProbe), 0U);

    EXPECT_TRUE(
        Access::IsSceneSupported(
            scene,
            mwg::activex::VectorRenderMode::Outline));

    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        FitViewport(bounds));
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::activex::VectorLayerRenderer renderer;
    // The explicit OpenGL preference drives the lazy triangulation path that
    // this test exercises; Automatic would paint the pending-mesh frame with
    // GDI without attempting OpenGL.
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_GT(CountPixels(surface.Get(), bounds, kOutline), 0U);

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Outline),
        S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::OpenGL);
    EXPECT_GT(CountPixels(surface.Get(), bounds, kOutline), 0U);

    const mwg::diagnostics::PerformanceSnapshot snapshot =
        mwg::diagnostics::PerformanceDiagnostics::Snapshot();
    EXPECT_EQ(
        snapshot.Counter(
            mwg::diagnostics::PerformanceCounter::TriangulationFailures),
        2);
}

TEST(VectorLayerRenderer, SnapshotsSceneAcrossReentrantTriangulationCallback)
{
    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const auto viewport = FitViewport(bounds, {-3.0, -3.0, 3.0, 3.0});

    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        FitViewport(bounds));
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::rendering::MapRenderScene scene = MakeMapScene({
        MakeFailingPolygonLayer(),
        MakeRectangleLayer({-2.0, -2.0, -0.5, -0.5})});
    Edit(scene.layers.front()).fillMeshes.clear();
    bool callbackRan = false;
    mwg::activex::VectorLayerRenderer renderer;
    // The explicit OpenGL preference drives the lazy triangulation whose
    // reentrant logging callback this test relies on; Automatic would paint
    // the pending-mesh frame with GDI without attempting OpenGL.
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    LogHandlerScope reentrantHandler(
        [&scene, &callbackRan, &renderer](
            const mwg::LogLevel,
            const std::string_view)
        {
            if (!callbackRan)
            {
                callbackRan = true;
                scene.layers.clear();
                renderer.InvalidateSceneCache();
            }
        });

    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_TRUE(callbackRan);
    EXPECT_TRUE(scene.layers.empty());
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_GT(CountPixels(surface.Get(), bounds, kFill), 0U)
        << "The retained scene still paints the second polygon";
}

TEST(VectorLayerRenderer, OpenGlDrawsOutlinesWithoutFillMeshes)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport = FitViewport(bounds);

    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(
            scene,
            mwg::activex::VectorRenderMode::Outline));

    BitmapSurface probeSurface(120, 100);
    ASSERT_TRUE(probeSurface.IsValid());
    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        probeSurface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        viewport);
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result = renderer.Draw(
        surface.Get(),
        bounds,
        scene,
        viewport,
        true,
        mwg::activex::VectorRenderMode::Outline);
    ASSERT_EQ(result, S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), GetSysColor(COLOR_WINDOW));

    std::size_t outlinePixels = 0;
    for (int y = 0; y < bounds.bottom; ++y)
    {
        for (int x = 0; x < bounds.right; ++x)
        {
            outlinePixels +=
                GetPixel(surface.Get(), x, y) == kOutline;
        }
    }
    EXPECT_GT(outlinePixels, 0U);
}

TEST(VectorLayerRenderer, GdiDrawsOutlinesWithoutFillMeshes)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.clear();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Outline),
        S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), GetSysColor(COLOR_WINDOW));

    std::size_t outlinePixels = 0;
    for (int y = 0; y < bounds.bottom; ++y)
    {
        for (int x = 0; x < bounds.right; ++x)
        {
            outlinePixels +=
                GetPixel(surface.Get(), x, y) == kOutline;
        }
    }
    EXPECT_GT(outlinePixels, 0U);
}

TEST(VectorLayerRenderer, SelfIntersectingRingUsesGdiFallback)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(
        FillRect(
            surface.Get(),
            &bounds,
            GetSysColorBrush(COLOR_WINDOW)),
        0);

    const mwg::rendering::MapRenderScene scene = MakeMapScene({{
        mwg::Extent{-3.0, -3.0, 3.0, 3.0},
        0,
        0,
        {{{{0.0, 3.0}, {2.0, -3.0}, {-3.0, 1.0}, {3.0, 1.0}, {-2.0, -3.0}, {0.0, 3.0}}}}}});

    const auto viewport = FitViewport(bounds, {-3.0, -3.0, 3.0, 3.0});
    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    EXPECT_EQ(
        openGlRenderer.Draw(surface.Get(), bounds, scene, viewport),
        S_FALSE);

    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(
        mwg::activex::VectorRenderBackendPreference::OpenGL);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        renderer.GetActiveBackend(),
        mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_GT(CountPixels(surface.Get(), bounds, kFill), 0U);
}

TEST(VectorLayerRenderer, OpenGlRejectsTheFrameWhenAnyLayerHasNoFillMesh)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    Edit(scene.layers.back()).fillMeshes.front().reset();

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    EXPECT_EQ(
        renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds, kTwoLayerExtent)),
        S_FALSE);
    EXPECT_EQ(
        renderer.GetLastFailureReason(),
        L"The OpenGL backend requires a triangulated fill mesh for "
        L"every polygon; this frame was rendered with GDI.");
}

TEST(VectorLayerRenderer, FailsWithoutDrawingNonFiniteCoordinates)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).polygons.AppendPolygon(
        {{{1.0, 1.0}, {std::numeric_limits<double>::quiet_NaN(), 5.0}, {9.0, 9.0}, {1.0, 1.0}}});
    TriangulateScene(Edit(scene.layers.front()));

    mwg::activex::VectorLayerRenderer renderer;
    EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), E_INVALIDARG);
    EXPECT_FALSE(renderer.GetActiveBackend().has_value());
    ASSERT_EQ(renderer.GetFailedLayers().size(), 1U);
    EXPECT_EQ(renderer.GetFailedLayers().front(), mwg::LayerId{1});
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), RGB(0, 0, 0));
}

TEST(VectorLayerRenderer, AFrameNotRenderedBeforeAnyDrawKeepsTheInitialStatus)
{
    mwg::activex::VectorLayerRenderer renderer;
    renderer.MarkFrameNotRendered(L"There are no layers to render.");
    EXPECT_FALSE(renderer.GetActiveBackend().has_value());
    EXPECT_EQ(renderer.GetDiagnostic(), L"Rendering has not been attempted.");
    EXPECT_TRUE(renderer.GetFailedLayers().empty());
}

TEST(VectorLayerRenderer, AFrameNotRenderedAfterAFailedFrameReplacesItsStatus)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).polygons.AppendPolygon(
        {{{1.0, 1.0}, {std::numeric_limits<double>::quiet_NaN(), 5.0}, {9.0, 9.0}, {1.0, 1.0}}});
    TriangulateScene(Edit(scene.layers.front()));

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), E_INVALIDARG);
    ASSERT_EQ(renderer.GetFailedLayers().size(), 1U);

    renderer.MarkFrameNotRendered(L"There are no layers to render.");
    EXPECT_FALSE(renderer.GetActiveBackend().has_value());
    EXPECT_EQ(renderer.GetDiagnostic(), L"There are no layers to render.");
    EXPECT_TRUE(renderer.GetFailedLayers().empty());
}

TEST(VectorLayerRenderer, SkipsOnlyTheLayerThatCannotBeDrawn)
{
    BitmapSurface surface(200, 120);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 200, 120};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    Edit(scene.layers.front()).polygons.AppendPolygon(
        {{{0.0, 0.0}, {std::numeric_limits<double>::infinity(), 1.0}, {1.0, 1.0}, {0.0, 0.0}}});
    TriangulateScene(Edit(scene.layers.front()));
    const mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(
        renderer.GetDiagnostic(),
        L"GDI could not draw one or more layers; the other layers were drawn.");
    ASSERT_EQ(renderer.GetFailedLayers().size(), 1U);
    EXPECT_EQ(renderer.GetFailedLayers().front(), mwg::LayerId{1});
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 1.0, 1.0), GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 9.0, 4.0), kFill);
}

TEST(VectorLayerRenderer, ReportsALayerWithoutASceneAndDrawsTheOthers)
{
    BitmapSurface surface(200, 120);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 200, 120};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    scene.layers.front().scene.reset();
    const mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);

    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    ASSERT_EQ(renderer.GetFailedLayers().size(), 1U);
    EXPECT_EQ(renderer.GetFailedLayers().front(), mwg::LayerId{1});
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 1.0, 1.0), GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 9.0, 4.0), kFill);
}

TEST(VectorLayerRenderer, OpenGlRendersPolygonWithInteriorRing)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    AddInteriorRing(scene,
        {{3.0, 3.0}, {3.0, 7.0}, {7.0, 7.0}, {7.0, 3.0}, {3.0, 3.0}});
    TriangulateScene(Edit(scene.layers.front()));

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), S_OK);
    if (renderer.GetActiveBackend() != mwg::activex::VectorRenderBackendKind::OpenGL)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    EXPECT_EQ(GetPixel(surface.Get(), 30, 50), kFill);
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, FallsBackToGdiWhenAPolygonHasNoFillMesh)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).fillMeshes.front().reset();

    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), S_OK);
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(
        renderer.GetDiagnostic(),
        L"The OpenGL backend requires a triangulated fill mesh for "
        L"every polygon; this frame was rendered with GDI.");
}

TEST(VectorLayerRenderer, GdiOpaqueFillUsesAlternateModeForInteriorRings)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    AddInteriorRing(
        scene,
        {{3.0, 3.0}, {7.0, 3.0}, {7.0, 7.0},
         {3.0, 7.0}, {3.0, 3.0}});
    scene.layers[0].drawingOptions.fillTransparency = 0;
    scene.layers[0].drawingOptions.outlineVisible = false;
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 5.0), kFill);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 5.0, 5.0),
        GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, GdiFallbackRendersConcaveHoledPolygonFromRings)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    // A scene whose only polygon has no triangulated mesh: the coordinator
    // must fall back to GDI, which fills the concave shape from the original
    // rings and leaves the concave indentation and the interior ring empty.
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 0.0, 10.0, 10.0};
    layer.sourceFeatureCount = 1;
    layer.polygons = {{
        {{0.0, 0.0}, {10.0, 0.0}, {10.0, 4.0}, {4.0, 4.0}, {4.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}},
        {{1.0, 1.0}, {1.0, 3.0}, {3.0, 3.0}, {3.0, 1.0}, {1.0, 1.0}},
    }};
    layer.fillMeshes.push_back(std::nullopt);
    mwg::rendering::MapRenderScene scene;
    scene.layers.push_back({mwg::LayerId{1}, Share(std::move(layer))});

    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::VectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);

    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 2.0), kFill) << "lower arm";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 7.0), kFill) << "left arm";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 7.0), GetSysColor(COLOR_WINDOW))
        << "concave indentation stays unfilled";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), GetSysColor(COLOR_WINDOW))
        << "interior ring stays unfilled";

    // A later mesh-complete frame must select OpenGL again when the backend
    // is available, so a coordinator that permanently stops trying OpenGL
    // after one missing-mesh frame cannot pass. Probe availability
    // independently of the coordinator, as
    // UsesOpenGlForConvexPolygonWhenAvailable does.
    const mwg::rendering::MapRenderScene meshScene = MakeConvexPolygonScene();
    mwg::activex::OpenGlVectorLayerRenderer openGlProbe;
    const HRESULT probeResult = openGlProbe.Draw(surface.Get(), bounds, meshScene, viewport);
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, meshScene, viewport), S_OK);
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::OpenGL);
}

TEST(VectorLayerRenderer, OpenGlFillSupportRequiresAMeshForEveryPolygon)
{
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(scene));

    // No meshes at all; fill support can prepare them lazily.
    mwg::rendering::MapRenderScene withoutMeshes = MakeConvexPolygonScene();
    Edit(withoutMeshes.layers.front()).fillMeshes.clear();
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(
            withoutMeshes));
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(
            withoutMeshes,
            mwg::activex::VectorRenderMode::Outline));

    // A triangulation failure for one polygon rejects the whole frame.
    mwg::rendering::MapRenderScene nullMesh = MakeConvexPolygonScene();
    Edit(nullMesh.layers.front()).fillMeshes.front().reset();
    EXPECT_FALSE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(nullMesh));
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(
            nullMesh,
            mwg::activex::VectorRenderMode::Outline));

    // Non-finite coordinates stay unsupported regardless of the mesh.
    mwg::rendering::MapRenderScene nonFinite = MakeConvexPolygonScene();
    Edit(nonFinite.layers.front()).polygons.Coordinates().front().x =
        std::numeric_limits<double>::infinity();
    EXPECT_FALSE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(nonFinite));
    EXPECT_FALSE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(
            nonFinite,
            mwg::activex::VectorRenderMode::Outline));
}

TEST(VectorLayerRenderer, OpenGlOnlyTriangulatesPolygonsWithVisibleFills)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    const RECT bounds{0, 0, 120, 100};
    const mwg::Viewport viewport = FitViewport(bounds);
    auto scene = MakeCategorizedScene();
    mwg::rendering::VectorRenderScene& layer =
        Edit(scene.layers.front());
    layer.polygons = {
        {{{1.0, 1.0}, {3.0, 1.0}, {3.0, 3.0},
          {1.0, 3.0}, {1.0, 1.0}}},
        {{{7.0, 1.0}, {9.0, 3.0}, {7.0, 3.0},
          {9.0, 1.0}, {7.0, 1.0}}}};
    layer.styles[1].fillVisible = false;
    layer.styles[1].outlineVisible = true;
    layer.styles[1].outlineWidth = 2;
    layer.fillMeshes.clear();

    EXPECT_TRUE(Access::IsSceneSupported(scene));
    for (const bool disableGpuBuffers : {false, true})
    {
        BitmapSurface surface(120, 100);
        ASSERT_TRUE(surface.IsValid());
        ASSERT_NE(
            FillRect(
                surface.Get(),
                &bounds,
                GetSysColorBrush(COLOR_WINDOW)),
            0);
        mwg::activex::OpenGlVectorLayerRenderer renderer;
        const HRESULT warmUp = renderer.WarmUp(120, 100);
        if (warmUp == S_FALSE)
        {
            GTEST_SKIP()
                << "OpenGL vector rendering is unavailable on this host.";
        }
        ASSERT_EQ(warmUp, S_OK);
        if (disableGpuBuffers)
        {
            Access::DisableGpuBuffers(renderer);
        }
        EXPECT_EQ(
            renderer.Draw(surface.Get(), bounds, scene, viewport),
            S_OK);
    }
}

TEST(VectorLayerRenderer, OpenGlSupportsConcaveMultipartAndHoledScenes)
{
    mwg::rendering::VectorRenderScene multipart;
    multipart.extent = {0.0, 0.0, 10.0, 10.0};
    multipart.sourceFeatureCount = 2;
    multipart.polygons = {
        // L-shaped concave polygon.
        {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 4.0}, {4.0, 4.0}, {4.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}}},
        // Rectangle with two interior rings.
        {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}},
         {{2.0, 2.0}, {2.0, 4.0}, {4.0, 4.0}, {4.0, 2.0}, {2.0, 2.0}},
         {{6.0, 6.0}, {6.0, 8.0}, {8.0, 8.0}, {8.0, 6.0}, {6.0, 6.0}}}};
    TriangulateScene(multipart);

    const mwg::rendering::MapRenderScene scene =
        MakeMapScene({multipart, MakeRectangleLayer({20.0, 20.0, 30.0, 30.0})});
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(scene));

    // A malformed mesh reference also rejects the scene.
    mwg::rendering::MapRenderScene broken = scene;
    Edit(broken.layers.front()).fillMeshes.front()->indices.resize(4);
    EXPECT_FALSE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(broken));
    EXPECT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(
            broken,
            mwg::activex::VectorRenderMode::Outline));
}

TEST(VectorLayerRenderer, OpenGlLazyComplexMeshesSurviveModesNavigationAndRemoval)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(240, 180);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 240, 180};

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 0.0, 22.0, 10.0};
    layer.sourceFeatureCount = 2;
    layer.polygons = {
        {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 4.0}, {4.0, 4.0},
          {4.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}}},
        {{{12.0, 0.0}, {22.0, 0.0}, {22.0, 10.0}, {12.0, 10.0},
          {12.0, 0.0}},
         {{15.0, 3.0}, {15.0, 7.0}, {19.0, 7.0}, {19.0, 3.0},
          {15.0, 3.0}}}};
    mwg::rendering::MapRenderScene scene;
    scene.layers.push_back({mwg::LayerId{1}, Share(std::move(layer))});
    mwg::Viewport viewport = FitViewport(bounds, {0.0, 0.0, 22.0, 10.0});

    mwg::activex::OpenGlVectorLayerRenderer availabilityProbe;
    const HRESULT probeResult = availabilityProbe.Draw(
        surface.Get(),
        bounds,
        MakeConvexPolygonScene(),
        FitViewport(bounds));
    if (probeResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(probeResult, S_OK);

    PerformanceCapture diagnostics;
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    const HRESULT first =
        renderer.Draw(surface.Get(), bounds, scene, viewport);
    ASSERT_EQ(first, S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), kFill);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 7.0), GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 13.0, 2.0), kFill);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 17.0, 5.0),
        GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 1U);
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        2);
    EXPECT_TRUE(scene.layers.front().scene->fillMeshes.empty());

    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_TRUE(viewport.Pan(0.5, 0.25));
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Outline),
        S_OK);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 2.0, 2.0),
        GetSysColor(COLOR_WINDOW));
    EXPECT_GT(CountPixels(surface.Get(), bounds, kOutline), 0U);

    ASSERT_TRUE(viewport.Zoom(2.0));
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 8.0, 2.0), kFill);
    EXPECT_EQ(
        MapPixel(surface.Get(), viewport, 17.0, 5.0),
        GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        2);

    Access::InvalidateLayerSceneCache(renderer, scene.layers.front().layerId);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(
        mwg::diagnostics::PerformanceDiagnostics::Snapshot().Counter(
            mwg::diagnostics::PerformanceCounter::PolygonsTriangulated),
        4);

    scene.layers.clear();
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::FillMeshCacheSize(renderer), 0U);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 0U);
}

TEST(VectorLayerRenderer, OpenGlRendersLShapedPolygon)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).polygons = {{{
        {0.0, 0.0}, {10.0, 0.0}, {10.0, 4.0}, {4.0, 4.0}, {4.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}}}};
    TriangulateScene(Edit(scene.layers.front()));

    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 2.0), kFill) << "lower arm";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 7.0), kFill) << "left arm";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 7.0), GetSysColor(COLOR_WINDOW))
        << "indentation stays unfilled";
}

TEST(VectorLayerRenderer, OpenGlRendersPolygonWithMultipleInteriorRings)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    AddInteriorRing(scene, {{2.0, 2.0}, {2.0, 4.0}, {4.0, 4.0}, {4.0, 2.0}, {2.0, 2.0}});
    AddInteriorRing(scene, {{6.0, 6.0}, {6.0, 8.0}, {8.0, 8.0}, {8.0, 6.0}, {6.0, 6.0}});
    TriangulateScene(Edit(scene.layers.front()));

    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 3.0, 3.0), GetSysColor(COLOR_WINDOW))
        << "first hole stays unfilled";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 7.0), GetSysColor(COLOR_WINDOW))
        << "second hole stays unfilled";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 5.0, 5.0), kFill) << "between the holes";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 1.0, 5.0), kFill) << "beside the first hole";
}

TEST(VectorLayerRenderer, OpenGlRendersMultipartPolygonAndOutlinesFollowRings)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 120, 100, BLACKNESS));
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::VectorRenderScene multipart;
    multipart.extent = {0.0, 0.0, 10.0, 10.0};
    multipart.sourceFeatureCount = 2;
    multipart.polygons = {
        {{{0.0, 0.0}, {6.0, 0.0}, {6.0, 6.0}, {0.0, 6.0}, {0.0, 0.0}}},
        {{{4.0, 4.0}, {10.0, 4.0}, {10.0, 10.0}, {4.0, 10.0}, {4.0, 4.0}},
         {{6.0, 6.0}, {6.0, 8.0}, {8.0, 8.0}, {8.0, 6.0}, {6.0, 6.0}}}};
    const mwg::rendering::MapRenderScene scene = MakeMapScene({multipart});

    const mwg::Viewport viewport = FitViewport(bounds);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 2.0, 2.0), kFill) << "first component";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 9.0, 5.0), kFill) << "second component body";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 7.0, 7.0), GetSysColor(COLOR_WINDOW))
        << "hole of the second component";
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 8.0, 2.0), GetSysColor(COLOR_WINDOW))
        << "gap between the components";
}

TEST(VectorLayerRenderer, OpenGlDoesNotDrawInternalTriangleEdges)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT result = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);

    // A convex quad triangulates into two triangles whose diagonal crosses
    // the polygon interior. Only the original ring may be outlined, so no
    // interior pixel may have the outline color.
    for (double t = 0.15; t < 0.9; t += 0.1)
    {
        for (const mwg::rendering::Point diagonal :
                 {mwg::rendering::Point{1.0 + 8.0 * t, 1.0 + 8.0 * t},
                  mwg::rendering::Point{1.0 + 8.0 * t, 9.0 - 8.0 * t}})
        {
            const auto screen = viewport.MapToScreen({diagonal.x, diagonal.y});
            ASSERT_TRUE(screen.has_value());
            const auto pixel = mwg::ToPixel(*screen);
            ASSERT_TRUE(pixel.has_value());
            for (int dy = -1; dy <= 1; ++dy)
            {
                for (int dx = -1; dx <= 1; ++dx)
                {
                    EXPECT_NE(GetPixel(surface.Get(), pixel->x + dx, pixel->y + dy), kOutline)
                        << "diagonal point (" << diagonal.x << ", " << diagonal.y << ")";
                }
            }
        }
    }
}

TEST(VectorLayerRenderer, GdiAndOpenGlAgreeOnConcaveHoledScene)
{
    BitmapSurface gdiSurface(120, 100);
    BitmapSurface openGlSurface(120, 100);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_TRUE(openGlSurface.IsValid());
    const RECT bounds{0, 0, 120, 100};

    mwg::rendering::VectorRenderScene layer;
    layer.extent = {0.0, 0.0, 10.0, 10.0};
    layer.sourceFeatureCount = 2;
    layer.polygons = {
        {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 4.0}, {4.0, 4.0}, {4.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}}},
        {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {0.0, 10.0}, {0.0, 0.0}},
         {{3.0, 3.0}, {3.0, 7.0}, {7.0, 7.0}, {7.0, 3.0}, {3.0, 3.0}}}};
    const mwg::rendering::MapRenderScene scene = MakeMapScene({layer});
    const mwg::Viewport viewport = FitViewport(bounds);

    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_NE(FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_EQ(gdi.Draw(gdiSurface.Get(), bounds, scene, viewport), S_OK);

    mwg::activex::OpenGlVectorLayerRenderer openGl;
    const HRESULT result = openGl.Draw(openGlSurface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);

    // Sample points on a coarse grid that stays at least one map unit from
    // every polygon and hole boundary; both backends must classify them
    // identically.
    for (double y = 2.0; y <= 8.0; y += 3.0)
    {
        for (double x = 2.0; x <= 8.0; x += 3.0)
        {
            const auto screen = viewport.MapToScreen({x, y});
            ASSERT_TRUE(screen.has_value());
            const auto pixel = mwg::ToPixel(*screen);
            ASSERT_TRUE(pixel.has_value());
            EXPECT_EQ(GetPixel(gdiSurface.Get(), pixel->x, pixel->y),
                      GetPixel(openGlSurface.Get(), pixel->x, pixel->y))
                << "map point (" << x << ", " << y << ")";
        }
    }
}

TEST(VectorLayerRenderer, FlatSceneCopyPreservesPixelsAfterTheOriginalIsReleased)
{
    BitmapSurface originalGdi(120, 100);
    BitmapSurface copiedGdi(120, 100);
    BitmapSurface originalOpenGl(120, 100);
    BitmapSurface copiedOpenGl(120, 100);
    ASSERT_TRUE(originalGdi.IsValid());
    ASSERT_TRUE(copiedGdi.IsValid());
    ASSERT_TRUE(originalOpenGl.IsValid());
    ASSERT_TRUE(copiedOpenGl.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const auto viewport = FitViewport(bounds);
    auto source = MakeMapScene({
        MakeRectangleLayer({1, 1, 9, 9}), MakeRectangleLayer({7, 7, 10, 10})});
    AddInteriorRing(source, {{3, 3}, {3, 6}, {6, 6}, {6, 3}, {3, 3}});
    TriangulateScene(Edit(source.layers.front()));
    ASSERT_TRUE(
        mwg::activex::testing::OpenGlVectorLayerRendererTestAccess::IsSceneSupported(source));
    ASSERT_NE(FillRect(originalGdi.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_NE(FillRect(copiedGdi.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::activex::GdiVectorLayerRenderer gdi;
    mwg::activex::OpenGlVectorLayerRenderer openGl;
    ASSERT_EQ(gdi.Draw(originalGdi.Get(), bounds, source, viewport), S_OK);
    const HRESULT firstOpenGl = openGl.Draw(originalOpenGl.Get(), bounds, source, viewport);
    ASSERT_TRUE(firstOpenGl == S_OK || firstOpenGl == S_FALSE) << firstOpenGl;

    auto copy = source;
    source = {};
    ASSERT_EQ(gdi.Draw(copiedGdi.Get(), bounds, copy, viewport), S_OK);
    if (firstOpenGl == S_OK)
    {
        ASSERT_EQ(openGl.Draw(copiedOpenGl.Get(), bounds, copy, viewport), S_OK);
    }

    std::size_t gdiDifferences = 0;
    std::size_t openGlDifferences = 0;
    for (int y = 0; y < 100; ++y)
    {
        for (int x = 0; x < 120; ++x)
        {
            gdiDifferences += GetPixel(originalGdi.Get(), x, y) != GetPixel(copiedGdi.Get(), x, y);
            if (firstOpenGl == S_OK)
            {
                openGlDifferences +=
                    GetPixel(originalOpenGl.Get(), x, y) != GetPixel(copiedOpenGl.Get(), x, y);
            }
        }
    }
    EXPECT_EQ(gdiDifferences, 0U);
    EXPECT_EQ(openGlDifferences, 0U);
}

TEST(VectorLayerRenderer, HonorsCpuPreferenceAndReportsTheSelectedBackend)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    mwg::activex::VectorLayerRenderer renderer;
    renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Gdi);

    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), S_OK);

    EXPECT_EQ(renderer.GetPreference(), mwg::activex::VectorRenderBackendPreference::Gdi);
    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(renderer.GetDiagnostic(), L"GDI was selected by the rendering preference.");
}

TEST(VectorLayerRenderer, FallsBackToCpuWhenOpenGlStagingBudgetIsExceeded)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 5000, 5000};
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    mwg::activex::VectorLayerRenderer renderer;

    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, FitViewport(bounds)), S_OK);

    EXPECT_EQ(renderer.GetActiveBackend(), mwg::activex::VectorRenderBackendKind::Gdi);
    EXPECT_EQ(
        renderer.GetDiagnostic(),
        L"The OpenGL frame exceeds the 64 MiB CPU staging-buffer budget.");
}

TEST(VectorLayerRenderer, AppliesDetectedFramebufferLimitWithoutRequiringOpenGl)
{
    EXPECT_FALSE(mwg::activex::OpenGlVectorLayerRenderer::GetTargetRejectionReason(
        1280,
        720,
        4096,
        4096).has_value());

    const auto framebufferRejection =
        mwg::activex::OpenGlVectorLayerRenderer::GetTargetRejectionReason(
        2048,
        720,
        1024,
        4096);
    ASSERT_TRUE(framebufferRejection.has_value());
    EXPECT_EQ(
        *framebufferRejection,
        L"The OpenGL target exceeds the detected maximum framebuffer or viewport size.");

    // A viewport limit smaller than the renderbuffer limit must also reject.
    EXPECT_TRUE(mwg::activex::OpenGlVectorLayerRenderer::GetTargetRejectionReason(
        1024,
        900,
        4096,
        800).has_value());
}

TEST(VectorLayerRenderer, SharedTransformMatchesTheCoreViewport)
{
    mwg::Viewport viewport(120, 100);
    viewport.SetView({5.0, 5.0}, 0.125);
    const auto transform = mwg::activex::ViewTransform::Create(viewport);
    ASSERT_TRUE(transform.has_value());

    const mwg::rendering::Point points[] = {
        {5.0, 5.0}, {0.0, 10.0}, {10.0, 0.0}, {-3.25, 7.5}, {1.0e6, -1.0e6}};
    for (const mwg::rendering::Point& point : points)
    {
        const auto expected = viewport.MapToScreen({point.x, point.y});
        ASSERT_TRUE(expected.has_value());
        EXPECT_DOUBLE_EQ(transform->ToDeviceX(point), expected->x);
        EXPECT_DOUBLE_EQ(transform->ToDeviceY(point), expected->y);
    }
    EXPECT_DOUBLE_EQ(transform->ToDeviceX({5.0, 5.0}), 60.0);
    EXPECT_DOUBLE_EQ(transform->ToDeviceY({5.0, 5.0}), 50.0);
    EXPECT_DOUBLE_EQ(transform->ToDeviceX({0.0, 10.0}), 20.0);
    EXPECT_DOUBLE_EQ(transform->ToDeviceY({0.0, 10.0}), 10.0);
}

TEST(VectorLayerRenderer, SharedTransformRequiresAValidViewport)
{
    EXPECT_FALSE(mwg::activex::ViewTransform::Create(mwg::Viewport{}).has_value());
    EXPECT_FALSE(mwg::activex::ViewTransform::Create(mwg::Viewport(120, 100)).has_value());

    mwg::Viewport zeroWidth(0, 100);
    zeroWidth.SetView({0.0, 0.0}, 1.0);
    EXPECT_FALSE(mwg::activex::ViewTransform::Create(zeroWidth).has_value());
}

TEST(VectorLayerRenderer, BackendsRejectAViewportThatDoesNotMatchTheBounds)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    const mwg::rendering::MapRenderScene scene = MakeConvexPolygonScene();
    const mwg::Viewport otherSize = FitViewport({0, 0, 100, 100});

    mwg::activex::GdiVectorLayerRenderer gdi;
    EXPECT_EQ(gdi.Draw(surface.Get(), bounds, scene, otherSize), E_INVALIDARG);
    EXPECT_EQ(gdi.Draw(surface.Get(), bounds, scene, mwg::Viewport(120, 100)), E_INVALIDARG);

    mwg::activex::OpenGlVectorLayerRenderer openGl;
    EXPECT_EQ(openGl.Draw(surface.Get(), bounds, scene, otherSize), E_INVALIDARG);
    EXPECT_EQ(
        openGl.GetLastFailureReason(),
        L"The viewport is not valid or does not match the OpenGL target size.");
}

TEST(VectorLayerRenderer, DrawsAnEmptySceneAsBackgroundOnly)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    mwg::activex::GdiVectorLayerRenderer gdi;
    EXPECT_EQ(gdi.Draw(surface.Get(), bounds, {}, FitViewport(bounds)), S_OK);
    EXPECT_TRUE(gdi.GetFailedLayers().empty());
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, GdiDrawsLayersWithDifferentExtentsThroughOneViewport)
{
    BitmapSurface surface(200, 120);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 200, 120};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    const mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);

    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(gdi.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_TRUE(gdi.GetFailedLayers().empty());
    ExpectTwoLayerPixels(surface.Get(), viewport);

    // Moving the shared view moves both layers by the same amount.
    mwg::Viewport moved = viewport;
    moved.SetView({viewport.Center()->x + 1.5, viewport.Center()->y - 0.5}, *viewport.Resolution());
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_EQ(gdi.Draw(surface.Get(), bounds, scene, moved), S_OK);
    ExpectTwoLayerPixels(surface.Get(), moved);
}

TEST(VectorLayerRenderer, GdiAndOpenGlDrawMultipleLayersAtTheSameViewportPositions)
{
    BitmapSurface gdiSurface(200, 120);
    BitmapSurface openGlSurface(200, 120);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_TRUE(openGlSurface.IsValid());
    const RECT bounds{0, 0, 200, 120};
    ASSERT_NE(FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    const mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);

    mwg::activex::GdiVectorLayerRenderer gdiRenderer;
    ASSERT_EQ(gdiRenderer.Draw(gdiSurface.Get(), bounds, scene, viewport), S_OK);

    mwg::activex::OpenGlVectorLayerRenderer openGlRenderer;
    const HRESULT openGlResult =
        openGlRenderer.Draw(openGlSurface.Get(), bounds, scene, viewport);
    if (openGlResult == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(openGlResult, S_OK);
    ExpectTwoLayerPixels(openGlSurface.Get(), viewport);
    ExpectTwoLayerPixels(gdiSurface.Get(), viewport);
}

TEST(VectorLayerRenderer, DrawsIntoBoundsWithAnOffsetOrigin)
{
    BitmapSurface surface(220, 140);
    ASSERT_TRUE(surface.IsValid());
    const RECT surfaceBounds{0, 0, 220, 140};
    ASSERT_NE(FillRect(surface.Get(), &surfaceBounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    const RECT bounds{20, 20, 220, 140};
    const mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);

    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_EQ(gdi.Draw(surface.Get(), bounds, MakeTwoLayerScene(), viewport), S_OK);

    const auto first = mwg::ToPixel(*viewport.MapToScreen({1.0, 1.0}));
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(GetPixel(surface.Get(), first->x + 20, first->y + 20), kFill);
    EXPECT_EQ(GetPixel(surface.Get(), 10, 10), GetSysColor(COLOR_WINDOW));
}

TEST(VectorLayerRenderer, GdiClipsCrossingPolygonsAndRestoresTheHostClip)
{
    for (const bool hasHostClip : {false, true})
    {
        SCOPED_TRACE(hasHostClip);
        BitmapSurface surface(200, 160);
        ASSERT_TRUE(surface.IsValid());
        ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 200, 160, WHITENESS));
        if (hasHostClip)
        {
            ASSERT_NE(IntersectClipRect(surface.Get(), 20, 20, 120, 150), ERROR);
        }
        RECT originalClip{};
        ASSERT_NE(GetClipBox(surface.Get(), &originalClip), ERROR);

        const RECT bounds{40, 30, 160, 130};
        mwg::Viewport viewport(120, 100);
        viewport.SetView({60.0, 50.0}, 1.0);
        const auto scene = MakeMapScene({MakeRectangleLayer({-50.0, -50.0, 170.0, 150.0})});
        mwg::activex::GdiVectorLayerRenderer gdi;
        ASSERT_EQ(gdi.Draw(surface.Get(), bounds, scene, viewport), S_OK);

        RECT restoredClip{};
        ASSERT_NE(GetClipBox(surface.Get(), &restoredClip), ERROR);
        EXPECT_TRUE(EqualRect(&originalClip, &restoredClip));
        // Remove the host clip so samples can also inspect protected pixels.
        ASSERT_NE(SelectClipRgn(surface.Get(), nullptr), ERROR);
        EXPECT_EQ(GetPixel(surface.Get(), 60, 60), kFill);
        EXPECT_EQ(GetPixel(surface.Get(), 39, 60), RGB(255, 255, 255));
        EXPECT_EQ(GetPixel(surface.Get(), 160, 60), RGB(255, 255, 255));
        EXPECT_EQ(GetPixel(surface.Get(), 60, 29), RGB(255, 255, 255));
        EXPECT_EQ(GetPixel(surface.Get(), 60, 130), RGB(255, 255, 255));
        EXPECT_EQ(GetPixel(surface.Get(), 125, 60), hasHostClip ? RGB(255, 255, 255) : kFill);
    }
}

TEST(VectorLayerRenderer, GdiClipsDistantFiniteRingsBeforeIntegerConversion)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);

    constexpr double distant = 1.0e308;
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-distant, -distant, distant, distant};
    layer.sourceFeatureCount = 1;
    layer.polygons = {{
        {{-distant, -distant}, {distant, -distant}, {distant, distant},
         {-distant, distant}, {-distant, -distant}},
        {{-4.0, -4.0}, {-4.0, 4.0}, {4.0, 4.0}, {4.0, -4.0}, {-4.0, -4.0}}}};
    layer.fillMeshes.push_back(std::nullopt);

    mwg::rendering::MapRenderScene scene;
    scene.layers.push_back({mwg::LayerId{1}, Share(std::move(layer))});
    mwg::Viewport viewport(120, 100);
    viewport.SetView({0.0, 0.0}, 1.0);

    mwg::activex::GdiVectorLayerRenderer renderer;
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_TRUE(renderer.GetFailedLayers().empty());
    EXPECT_EQ(GetPixel(surface.Get(), 60, 50), GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(GetPixel(surface.Get(), 66, 50), kFill);
}

TEST(VectorLayerRenderer, GdiSkipsLayerTraversalWhenTheHostClipDoesNotIntersectBounds)
{
    BitmapSurface surface(160, 160);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_NE(IntersectClipRect(surface.Get(), 140, 140, 160, 160), ERROR);
    RECT originalClip{};
    ASSERT_NE(GetClipBox(surface.Get(), &originalClip), ERROR);
    const RECT bounds{0, 0, 120, 100};
    const mwg::Viewport viewport = FitViewport(bounds);
    auto scene = MakeConvexPolygonScene();
    Edit(scene.layers.front()).polygons.Coordinates().front().x =
        std::numeric_limits<double>::infinity();
    const int saved = SaveDC(surface.Get());
    ASSERT_NE(saved, 0);
    ASSERT_NE(IntersectClipRect(surface.Get(), bounds.left, bounds.top, bounds.right, bounds.bottom),
              ERROR);
    RECT intersection{};
    EXPECT_EQ(GetClipBox(surface.Get(), &intersection), NULLREGION);
    ASSERT_TRUE(RestoreDC(surface.Get(), saved));
    mwg::activex::GdiVectorLayerRenderer renderer;
    EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_TRUE(renderer.GetFailedLayers().empty());
    RECT restoredClip{};
    ASSERT_NE(GetClipBox(surface.Get(), &restoredClip), ERROR);
    EXPECT_TRUE(EqualRect(&originalClip, &restoredClip));
}

TEST(VectorLayerRenderer, GdiAndOpenGlAgreeAtFractionalRectangleEdges)
{
    BitmapSurface gdiSurface(120, 100);
    BitmapSurface openGlSurface(120, 100);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_TRUE(openGlSurface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::Viewport viewport(120, 100);
    viewport.SetView({60.0, 50.0}, 1.0);
    mwg::activex::GdiVectorLayerRenderer gdi;
    mwg::activex::OpenGlVectorLayerRenderer openGl;
    for (const double fraction : {0.25, 0.75})
    {
        const auto scene = MakeMapScene({
            MakeRectangleLayer({20.0 + fraction, 20.0 + fraction,
                                90.0 + fraction, 80.0 + fraction})});
        ASSERT_NE(FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
        ASSERT_EQ(gdi.Draw(gdiSurface.Get(), bounds, scene, viewport), S_OK);
        const HRESULT result = openGl.Draw(openGlSurface.Get(), bounds, scene, viewport);
        if (result == S_FALSE)
        {
            GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
        }
        ASSERT_EQ(result, S_OK);
        for (int offset = -2; offset <= 2; ++offset)
        {
            for (const mwg::PixelPoint pixel : {
                     mwg::PixelPoint{20 + offset, 50}, {90 + offset, 50},
                     {60, 19 + offset}, {60, 79 + offset}})
            {
                EXPECT_EQ(GetPixel(gdiSurface.Get(), pixel.x, pixel.y),
                          GetPixel(openGlSurface.Get(), pixel.x, pixel.y))
                    << pixel.x << ", " << pixel.y << ", fraction " << fraction;
            }
        }
    }
}

TEST(VectorLayerRenderer, OverlappingLayersDrawBottomFirst)
{
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::Viewport viewport(120, 100);
    viewport.SetView({60.0, 50.0}, 1.0);
    auto scene = MakeMapScene({
        MakeRectangleLayer({40.25, 30.25, 80.25, 70.25}),
        MakeRectangleLayer({20.25, 10.25, 100.25, 90.25})});
    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_NE(FillRect(surface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_EQ(gdi.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    // The top layer's fill must cover the bottom layer's outline.
    EXPECT_EQ(GetPixel(surface.Get(), 40, 50), kFill);
    std::swap(scene.layers[0], scene.layers[1]);
    ASSERT_EQ(gdi.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 40, 50), kOutline);

    mwg::activex::OpenGlVectorLayerRenderer openGl;
    const HRESULT result = openGl.Draw(surface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 40, 50), kOutline);
    std::swap(scene.layers[0], scene.layers[1]);
    ASSERT_EQ(openGl.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 40, 50), kFill);
}

TEST(VectorLayerRenderer, GdiAndOpenGlAgreeOnOverlappingPolygonsInOneLayer)
{
    BitmapSurface gdiSurface(120, 100);
    BitmapSurface openGlSurface(120, 100);
    ASSERT_TRUE(gdiSurface.IsValid());
    ASSERT_TRUE(openGlSurface.IsValid());
    const RECT bounds{0, 0, 120, 100};
    mwg::Viewport viewport(120, 100);
    viewport.SetView({60.0, 50.0}, 1.0);

    // One layer with two overlapping polygons. The second polygon is drawn
    // after the first, so its fill must cover the first polygon's outlines
    // inside the overlap, exactly as the GDI backend paints them.
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {20.25, 10.25, 90.25, 70.25};
    layer.sourceFeatureCount = 2;
    layer.polygons = {
        {{{20.25, 10.25}, {60.25, 10.25}, {60.25, 50.25}, {20.25, 50.25}, {20.25, 10.25}}},
        {{{40.25, 30.25}, {90.25, 30.25}, {90.25, 70.25}, {40.25, 70.25}, {40.25, 30.25}}}};
    const mwg::rendering::MapRenderScene scene = MakeMapScene({layer});

    mwg::activex::GdiVectorLayerRenderer gdi;
    ASSERT_NE(FillRect(gdiSurface.Get(), &bounds, GetSysColorBrush(COLOR_WINDOW)), 0);
    ASSERT_EQ(gdi.Draw(gdiSurface.Get(), bounds, scene, viewport), S_OK);

    mwg::activex::OpenGlVectorLayerRenderer openGl;
    const HRESULT result = openGl.Draw(openGlSurface.Get(), bounds, scene, viewport);
    if (result == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(result, S_OK);

    // The first polygon's right edge (pixel column 60) and top edge (pixel
    // row 49) stay visible only outside the second polygon; inside the
    // overlap the second polygon's fill covers them in both backends.
    for (const mwg::PixelPoint pixel : {mwg::PixelPoint{60, 60}, {50, 49}})
    {
        EXPECT_EQ(GetPixel(gdiSurface.Get(), pixel.x, pixel.y), kFill)
            << "GDI at " << pixel.x << ", " << pixel.y;
        EXPECT_EQ(GetPixel(openGlSurface.Get(), pixel.x, pixel.y), kFill)
            << "OpenGL at " << pixel.x << ", " << pixel.y;
    }
    for (const mwg::PixelPoint pixel : {mwg::PixelPoint{60, 80}, {40, 60}})
    {
        EXPECT_EQ(GetPixel(gdiSurface.Get(), pixel.x, pixel.y), kOutline)
            << "GDI at " << pixel.x << ", " << pixel.y;
        EXPECT_EQ(GetPixel(openGlSurface.Get(), pixel.x, pixel.y), kOutline)
            << "OpenGL at " << pixel.x << ", " << pixel.y;
    }

    // Away from the boundaries both backends must agree as well.
    for (const mwg::PixelPoint pixel :
             {mwg::PixelPoint{30, 70}, {70, 40}, {10, 10}})
    {
        EXPECT_EQ(GetPixel(gdiSurface.Get(), pixel.x, pixel.y),
                  GetPixel(openGlSurface.Get(), pixel.x, pixel.y))
            << pixel.x << ", " << pixel.y;
    }
}

TEST(VectorLayerRenderer, DrawsVerySmallAndVeryElongatedTargets)
{
    BitmapSurface surface(2000, 400);
    ASSERT_TRUE(surface.IsValid());
    const mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    const RECT targets[] = {{0, 0, 1, 1}, {0, 0, 2000, 3}, {0, 0, 3, 400}};
    for (const RECT& bounds : targets)
    {
        const mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);
        mwg::activex::GdiVectorLayerRenderer gdi;
        EXPECT_EQ(gdi.Draw(surface.Get(), bounds, scene, viewport), S_OK)
            << bounds.right << " x " << bounds.bottom;

        mwg::activex::VectorLayerRenderer renderer;
        EXPECT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK)
            << bounds.right << " x " << bounds.bottom;
    }
}

TEST(PanBlitTest, AcceptsOnlyWholePixelShiftsInsideTheFrame)
{
    LONG shift = 99;
    EXPECT_TRUE(mwg::activex::TryGetWholePixelPanShift(12.0, 100, shift));
    EXPECT_EQ(shift, 12);

    EXPECT_TRUE(mwg::activex::TryGetWholePixelPanShift(-7.0 + 5e-7, 100, shift));
    EXPECT_EQ(shift, -7);

    shift = 99;
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(2.25, 100, shift));
    EXPECT_EQ(shift, 99);
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(99.9999999, 100, shift));
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(100.0, 100, shift));
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(-100.0, 100, shift));
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(
        std::numeric_limits<double>::infinity(), 100, shift));
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(
        std::numeric_limits<double>::quiet_NaN(), 100, shift));
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(0.0, 0, shift));
    EXPECT_FALSE(mwg::activex::TryGetWholePixelPanShift(
        std::numeric_limits<double>::max(), 100, shift));
}

TEST(VectorLayerRenderer, AlternateSizeDrawPreservesScreenStaging)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(240, 201);
    ASSERT_TRUE(surface.IsValid());
    const auto scene = MakeTwoLayerScene();
    const RECT screenBounds{0, 0, 120, 100};
    const auto screenViewport = FitViewport(screenBounds, kTwoLayerExtent);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    const HRESULT first = renderer.Draw(surface.Get(), screenBounds, scene, screenViewport);
    if (first == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(first, S_OK);
    const auto capacity = Access::StagingCapacity(renderer);
    const auto* data = Access::StagingData(renderer);
    ASSERT_GT(capacity, 0U);

    const RECT scaledBounds{0, 0, 240, 201};
    const auto scaledViewport = FitViewport(scaledBounds, kTwoLayerExtent);
    ASSERT_EQ(renderer.Draw(surface.Get(), scaledBounds, scene, scaledViewport, false), S_OK);
    ExpectTwoLayerPixels(surface.Get(), scaledViewport);
    EXPECT_EQ(Access::StagingCapacity(renderer), capacity);
    EXPECT_EQ(Access::StagingData(renderer), data);
    EXPECT_EQ(renderer.Draw(nullptr, scaledBounds, scene, scaledViewport, false), E_INVALIDARG);
    EXPECT_EQ(Access::StagingCapacity(renderer), capacity);
    EXPECT_EQ(Access::StagingData(renderer), data);
    ASSERT_EQ(renderer.Draw(surface.Get(), screenBounds, scene, screenViewport), S_OK);
    ExpectTwoLayerPixels(surface.Get(), screenViewport);
}

TEST(VectorLayerRenderer, OpenGlReusesGpuBuffersAcrossViewportAndModeChanges)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    mwg::rendering::MapRenderScene scene = MakeTwoLayerScene();
    const RECT bounds{0, 0, 120, 100};
    mwg::Viewport viewport = FitViewport(bounds, kTwoLayerExtent);
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    const HRESULT first = renderer.Draw(surface.Get(), bounds, scene, viewport);
    if (first == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(first, S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "OpenGL buffer objects are unavailable.";
    }
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    const std::size_t uploads = Access::GpuBufferUploadCount(renderer);
    ASSERT_EQ(uploads, 2U);

    ASSERT_TRUE(viewport.ZoomOut(2.0));
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads);
    ExpectTwoLayerPixels(surface.Get(), viewport);
    ASSERT_TRUE(viewport.Zoom(2.0));
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads);
    ExpectTwoLayerPixels(surface.Get(), viewport);

    ASSERT_TRUE(viewport.Pan(0.5, -0.25));
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    ASSERT_EQ(
        renderer.Draw(
            surface.Get(),
            bounds,
            scene,
            viewport,
            true,
            mwg::activex::VectorRenderMode::Outline),
        S_OK);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads);

    (void)Edit(scene.layers.front());
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads + 1);
    ExpectTwoLayerPixels(surface.Get(), viewport);

    Access::InvalidateLayerSceneCache(renderer, scene.layers.front().layerId);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 1U);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads + 2);
    ExpectTwoLayerPixels(surface.Get(), viewport);

    Access::InvalidateSceneCache(renderer);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 0U);
    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads + 4);
    ExpectTwoLayerPixels(surface.Get(), viewport);

    scene.layers.pop_back();
    ASSERT_TRUE(Access::PruneCaches(renderer, scene));
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 1U);
}

TEST(VectorLayerRenderer, OpenGlReuploadsEveryLayerForFillModeUpgrade)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const auto scene = MakeTwoLayerScene();
    const RECT bounds{0, 0, 120, 100};
    const auto viewport = FitViewport(bounds, kTwoLayerExtent);
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    const HRESULT outline = renderer.Draw(
        surface.Get(),
        bounds,
        scene,
        viewport,
        true,
        mwg::activex::VectorRenderMode::Outline);
    if (outline == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(outline, S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "OpenGL buffer objects are unavailable.";
    }
    const std::size_t uploads = Access::GpuBufferUploadCount(renderer);
    ASSERT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    ASSERT_EQ(uploads, 2U);

    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(Access::GpuBufferCacheSize(renderer), 2U);
    EXPECT_EQ(Access::GpuBufferUploadCount(renderer), uploads + 2);
    ExpectTwoLayerPixels(surface.Get(), viewport);
}

TEST(VectorLayerRenderer, OpenGlPreservesPolygonPrecisionFarFromLayerOrigin)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    mwg::rendering::VectorRenderScene layer;
    layer.extent = {-2e-5, -2e-5, 1e12 + 2.0, 1e12 + 2.0};
    layer.sourceFeatureCount = 2;
    layer.polygons = {
        {{{1e12, 1e12},
          {1e12 + 2.0, 1e12},
          {1e12 + 2.0, 1e12 + 2.0},
          {1e12, 1e12 + 2.0},
          {1e12, 1e12}}},
        {{{-2e-5, -2e-5},
          {2e-5, -2e-5},
          {2e-5, 2e-5},
          {-2e-5, 2e-5},
          {-2e-5, -2e-5}}}};
    const auto scene = MakeMapScene({std::move(layer)});
    const RECT bounds{0, 0, 120, 100};
    const mwg::Extent visibleExtent{-4e-5, -4e-5, 4e-5, 4e-5};
    const auto viewport = FitViewport(bounds, visibleExtent);
    mwg::activex::OpenGlVectorLayerRenderer renderer;

    const HRESULT outline = renderer.Draw(
        surface.Get(),
        bounds,
        scene,
        viewport,
        true,
        mwg::activex::VectorRenderMode::Outline);
    if (outline == S_FALSE)
    {
        GTEST_SKIP() << "No OpenGL context with framebuffer objects is available.";
    }
    ASSERT_EQ(outline, S_OK);
    if (!Access::HasGpuBufferCache(renderer))
    {
        GTEST_SKIP() << "OpenGL buffer objects are unavailable.";
    }
    EXPECT_GT(CountPixels(surface.Get(), bounds, kOutline), 20U);

    ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_OK);
    EXPECT_EQ(MapPixel(surface.Get(), viewport, 0.0, 0.0), kFill);
}

TEST(VectorLayerRenderer, FailedContextRecoveryBacksOffAndRetriesAfterTheDelayOrResize)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const auto scene = MakeConvexPolygonScene();
    const RECT bounds{0, 0, 120, 100};
    const auto viewport = FitViewport(bounds);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    Access::SimulateFailedRecovery(renderer, 120, 100);
    for (unsigned int remaining = 60; remaining > 0; --remaining)
    {
        ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport), S_FALSE);
        EXPECT_EQ(renderer.GetLastFailureReason(), L"Simulated context initialization failure.");
        EXPECT_EQ(Access::RetryDrawsRemaining(renderer), remaining - 1);
    }
    EXPECT_TRUE(SUCCEEDED(renderer.Draw(surface.Get(), bounds, scene, viewport)));
    EXPECT_NE(renderer.GetLastFailureReason(), L"Simulated context initialization failure.");

    Access::SimulateFailedRecovery(renderer, 119, 100);
    EXPECT_TRUE(SUCCEEDED(renderer.Draw(surface.Get(), bounds, scene, viewport)));
    EXPECT_NE(renderer.GetLastFailureReason(), L"Simulated context initialization failure.");
}

TEST(VectorLayerRenderer, NonRetainingDrawsPreserveInitializationRetryBackoff)
{
    using Access = mwg::activex::testing::OpenGlVectorLayerRendererTestAccess;
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    const auto scene = MakeConvexPolygonScene();
    const RECT bounds{0, 0, 120, 100};
    const auto viewport = FitViewport(bounds);
    mwg::activex::OpenGlVectorLayerRenderer renderer;
    Access::SimulateFailedRecovery(renderer, 120, 100);

    for (unsigned int remaining = 59; remaining > 56; --remaining)
    {
        ASSERT_EQ(renderer.Draw(surface.Get(), bounds, scene, viewport, false), S_FALSE);
        EXPECT_EQ(renderer.GetLastFailureReason(), L"Simulated context initialization failure.");
        EXPECT_EQ(Access::RetryDrawsRemaining(renderer), remaining);
    }
}
