// SPDX-License-Identifier: MPL-2.0

/**
 * @file GdiVectorLayerRenderer.cpp
 * @brief Draws raster tiles and vector scenes into a Windows GDI device context.
 *
 * Transforms every layer through the same Core viewport and paints circular
 * point symbols, polygon fills and outlines, and solid polyline strokes from
 * resolved per-feature drawing options. Transparent polygons use bounded alpha
 * masks without retaining scene or host resources.
 */
#include "GdiVectorLayerRenderer.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <vector>

#include "ViewTransform.h"
#include "VectorSceneStyles.h"
#include "mapwingis/diagnostics/PerformanceDiagnostics.h"

#pragma comment(lib, "msimg32.lib")

namespace mwg::activex
{
    namespace
    {
        [[nodiscard]] RgbColor ToRgb(const COLORREF color) noexcept
        {
            return {
                static_cast<std::uint8_t>(GetRValue(color)),
                static_cast<std::uint8_t>(GetGValue(color)),
                static_cast<std::uint8_t>(GetBValue(color))};
        }

        class ScopedDcState
        {
        public:
            explicit ScopedDcState(HDC deviceContext)
                : _deviceContext(deviceContext), _state(SaveDC(deviceContext))
            {
            }

            ~ScopedDcState()
            {
                if (_state != 0)
                {
                    RestoreDC(_deviceContext, _state);
                }
            }

            [[nodiscard]] bool IsValid() const noexcept { return _state != 0; }

        private:
            HDC _deviceContext;
            int _state;
        };

        class ScopedGdiObject
        {
        public:
            explicit ScopedGdiObject(HGDIOBJ object) noexcept
                : _object(object)
            {
            }

            ~ScopedGdiObject()
            {
                if (_object != nullptr)
                {
                    DeleteObject(_object);
                }
            }

            [[nodiscard]] HGDIOBJ Get() const noexcept { return _object; }

        private:
            HGDIOBJ _object;
        };

        class ScopedSelection
        {
        public:
            ScopedSelection(HDC deviceContext, HGDIOBJ object) noexcept
                : _deviceContext(deviceContext), _previous(SelectObject(deviceContext, object))
            {
            }

            ~ScopedSelection()
            {
                if (_previous != nullptr && _previous != HGDI_ERROR)
                {
                    SelectObject(_deviceContext, _previous);
                }
            }

            [[nodiscard]] bool IsValid() const noexcept
            {
                return _previous != nullptr && _previous != HGDI_ERROR;
            }

        private:
            HDC _deviceContext;
            HGDIOBJ _previous;
        };

        class LayerStyleObjects final
        {
        public:
            LayerStyleObjects(
                const LayerDrawingOptions& options,
                const std::optional<PointSymbolStyle>& pointOverride)
                : _pointStyle(ResolvePointStyle(options, pointOverride)),
                  _fillBrush(CreateSolidBrush(RGB(
                      options.fillColor.red,
                      options.fillColor.green,
                      options.fillColor.blue))),
                  _polygonOutlinePen(CreatePen(
                      PS_SOLID,
                      std::max(1, options.outlineWidth),
                      RGB(
                          options.outlineColor.red,
                          options.outlineColor.green,
                          options.outlineColor.blue))),
                  _polygonMaskPen(CreatePen(
                      PS_SOLID,
                      std::max(1, options.outlineWidth),
                      RGB(255, 255, 255))),
                  _linePen(CreatePen(
                      PS_SOLID,
                      std::max(1, options.lineWidth),
                      RGB(
                          options.outlineColor.red,
                          options.outlineColor.green,
                          options.outlineColor.blue))),
                  _lineMaskPen(CreatePen(
                      PS_SOLID,
                      std::max(1, options.lineWidth),
                      RGB(255, 255, 255))),
                  _pointFillBrush(CreateSolidBrush(_pointStyle.fillColor)),
                  _pointOutlineBrush(CreateSolidBrush(
                      _pointStyle.outlineColor))
            {
            }

            [[nodiscard]] bool IsValid() const noexcept
            {
                return _fillBrush.Get() != nullptr &&
                    _polygonOutlinePen.Get() != nullptr &&
                    _polygonMaskPen.Get() != nullptr &&
                    _linePen.Get() != nullptr &&
                    _lineMaskPen.Get() != nullptr &&
                    _pointFillBrush.Get() != nullptr &&
                    _pointOutlineBrush.Get() != nullptr;
            }

            [[nodiscard]] const PointSymbolStyle& PointStyle() const noexcept
            {
                return _pointStyle;
            }
            [[nodiscard]] HGDIOBJ FillBrush() const noexcept
            {
                return _fillBrush.Get();
            }
            [[nodiscard]] HGDIOBJ PolygonOutlinePen() const noexcept
            {
                return _polygonOutlinePen.Get();
            }
            [[nodiscard]] HGDIOBJ PolygonMaskPen() const noexcept
            {
                return _polygonMaskPen.Get();
            }
            [[nodiscard]] HGDIOBJ LinePen() const noexcept
            {
                return _linePen.Get();
            }
            [[nodiscard]] HGDIOBJ LineMaskPen() const noexcept
            {
                return _lineMaskPen.Get();
            }
            [[nodiscard]] HGDIOBJ PointFillBrush() const noexcept
            {
                return _pointFillBrush.Get();
            }
            [[nodiscard]] HGDIOBJ PointOutlineBrush() const noexcept
            {
                return _pointOutlineBrush.Get();
            }

        private:
            PointSymbolStyle _pointStyle;
            ScopedGdiObject _fillBrush;
            ScopedGdiObject _polygonOutlinePen;
            ScopedGdiObject _polygonMaskPen;
            ScopedGdiObject _linePen;
            ScopedGdiObject _lineMaskPen;
            ScopedGdiObject _pointFillBrush;
            ScopedGdiObject _pointOutlineBrush;
        };

        class AlphaMaskSurface final
        {
        public:
            AlphaMaskSurface(HDC target, const int width, const int height)
                : _width(width),
                  _height(height),
                  _deviceContext(CreateCompatibleDC(target))
            {
                if (_deviceContext == nullptr ||
                    width <= 0 ||
                    height <= 0 ||
                    static_cast<std::size_t>(width) >
                        std::numeric_limits<std::size_t>::max() /
                            static_cast<std::size_t>(height) / 4U)
                {
                    return;
                }

                BITMAPINFO bitmapInfo{};
                bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bitmapInfo.bmiHeader.biWidth = width;
                bitmapInfo.bmiHeader.biHeight = -height;
                bitmapInfo.bmiHeader.biPlanes = 1;
                bitmapInfo.bmiHeader.biBitCount = 32;
                bitmapInfo.bmiHeader.biCompression = BI_RGB;
                void* pixels = nullptr;
                _bitmap = CreateDIBSection(
                    target,
                    &bitmapInfo,
                    DIB_RGB_COLORS,
                    &pixels,
                    nullptr,
                    0);
                if (_bitmap == nullptr)
                {
                    return;
                }
                _pixels = static_cast<RGBQUAD*>(pixels);
                _previous = static_cast<HBITMAP>(
                    SelectObject(_deviceContext, _bitmap));
            }

            ~AlphaMaskSurface()
            {
                if (_deviceContext != nullptr)
                {
                    if (_previous != nullptr)
                    {
                        (void)SelectObject(_deviceContext, _previous);
                    }
                    (void)DeleteDC(_deviceContext);
                }
                if (_bitmap != nullptr)
                {
                    (void)DeleteObject(_bitmap);
                }
            }

            [[nodiscard]] bool IsValid() const noexcept
            {
                return _deviceContext != nullptr &&
                    _bitmap != nullptr &&
                    _previous != nullptr &&
                    _pixels != nullptr;
            }

            [[nodiscard]] HDC Get() const noexcept
            {
                return _deviceContext;
            }

            bool Clear(const RECT& bounds) noexcept
            {
                if (!IsValid())
                {
                    return false;
                }
                const LONG left = std::clamp(bounds.left, 0L, static_cast<LONG>(_width));
                const LONG right =
                    std::clamp(bounds.right, left, static_cast<LONG>(_width));
                const LONG top = std::clamp(bounds.top, 0L, static_cast<LONG>(_height));
                const LONG bottom =
                    std::clamp(bounds.bottom, top, static_cast<LONG>(_height));
                for (LONG row = top; row < bottom; ++row)
                {
                    RGBQUAD* const start =
                        _pixels +
                        static_cast<std::size_t>(row) *
                            static_cast<std::size_t>(_width);
                    std::fill(start + left, start + right, RGBQUAD{});
                }
                return true;
            }

            bool Blend(
                HDC target,
                const RECT& targetBounds,
                const RECT& sourceBounds,
                const RgbColor& color,
                const std::uint8_t transparency) noexcept
            {
                if (!IsValid())
                {
                    return false;
                }
                const std::uint8_t opacity =
                    static_cast<std::uint8_t>(255 - transparency);
                if (opacity == 0)
                {
                    return true;
                }
                (void)GdiFlush();
                const LONG left =
                    std::clamp(sourceBounds.left, 0L, static_cast<LONG>(_width));
                const LONG right =
                    std::clamp(sourceBounds.right, left, static_cast<LONG>(_width));
                const LONG top =
                    std::clamp(sourceBounds.top, 0L, static_cast<LONG>(_height));
                const LONG bottom =
                    std::clamp(sourceBounds.bottom, top, static_cast<LONG>(_height));
                if (left == right || top == bottom)
                {
                    return true;
                }
                for (LONG row = top; row < bottom; ++row)
                {
                    for (LONG column = left; column < right; ++column)
                    {
                        RGBQUAD& pixel =
                            _pixels[
                                static_cast<std::size_t>(row) *
                                    static_cast<std::size_t>(_width) +
                                static_cast<std::size_t>(column)];
                        if (pixel.rgbRed == 0 &&
                            pixel.rgbGreen == 0 &&
                            pixel.rgbBlue == 0)
                        {
                            continue;
                        }
                        pixel.rgbRed = static_cast<BYTE>(
                            static_cast<unsigned int>(color.red) * opacity / 255U);
                        pixel.rgbGreen = static_cast<BYTE>(
                            static_cast<unsigned int>(color.green) * opacity / 255U);
                        pixel.rgbBlue = static_cast<BYTE>(
                            static_cast<unsigned int>(color.blue) * opacity / 255U);
                        pixel.rgbReserved = opacity;
                    }
                }
                const BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                return ::AlphaBlend(
                    target,
                    targetBounds.left + left,
                    targetBounds.top + top,
                    right - left,
                    bottom - top,
                    _deviceContext,
                    left,
                    top,
                    right - left,
                    bottom - top,
                    blend) != FALSE;
            }

        private:
            int _width = 0;
            int _height = 0;
            HDC _deviceContext = nullptr;
            HBITMAP _bitmap = nullptr;
            HBITMAP _previous = nullptr;
            RGBQUAD* _pixels = nullptr;
        };

        struct DeviceTileVertex final
        {
            double x = 0.0;
            double y = 0.0;
            float u = 0.0F;
            float v = 0.0F;
        };

        class TileBitmap final
        {
        public:
            TileBitmap(const HDC target, const int width, const int height)
                : _device(CreateCompatibleDC(target)), _width(width), _height(height)
            {
                if (_device == nullptr || width <= 0 || height <= 0)
                {
                    return;
                }
                BITMAPINFO info{};
                info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                info.bmiHeader.biWidth = width;
                info.bmiHeader.biHeight = -height;
                info.bmiHeader.biPlanes = 1;
                info.bmiHeader.biBitCount = 32;
                info.bmiHeader.biCompression = BI_RGB;
                _bitmap = CreateDIBSection(
                    _device,
                    &info,
                    DIB_RGB_COLORS,
                    &_pixels,
                    nullptr,
                    0);
                if (_bitmap == nullptr)
                {
                    return;
                }
                _previous = SelectObject(_device, _bitmap);
                if (_previous == nullptr || _previous == HGDI_ERROR)
                {
                    _pixels = nullptr;
                    return;
                }
                std::fill_n(
                    static_cast<unsigned char*>(_pixels),
                    static_cast<std::size_t>(width) *
                        static_cast<std::size_t>(height) * 4U,
                    static_cast<unsigned char>(0));
            }

            ~TileBitmap()
            {
                if (_previous != nullptr && _previous != HGDI_ERROR)
                {
                    SelectObject(_device, _previous);
                }
                if (_bitmap != nullptr)
                {
                    DeleteObject(_bitmap);
                }
                if (_device != nullptr)
                {
                    DeleteDC(_device);
                }
            }

            [[nodiscard]] bool IsValid() const noexcept
            {
                return _pixels != nullptr;
            }

            [[nodiscard]] HDC Get() const noexcept
            {
                return _device;
            }

            [[nodiscard]] unsigned char* Pixels() const noexcept
            {
                return static_cast<unsigned char*>(_pixels);
            }

            [[nodiscard]] int Width() const noexcept { return _width; }
            [[nodiscard]] int Height() const noexcept { return _height; }

            void Clear(const int width, const int height) noexcept
            {
                if (_pixels == nullptr || width <= 0 || height <= 0)
                {
                    return;
                }
                auto* row = static_cast<unsigned char*>(_pixels);
                const std::size_t rowBytes =
                    static_cast<std::size_t>(_width) * 4U;
                const std::size_t clearBytes =
                    static_cast<std::size_t>(width) * 4U;
                for (int y = 0; y < height; ++y)
                {
                    std::fill_n(row, clearBytes, static_cast<unsigned char>(0));
                    row += rowBytes;
                }
            }

        private:
            HDC _device{};
            int _width = 0;
            int _height = 0;
            HBITMAP _bitmap{};
            HGDIOBJ _previous{};
            void* _pixels = nullptr;
        };

        // GDI on Windows NT only accepts coordinates within a signed 27-bit range.
        constexpr double kMaximumGdiCoordinate = 134217727.0;

        [[nodiscard]] int FloorToClampedInt(
            const double value,
            const int minimum,
            const int maximum) noexcept
        {
            return static_cast<int>(std::floor(std::clamp(
                value,
                static_cast<double>(minimum),
                static_cast<double>(maximum))));
        }

        [[nodiscard]] int CeilToClampedInt(
            const double value,
            const int minimum,
            const int maximum) noexcept
        {
            return static_cast<int>(std::ceil(std::clamp(
                value,
                static_cast<double>(minimum),
                static_cast<double>(maximum))));
        }

        [[nodiscard]] bool IsUsableTile(const rendering::TileRenderItem& tile) noexcept
        {
            return tile.image != nullptr &&
                   tile.image->width > 0 &&
                   tile.image->height > 0 &&
                   static_cast<std::size_t>(tile.image->width) <=
                       std::numeric_limits<std::size_t>::max() /
                           static_cast<std::size_t>(tile.image->height) / 4U &&
                   tile.image->rgba.size() ==
                       static_cast<std::size_t>(tile.image->width) *
                           static_cast<std::size_t>(tile.image->height) * 4U &&
                   tile.mesh != nullptr &&
                   !tile.mesh->vertices.empty() &&
                   tile.mesh->indices.size() % 3U == 0U;
        }

        [[nodiscard]] bool PointInTriangle(
            const DeviceTileVertex& point,
            const DeviceTileVertex& a,
            const DeviceTileVertex& b,
            const DeviceTileVertex& c,
            double& weightA,
            double& weightB,
            double& weightC) noexcept
        {
            const double denominator =
                (b.y - c.y) * (a.x - c.x) +
                (c.x - b.x) * (a.y - c.y);
            if (!std::isfinite(denominator) ||
                std::abs(denominator) <= std::numeric_limits<double>::epsilon())
            {
                return false;
            }
            weightA =
                ((b.y - c.y) * (point.x - c.x) +
                 (c.x - b.x) * (point.y - c.y)) / denominator;
            weightB =
                ((c.y - a.y) * (point.x - c.x) +
                 (a.x - c.x) * (point.y - c.y)) / denominator;
            weightC = 1.0 - weightA - weightB;
            constexpr double epsilon = 1.0e-12;
            return weightA >= -epsilon &&
                   weightB >= -epsilon &&
                   weightC >= -epsilon;
        }

        [[nodiscard]] HRESULT DrawTileScene(
            const HDC deviceContext,
            const RECT& bounds,
            const rendering::TileRenderScene* const scene,
            const ViewTransform& transform) noexcept
        {
            if (scene == nullptr)
            {
                return S_OK;
            }

            const double originX = static_cast<double>(bounds.left);
            const double originY = static_cast<double>(bounds.top);
            try
            {
                std::unique_ptr<TileBitmap> bitmap;
                for (const rendering::TileRenderItem& tile : scene->tiles)
                {
                    if (!IsUsableTile(tile))
                    {
                        continue;
                    }
                    std::vector<DeviceTileVertex> vertices;
                    vertices.reserve(tile.mesh->vertices.size());
                    for (const rendering::TileRenderVertex& vertex :
                         tile.mesh->vertices)
                    {
                        const rendering::Point point{vertex.x, vertex.y};
                        vertices.push_back(
                            {originX + transform.ToDeviceX(point),
                             originY + transform.ToDeviceY(point),
                             vertex.u,
                             vertex.v});
                    }
                    if (std::any_of(
                            vertices.begin(),
                            vertices.end(),
                            [](const DeviceTileVertex& vertex)
                            {
                                return !std::isfinite(vertex.x) ||
                                       !std::isfinite(vertex.y);
                            }))
                    {
                        continue;
                    }

                    double minimumX = vertices.front().x;
                    double maximumX = vertices.front().x;
                    double minimumY = vertices.front().y;
                    double maximumY = vertices.front().y;
                    for (const DeviceTileVertex& vertex : vertices)
                    {
                        minimumX = std::min(minimumX, vertex.x);
                        maximumX = std::max(maximumX, vertex.x);
                        minimumY = std::min(minimumY, vertex.y);
                        maximumY = std::max(maximumY, vertex.y);
                    }
                    const int left = FloorToClampedInt(
                        minimumX, bounds.left, bounds.right);
                    const int top = FloorToClampedInt(
                        minimumY, bounds.top, bounds.bottom);
                    const int right = CeilToClampedInt(
                        maximumX, bounds.left, bounds.right);
                    const int bottom = CeilToClampedInt(
                        maximumY, bounds.top, bounds.bottom);
                    if (right <= left || bottom <= top)
                    {
                        continue;
                    }

                    const int tileWidth = right - left;
                    const int tileHeight = bottom - top;
                    if (bitmap == nullptr ||
                        tileWidth > bitmap->Width() ||
                        tileHeight > bitmap->Height())
                    {
                        bitmap = std::make_unique<TileBitmap>(
                            deviceContext,
                            std::max(
                                tileWidth,
                                bitmap ? bitmap->Width() : 0),
                            std::max(
                                tileHeight,
                                bitmap ? bitmap->Height() : 0));
                        if (!bitmap->IsValid())
                        {
                            return E_OUTOFMEMORY;
                        }
                    }
                    bitmap->Clear(tileWidth, tileHeight);
                    for (std::size_t index = 0;
                         index < tile.mesh->indices.size();
                         index += 3U)
                    {
                        const std::uint32_t indexA = tile.mesh->indices[index];
                        const std::uint32_t indexB = tile.mesh->indices[index + 1U];
                        const std::uint32_t indexC = tile.mesh->indices[index + 2U];
                        if (indexA >= vertices.size() ||
                            indexB >= vertices.size() ||
                            indexC >= vertices.size())
                        {
                            continue;
                        }
                        const DeviceTileVertex& a = vertices[indexA];
                        const DeviceTileVertex& b = vertices[indexB];
                        const DeviceTileVertex& c = vertices[indexC];
                        const int triangleLeft = std::max(
                            left,
                            FloorToClampedInt(
                                std::min({a.x, b.x, c.x}),
                                left,
                                right));
                        const int triangleTop = std::max(
                            top,
                            FloorToClampedInt(
                                std::min({a.y, b.y, c.y}),
                                top,
                                bottom));
                        const int triangleRight = std::min(
                            right,
                            CeilToClampedInt(
                                std::max({a.x, b.x, c.x}),
                                left,
                                right));
                        const int triangleBottom = std::min(
                            bottom,
                            CeilToClampedInt(
                                std::max({a.y, b.y, c.y}),
                                top,
                                bottom));
                        for (int y = triangleTop; y < triangleBottom; ++y)
                        {
                            for (int x = triangleLeft; x < triangleRight; ++x)
                            {
                                const DeviceTileVertex point{
                                    static_cast<double>(x) + 0.5,
                                    static_cast<double>(y) + 0.5,
                                    0.0F,
                                    0.0F};
                                double weightA = 0.0;
                                double weightB = 0.0;
                                double weightC = 0.0;
                                if (!PointInTriangle(
                                        point,
                                        a,
                                        b,
                                        c,
                                        weightA,
                                        weightB,
                                        weightC))
                                {
                                    continue;
                                }
                                const double u = std::clamp(
                                    weightA * a.u + weightB * b.u + weightC * c.u,
                                    0.0,
                                    1.0);
                                const double v = std::clamp(
                                    weightA * a.v + weightB * b.v + weightC * c.v,
                                    0.0,
                                    1.0);
                                const std::size_t sourceX = std::min(
                                    static_cast<std::size_t>(
                                        u * static_cast<double>(tile.image->width)),
                                    static_cast<std::size_t>(tile.image->width - 1U));
                                const std::size_t sourceY = std::min(
                                    static_cast<std::size_t>(
                                        v * static_cast<double>(tile.image->height)),
                                    static_cast<std::size_t>(tile.image->height - 1U));
                                const std::size_t sourceOffset =
                                    (sourceY * tile.image->width + sourceX) * 4U;
                                const unsigned char alpha =
                                    tile.image->rgba[sourceOffset + 3U];
                                if (alpha == 0U)
                                {
                                    continue;
                                }
                                const std::size_t destinationOffset =
                                    (static_cast<std::size_t>(y - top) *
                                         static_cast<std::size_t>(bitmap->Width()) +
                                     static_cast<std::size_t>(x - left)) * 4U;
                                unsigned char* const destination =
                                    bitmap->Pixels() + destinationOffset;
                                destination[0] =
                                    static_cast<unsigned char>(
                                        static_cast<unsigned int>(
                                            tile.image->rgba[sourceOffset + 2U]) *
                                        alpha / 255U);
                                destination[1] =
                                    static_cast<unsigned char>(
                                        static_cast<unsigned int>(
                                            tile.image->rgba[sourceOffset + 1U]) *
                                        alpha / 255U);
                                destination[2] =
                                    static_cast<unsigned char>(
                                        static_cast<unsigned int>(
                                            tile.image->rgba[sourceOffset]) *
                                        alpha / 255U);
                                destination[3] = alpha;
                            }
                        }
                    }

                    const BLENDFUNCTION blend{
                        AC_SRC_OVER,
                        0,
                        255,
                        AC_SRC_ALPHA};
                    if (::AlphaBlend(
                            deviceContext,
                            left,
                            top,
                            tileWidth,
                            tileHeight,
                            bitmap->Get(),
                            0,
                            0,
                            tileWidth,
                            tileHeight,
                            blend) == 0)
                    {
                        return E_FAIL;
                    }
                }
            }
            catch (const std::bad_alloc&)
            {
                return E_OUTOFMEMORY;
            }
            catch (const std::length_error&)
            {
                return E_OUTOFMEMORY;
            }
            return S_OK;
        }

        [[nodiscard]] double ToDeviceX(
            const rendering::Point& point,
            const ViewTransform& transform,
            const double originX) noexcept
        {
            return originX + transform.ToDeviceX(point);
        }

        [[nodiscard]] double ToDeviceY(
            const rendering::Point& point,
            const ViewTransform& transform,
            const double originY) noexcept
        {
            return originY + transform.ToDeviceY(point);
        }

        /// Checks source vertices before clipping and device conversion.
        [[nodiscard]] bool HasFiniteCoordinates(
            const rendering::VectorRenderScene& scene) noexcept
        {
            for (const rendering::Point& point : scene.points)
            {
                if (!std::isfinite(point.x) || !std::isfinite(point.y))
                {
                    return false;
                }
            }
            for (const rendering::Point& point : scene.polylines.Coordinates())
            {
                if (!std::isfinite(point.x) || !std::isfinite(point.y))
                {
                    return false;
                }
            }
            for (const rendering::Point& point : scene.polygons.Coordinates())
            {
                if (!std::isfinite(point.x) || !std::isfinite(point.y))
                {
                    return false;
                }
            }

            return true;
        }

        struct DevicePoint
        {
            double x;
            double y;
        };

        struct DeviceClipBounds
        {
            double minimumX;
            double maximumX;
            double minimumY;
            double maximumY;
        };

        [[nodiscard]] DeviceClipBounds MakeDeviceClipBounds(
            const RECT& bounds,
            const int maximumStrokeWidth = 0) noexcept
        {
            const double left = static_cast<double>(bounds.left);
            const double right = static_cast<double>(bounds.right);
            const double top = static_cast<double>(bounds.top);
            const double bottom = static_cast<double>(bounds.bottom);
            const double viewportMargin =
                std::max(right - left, bottom - top) + 1.0;
            const double strokeMargin = maximumStrokeWidth > 0
                ? static_cast<double>(maximumStrokeWidth) / 2.0 + 1.0
                : 0.0;
            const double margin =
                std::max(viewportMargin, strokeMargin);
            return {
                std::max(-kMaximumGdiCoordinate, left - margin),
                std::min(kMaximumGdiCoordinate, right + margin),
                std::max(-kMaximumGdiCoordinate, top - margin),
                std::min(kMaximumGdiCoordinate, bottom + margin)};
        }

        [[nodiscard]] DeviceClipBounds MakeMapClipBounds(
            const DeviceClipBounds& deviceBounds,
            const ViewTransform& transform,
            const double originX,
            const double originY) noexcept
        {
            return {
                transform.centerX +
                    (deviceBounds.minimumX - originX - transform.halfWidth) *
                        transform.resolution,
                transform.centerX +
                    (deviceBounds.maximumX - originX - transform.halfWidth) *
                        transform.resolution,
                transform.centerY +
                    (originY + transform.halfHeight -
                        deviceBounds.maximumY) *
                        transform.resolution,
                transform.centerY +
                    (originY + transform.halfHeight -
                        deviceBounds.minimumY) *
                        transform.resolution};
        }

        enum class ClipBoundary
        {
            MinimumX,
            MaximumX,
            MinimumY,
            MaximumY
        };

        [[nodiscard]] bool IsInside(
            const DevicePoint& point,
            const ClipBoundary boundary,
            const DeviceClipBounds& bounds) noexcept
        {
            switch (boundary)
            {
            case ClipBoundary::MinimumX:
                return point.x >= bounds.minimumX;
            case ClipBoundary::MaximumX:
                return point.x <= bounds.maximumX;
            case ClipBoundary::MinimumY:
                return point.y >= bounds.minimumY;
            case ClipBoundary::MaximumY:
                return point.y <= bounds.maximumY;
            }
            return false;
        }

        [[nodiscard]] double EvaluateLineAtBoundary(
            const double startBoundaryCoordinate,
            const double endBoundaryCoordinate,
            const double startOtherCoordinate,
            const double endOtherCoordinate,
            const double boundary) noexcept
        {
            const double boundaryDelta =
                endBoundaryCoordinate - startBoundaryCoordinate;
            const double otherDelta =
                endOtherCoordinate - startOtherCoordinate;
            if (std::isfinite(boundaryDelta) &&
                std::isfinite(otherDelta) &&
                boundaryDelta != 0.0)
            {
                const double slope = otherDelta / boundaryDelta;
                if (std::isfinite(slope))
                {
                    const double slopeRemainder =
                        std::fma(-slope, boundaryDelta, otherDelta) /
                        boundaryDelta;
                    const double intercept =
                        std::fma(
                            -slope,
                            startBoundaryCoordinate,
                            startOtherCoordinate) -
                        slopeRemainder * startBoundaryCoordinate;
                    return std::fma(
                        slopeRemainder,
                        boundary,
                        std::fma(slope, boundary, intercept));
                }
            }

            const double boundaryScale = std::max(
                std::abs(startBoundaryCoordinate),
                std::abs(endBoundaryCoordinate));
            const double otherScale = std::max(
                std::abs(startOtherCoordinate),
                std::abs(endOtherCoordinate));
            if (boundaryScale == 0.0)
            {
                return boundary == 0.0
                    ? startOtherCoordinate
                    : endOtherCoordinate;
            }
            if (otherScale == 0.0)
            {
                return 0.0;
            }

            const double normalizedStartBoundary =
                startBoundaryCoordinate / boundaryScale;
            const double normalizedEndBoundary =
                endBoundaryCoordinate / boundaryScale;
            const double normalizedStartOther =
                startOtherCoordinate / otherScale;
            const double normalizedEndOther =
                endOtherCoordinate / otherScale;
            const double normalizedBoundaryDelta =
                normalizedEndBoundary - normalizedStartBoundary;
            const double normalizedOtherDelta =
                normalizedEndOther - normalizedStartOther;
            const double slope = normalizedOtherDelta / normalizedBoundaryDelta;
            const double slopeRemainder = std::fma(
                -slope,
                normalizedBoundaryDelta,
                normalizedOtherDelta) /
                normalizedBoundaryDelta;
            const double intercept = std::fma(
                -slope,
                normalizedStartBoundary,
                normalizedStartOther) -
                slopeRemainder * normalizedStartBoundary;
            const double normalizedBoundary = boundary / boundaryScale;

            return std::fma(
                slopeRemainder,
                normalizedBoundary,
                std::fma(slope, normalizedBoundary, intercept)) *
                otherScale;
        }

        [[nodiscard]] DevicePoint IntersectBoundary(
            const DevicePoint& start,
            const DevicePoint& end,
            const ClipBoundary boundary,
            const DeviceClipBounds& bounds) noexcept
        {
            if (boundary == ClipBoundary::MinimumX ||
                boundary == ClipBoundary::MaximumX)
            {
                const double x = boundary == ClipBoundary::MinimumX
                    ? bounds.minimumX
                    : bounds.maximumX;
                return {
                    x,
                    EvaluateLineAtBoundary(
                        start.x,
                        end.x,
                        start.y,
                        end.y,
                        x)};
            }

            const double y = boundary == ClipBoundary::MinimumY
                ? bounds.minimumY
                : bounds.maximumY;
            return {
                EvaluateLineAtBoundary(
                    start.y,
                    end.y,
                    start.x,
                    end.x,
                    y),
                y};
        }

        void ClipRingAgainstBoundary(
            const std::vector<DevicePoint>& input,
            std::vector<DevicePoint>& output,
            const ClipBoundary boundary,
            const DeviceClipBounds& bounds)
        {
            output.clear();
            if (input.empty())
            {
                return;
            }

            DevicePoint previous = input.back();
            bool previousInside = IsInside(previous, boundary, bounds);
            for (const DevicePoint& current : input)
            {
                const bool currentInside = IsInside(current, boundary, bounds);
                if (previousInside && currentInside)
                {
                    output.push_back(current);
                }
                else if (previousInside)
                {
                    output.push_back(IntersectBoundary(previous, current, boundary, bounds));
                }
                else if (currentInside)
                {
                    output.push_back(IntersectBoundary(previous, current, boundary, bounds));
                    output.push_back(current);
                }
                previous = current;
                previousInside = currentInside;
            }
        }

        void ClipRingToBounds(
            std::vector<DevicePoint>& ring,
            std::vector<DevicePoint>& scratch,
            const DeviceClipBounds& bounds)
        {
            for (const ClipBoundary boundary : {
                     ClipBoundary::MinimumX,
                     ClipBoundary::MaximumX,
                     ClipBoundary::MinimumY,
                     ClipBoundary::MaximumY})
            {
                ClipRingAgainstBoundary(ring, scratch, boundary, bounds);
                ring.swap(scratch);
                if (ring.size() < 3)
                {
                    ring.clear();
                    return;
                }
            }
        }

        [[nodiscard]] bool ClipSegmentToBounds(
            DevicePoint& start,
            DevicePoint& end,
            const DeviceClipBounds& bounds) noexcept
        {
            for (const ClipBoundary boundary : {
                     ClipBoundary::MinimumX,
                     ClipBoundary::MaximumX,
                     ClipBoundary::MinimumY,
                     ClipBoundary::MaximumY})
            {
                const bool startInside = IsInside(start, boundary, bounds);
                const bool endInside = IsInside(end, boundary, bounds);
                if (!startInside && !endInside)
                {
                    return false;
                }
                if (startInside == endInside)
                {
                    continue;
                }
                const DevicePoint intersection =
                    IntersectBoundary(start, end, boundary, bounds);
                if (startInside)
                {
                    end = intersection;
                }
                else
                {
                    start = intersection;
                }
            }
            return true;
        }

        [[nodiscard]] HRESULT DrawPointRun(
            const HDC deviceContext,
            std::vector<POINT>& points)
        {
            if (points.size() < 2)
            {
                points.clear();
                return S_OK;
            }
            if (points.size() >
                static_cast<std::size_t>(std::numeric_limits<int>::max()))
            {
                return E_INVALIDARG;
            }
            if (Polyline(
                    deviceContext,
                    points.data(),
                    static_cast<int>(points.size())) == FALSE)
            {
                return E_FAIL;
            }
            points.clear();
            return S_OK;
        }

        [[nodiscard]] HRESULT DrawPolylines(
            const HDC deviceContext,
            const rendering::VectorRenderScene& scene,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const DeviceClipBounds& mapClipBounds,
            std::vector<POINT>& points,
            const std::size_t firstPart = 0,
            const std::size_t partCount =
                std::numeric_limits<std::size_t>::max())
        {
            const std::size_t endPart = partCount >
                    scene.polylines.size() -
                        std::min(firstPart, scene.polylines.size())
                ? scene.polylines.size()
                : firstPart + partCount;
            for (std::size_t partIndex = firstPart;
                 partIndex < endPart;
                 ++partIndex)
            {
                const std::span<const rendering::Point> part =
                    scene.polylines[partIndex];
                points.clear();
                if (part.size() < 2)
                {
                    continue;
                }

                for (std::size_t index = 1; index < part.size(); ++index)
                {
                    DevicePoint start{part[index - 1].x, part[index - 1].y};
                    DevicePoint end{part[index].x, part[index].y};
                    if (!ClipSegmentToBounds(start, end, mapClipBounds))
                    {
                        const HRESULT result = DrawPointRun(deviceContext, points);
                        if (FAILED(result))
                        {
                            return result;
                        }
                        continue;
                    }

                    const rendering::Point clippedStart{start.x, start.y};
                    const rendering::Point clippedEnd{end.x, end.y};
                    const POINT deviceStart{
                        static_cast<LONG>(std::floor(
                            ToDeviceX(clippedStart, transform, originX))),
                        static_cast<LONG>(std::floor(
                            ToDeviceY(clippedStart, transform, originY)))};
                    const POINT deviceEnd{
                        static_cast<LONG>(std::floor(
                            ToDeviceX(clippedEnd, transform, originX))),
                        static_cast<LONG>(std::floor(
                            ToDeviceY(clippedEnd, transform, originY)))};
                    if (points.empty() ||
                        points.back().x != deviceStart.x ||
                        points.back().y != deviceStart.y)
                    {
                        const HRESULT result = DrawPointRun(deviceContext, points);
                        if (FAILED(result))
                        {
                            return result;
                        }
                        points.push_back(deviceStart);
                    }
                    points.push_back(deviceEnd);
                }

                const HRESULT result = DrawPointRun(deviceContext, points);
                if (FAILED(result))
                {
                    return result;
                }
            }
            return S_OK;
        }

        [[nodiscard]] HRESULT DrawPoints(
            const HDC deviceContext,
            const rendering::VectorRenderScene& scene,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const RECT& bounds,
            const PointSymbolStyle& style,
            const HGDIOBJ fillBrush,
            const HGDIOBJ outlineBrush,
            const HGDIOBJ pen,
            const bool snapToPixelCenter,
            const std::size_t firstPoint = 0,
            const std::size_t pointCount =
                std::numeric_limits<std::size_t>::max())
        {
            if (!style.visible || scene.points.empty())
            {
                return S_OK;
            }
            if (style.diameter < 1 || style.diameter >= std::numeric_limits<int>::max())
            {
                return E_INVALIDARG;
            }
            const double radius = static_cast<double>(style.diameter) / 2.0;
            const double minimumX = static_cast<double>(bounds.left) - radius;
            const double maximumX = static_cast<double>(bounds.right) + radius;
            const double minimumY = static_cast<double>(bounds.top) - radius;
            const double maximumY = static_cast<double>(bounds.bottom) + radius;
            constexpr double minimumDeviceCoordinate =
                static_cast<double>(std::numeric_limits<LONG>::min());
            constexpr double maximumDeviceCoordinate =
                static_cast<double>(std::numeric_limits<LONG>::max());
            const auto toDeviceCoordinate = [](const double coordinate)
            {
                if (coordinate <= minimumDeviceCoordinate)
                {
                    return std::numeric_limits<LONG>::min();
                }
                if (coordinate >= maximumDeviceCoordinate)
                {
                    return std::numeric_limits<LONG>::max();
                }
                return static_cast<LONG>(std::floor(coordinate));
            };
            const auto toCeilingDeviceCoordinate = [](const double coordinate)
            {
                if (coordinate <= minimumDeviceCoordinate)
                {
                    return std::numeric_limits<LONG>::min();
                }
                if (coordinate >= maximumDeviceCoordinate)
                {
                    return std::numeric_limits<LONG>::max();
                }
                return static_cast<LONG>(std::ceil(coordinate));
            };

            const ScopedSelection selectedBrush(deviceContext, fillBrush);
            const ScopedSelection selectedPen(deviceContext, pen);
            if (!selectedBrush.IsValid() || !selectedPen.IsValid())
            {
                return E_FAIL;
            }

            const std::size_t endPoint = pointCount >
                    scene.points.size() -
                        std::min(firstPoint, scene.points.size())
                ? scene.points.size()
                : firstPoint + pointCount;
            for (std::size_t pointIndex = firstPoint;
                 pointIndex < endPoint;
                 ++pointIndex)
            {
                const rendering::Point& point = scene.points[pointIndex];
                const double x = ToDeviceX(point, transform, originX);
                const double y = ToDeviceY(point, transform, originY);
                if (std::isnan(x) || std::isnan(y))
                {
                    return E_INVALIDARG;
                }
                if (!std::isfinite(x) || !std::isfinite(y))
                {
                    continue;
                }
                if (x < minimumX || x > maximumX ||
                    y < minimumY || y > maximumY)
                {
                    continue;
                }

                const double symbolX =
                    snapToPixelCenter ? std::floor(x) + 0.5 : x;
                const double symbolY =
                    snapToPixelCenter ? std::floor(y) + 0.5 : y;
                const LONG outerLeft =
                    toDeviceCoordinate(symbolX - radius);
                const LONG outerTop =
                    toDeviceCoordinate(symbolY - radius);
                const LONG outerRight =
                    toCeilingDeviceCoordinate(symbolX + radius);
                const LONG outerBottom =
                    toCeilingDeviceCoordinate(symbolY + radius);
                const HGDIOBJ outerBrush = style.outlineWidth > 0
                    ? outlineBrush
                    : fillBrush;
                if (SelectObject(deviceContext, outerBrush) == nullptr)
                {
                    return E_FAIL;
                }
                if (Ellipse(
                        deviceContext,
                        outerLeft,
                        outerTop,
                        outerRight,
                        outerBottom) == FALSE)
                {
                    return E_FAIL;
                }
                const int outlineWidth = std::max(0, style.outlineWidth);
                const int fillDiameter = outlineWidth <= style.diameter / 2
                    ? style.diameter - 2 * outlineWidth
                    : 0;
                if (outlineWidth == 0 || fillDiameter <= 0)
                {
                    continue;
                }
                const double fillRadius =
                    static_cast<double>(fillDiameter) / 2.0;
                if (SelectObject(deviceContext, fillBrush) == nullptr ||
                    Ellipse(
                        deviceContext,
                        toDeviceCoordinate(symbolX - fillRadius),
                        toDeviceCoordinate(symbolY - fillRadius),
                        toCeilingDeviceCoordinate(symbolX + fillRadius),
                        toCeilingDeviceCoordinate(symbolY + fillRadius)) ==
                        FALSE)
                {
                    return E_FAIL;
                }
            }
            return S_OK;
        }

        [[nodiscard]] bool ClipDeviceBounds(
            const double minimumX,
            const double minimumY,
            const double maximumX,
            const double maximumY,
            const double padding,
            const RECT& bounds,
            RECT& result) noexcept
        {
            if (!std::isfinite(minimumX) || !std::isfinite(minimumY))
            {
                return false;
            }

            const double left = std::floor(minimumX) - padding;
            const double top = std::floor(minimumY) - padding;
            const double right = std::ceil(maximumX) + padding + 1.0;
            const double bottom = std::ceil(maximumY) + padding + 1.0;
            const double clippedLeft = std::clamp(
                left,
                static_cast<double>(bounds.left),
                static_cast<double>(bounds.right));
            const double clippedTop = std::clamp(
                top,
                static_cast<double>(bounds.top),
                static_cast<double>(bounds.bottom));
            const double clippedRight = std::clamp(
                right,
                static_cast<double>(bounds.left),
                static_cast<double>(bounds.right));
            const double clippedBottom = std::clamp(
                bottom,
                static_cast<double>(bounds.top),
                static_cast<double>(bounds.bottom));
            result = {
                static_cast<LONG>(clippedLeft),
                static_cast<LONG>(clippedTop),
                static_cast<LONG>(clippedRight),
                static_cast<LONG>(clippedBottom)};
            return result.left < result.right && result.top < result.bottom;
        }

        [[nodiscard]] bool TryGetPolygonDeviceBounds(
            const rendering::PolygonView polygon,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const int padding,
            const RECT& bounds,
            RECT& result) noexcept
        {
            double minimumX = std::numeric_limits<double>::infinity();
            double minimumY = std::numeric_limits<double>::infinity();
            double maximumX = -std::numeric_limits<double>::infinity();
            double maximumY = -std::numeric_limits<double>::infinity();
            for (std::size_t ringIndex = 0;
                 ringIndex < polygon.size();
                 ++ringIndex)
            {
                const std::span<const rendering::Point> ring =
                    polygon[ringIndex];
                for (const rendering::Point& point : ring)
                {
                    const double x = ToDeviceX(point, transform, originX);
                    const double y = ToDeviceY(point, transform, originY);
                    if (!std::isfinite(x) || !std::isfinite(y))
                    {
                        result = bounds;
                        return true;
                    }
                    minimumX = std::min(minimumX, x);
                    minimumY = std::min(minimumY, y);
                    maximumX = std::max(maximumX, x);
                    maximumY = std::max(maximumY, y);
                }
            }
            return ClipDeviceBounds(
                minimumX,
                minimumY,
                maximumX,
                maximumY,
                padding,
                bounds,
                result);
        }

        [[nodiscard]] bool TryGetPolylineDeviceBounds(
            const std::span<const rendering::Point> part,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const int padding,
            const RECT& bounds,
            RECT& result) noexcept
        {
            double minimumX = std::numeric_limits<double>::infinity();
            double minimumY = std::numeric_limits<double>::infinity();
            double maximumX = -std::numeric_limits<double>::infinity();
            double maximumY = -std::numeric_limits<double>::infinity();
            for (const rendering::Point& point : part)
            {
                const double x = ToDeviceX(point, transform, originX);
                const double y = ToDeviceY(point, transform, originY);
                if (!std::isfinite(x) || !std::isfinite(y))
                {
                    result = bounds;
                    return true;
                }
                minimumX = std::min(minimumX, x);
                minimumY = std::min(minimumY, y);
                maximumX = std::max(maximumX, x);
                maximumY = std::max(maximumY, y);
            }
            return ClipDeviceBounds(
                minimumX,
                minimumY,
                maximumX,
                maximumY,
                padding,
                bounds,
                result);
        }

        [[nodiscard]] bool TryGetPointDeviceBounds(
            const rendering::Point& point,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const PointSymbolStyle& style,
            const RECT& bounds,
            RECT& result) noexcept
        {
            double x = ToDeviceX(point, transform, originX);
            double y = ToDeviceY(point, transform, originY);
            if (std::isnan(x) || std::isnan(y))
            {
                return false;
            }
            if (!std::isfinite(x) || !std::isfinite(y))
            {
                return false;
            }
            if (style.outlineWidth > 0)
            {
                x = std::floor(x) + 0.5;
                y = std::floor(y) + 0.5;
            }
            const double radius = static_cast<double>(style.diameter) / 2.0;
            return ClipDeviceBounds(
                x - radius,
                y - radius,
                x + radius,
                y + radius,
                1.0,
                bounds,
                result);
        }

        [[nodiscard]] HRESULT DrawPolygons(
            const HDC deviceContext,
            const rendering::VectorRenderScene& scene,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const DeviceClipBounds& clipBounds,
            std::vector<POINT>& points,
            std::vector<int>& ringCounts,
            const std::size_t firstPolygon = 0,
            const std::size_t polygonCount =
                std::numeric_limits<std::size_t>::max())
        {
            const DeviceClipBounds mapClipBounds =
                MakeMapClipBounds(clipBounds, transform, originX, originY);
            std::vector<DevicePoint> ringPoints;
            std::vector<DevicePoint> clippedPoints;
            const std::size_t endPolygon = polygonCount >
                    scene.polygons.size() - std::min(firstPolygon, scene.polygons.size())
                ? scene.polygons.size()
                : firstPolygon + polygonCount;
            for (std::size_t polygonIndex = firstPolygon;
                 polygonIndex < endPolygon;
                 ++polygonIndex)
            {
                const rendering::PolygonView polygon = scene.polygons[polygonIndex];
                points.clear();
                ringCounts.clear();
                for (std::size_t ringIndex = 0; ringIndex < polygon.size(); ++ringIndex)
                {
                    const std::span<const rendering::Point> ring = polygon[ringIndex];
                    if (ring.size() < 3)
                    {
                        if (ringIndex == 0)
                        {
                            points.clear();
                            ringCounts.clear();
                            break;
                        }
                        continue;
                    }

                    const std::size_t maximumPoints =
                        static_cast<std::size_t>(std::numeric_limits<int>::max());
                    if (ring.size() > maximumPoints ||
                        points.size() > maximumPoints - ring.size())
                    {
                        return E_INVALIDARG;
                    }

                    ringPoints.clear();
                    ringPoints.reserve(ring.size());
                    for (const rendering::Point& point : ring)
                    {
                        ringPoints.push_back({point.x, point.y});
                    }
                    ClipRingToBounds(ringPoints, clippedPoints, mapClipBounds);
                    if (ringPoints.size() < 3)
                    {
                        if (ringIndex == 0)
                        {
                            points.clear();
                            ringCounts.clear();
                            break;
                        }
                        continue;
                    }

                    if (ringCounts.size() >= maximumPoints ||
                        ringPoints.size() > maximumPoints ||
                        points.size() > maximumPoints - ringPoints.size())
                    {
                        return E_INVALIDARG;
                    }
                    ringCounts.push_back(static_cast<int>(ringPoints.size()));
                    for (const DevicePoint& point : ringPoints)
                    {
                        const rendering::Point clipped{point.x, point.y};
                        points.push_back({
                            static_cast<LONG>(std::floor(
                                ToDeviceX(clipped, transform, originX))),
                            static_cast<LONG>(std::floor(
                                ToDeviceY(clipped, transform, originY)))});
                    }
                }

                if (!points.empty() &&
                    PolyPolygon(
                        deviceContext,
                        points.data(),
                        ringCounts.data(),
                        static_cast<int>(ringCounts.size())) == FALSE)
                {
                    return E_FAIL;
                }
            }
            return S_OK;
        }
    }

    HRESULT GdiVectorLayerRenderer::Draw(
        const HDC deviceContext,
        const RECT& bounds,
        const rendering::MapRenderScene& scene,
        const Viewport& viewport,
        const bool,
        const VectorRenderMode renderMode,
        const std::optional<PointSymbolStyle>& pointStyle) noexcept
    {
        const diagnostics::PerformanceScope scope(
            diagnostics::PerformanceOperation::FrameRender);
        _failedLayers.clear();
        if (deviceContext == nullptr || !MatchesViewport(bounds, viewport))
        {
            return E_INVALIDARG;
        }

        const auto transform = ViewTransform::Create(viewport);
        if (!transform.has_value())
        {
            return E_INVALIDARG;
        }

        const ScopedDcState savedState(deviceContext);
        if (!savedState.IsValid())
        {
            return E_FAIL;
        }

        const int clipResult = IntersectClipRect(
            deviceContext, bounds.left, bounds.top, bounds.right, bounds.bottom);
        if (clipResult == ERROR)
        {
            return E_FAIL;
        }
        RECT clipBounds{};
        const int effectiveClip = GetClipBox(deviceContext, &clipBounds);
        if (effectiveClip == ERROR)
        {
            return E_FAIL;
        }
        if (effectiveClip == NULLREGION)
        {
            return S_OK;
        }
        const HRESULT tileResult = DrawTileScene(
            deviceContext,
            bounds,
            scene.backgroundTiles.get(),
            *transform);
        if (FAILED(tileResult))
        {
            return tileResult;
        }

        const int width = static_cast<int>(bounds.right - bounds.left);
        const int height = static_cast<int>(bounds.bottom - bounds.top);
        const double originX = static_cast<double>(bounds.left);
        const double originY = static_cast<double>(bounds.top);
        const RECT localBounds{0, 0, width, height};
        const double viewportMargin =
            static_cast<double>(std::max(width, height)) + 1.0;
        const DeviceClipBounds viewportCoordinateClipBounds =
            MakeDeviceClipBounds(localBounds);
        const DeviceClipBounds viewportDeviceCoordinateClipBounds =
            MakeDeviceClipBounds(bounds);
        const DeviceClipBounds viewportMapClipBounds = MakeMapClipBounds(
            viewportCoordinateClipBounds, *transform, 0.0, 0.0);
        const DeviceClipBounds viewportDeviceMapClipBounds = MakeMapClipBounds(
            viewportDeviceCoordinateClipBounds, *transform, originX, originY);
        if (width <= 0 || height <= 0 ||
            viewportCoordinateClipBounds.minimumX > 0 ||
            viewportCoordinateClipBounds.maximumX < width ||
            viewportCoordinateClipBounds.minimumY > 0 ||
            viewportCoordinateClipBounds.maximumY < height)
        {
            return E_INVALIDARG;
        }
        std::size_t drawnLayers = 0;
        try
        {
            // Reused for every polygon so a frame allocates only when a ring set
            // exceeds the largest one seen so far.
            std::vector<POINT> points;
            std::vector<int> ringCounts;
            for (const rendering::LayerRenderScene& layer : scene.layers)
            {
                if (layer.scene == nullptr ||
                    !HasFiniteCoordinates(*layer.scene))
                {
                    _failedLayers.push_back(layer.layerId);
                    continue;
                }

                if (!layer.scene->features.empty() &&
                    layer.scene->styles.empty())
                {
                    _failedLayers.push_back(layer.layerId);
                    continue;
                }

                const std::size_t styleCount =
                    !layer.scene->features.empty()
                        ? layer.scene->styles.size()
                        : 1U;
                std::vector<std::unique_ptr<LayerStyleObjects>> styleObjects;
                styleObjects.reserve(styleCount);
                int layerStrokeWidth = 0;
                bool needsMask = false;
                bool invalidPointStyle = false;
                for (std::size_t index = 0; index < styleCount; ++index)
                {
                    const LayerDrawingOptions& options =
                        layer.scene->features.empty()
                            ? layer.drawingOptions
                            : layer.scene->styles[index];
                    styleObjects.push_back(
                        std::make_unique<LayerStyleObjects>(
                            options,
                            pointStyle));
                    if (!styleObjects.back()->IsValid())
                    {
                        return E_OUTOFMEMORY;
                    }
                    if (options.outlineVisible &&
                        options.outlineWidth > layerStrokeWidth)
                    {
                        layerStrokeWidth = options.outlineWidth;
                    }
                    if (options.lineVisible &&
                        options.lineWidth > layerStrokeWidth)
                    {
                        layerStrokeWidth = options.lineWidth;
                    }
                    needsMask =
                        needsMask ||
                        (renderMode == VectorRenderMode::Fill &&
                         options.fillVisible &&
                         options.fillTransparency > 0 &&
                         options.fillTransparency < 255 &&
                         !layer.scene->polygons.empty()) ||
                        (options.outlineVisible &&
                         options.outlineWidth > 0 &&
                         options.outlineTransparency > 0 &&
                         options.outlineTransparency < 255 &&
                         !layer.scene->polygons.empty()) ||
                        (options.lineVisible &&
                         options.lineWidth > 0 &&
                         options.outlineTransparency > 0 &&
                         options.outlineTransparency < 255 &&
                         !layer.scene->polylines.empty());

                    const PointSymbolStyle& resolvedPointStyle =
                        styleObjects.back()->PointStyle();
                    if (resolvedPointStyle.visible &&
                        !layer.scene->points.empty() &&
                        (resolvedPointStyle.diameter < 1 ||
                         resolvedPointStyle.diameter >=
                             std::numeric_limits<int>::max()))
                    {
                        invalidPointStyle = true;
                    }
                    const int pointOutlineWidth =
                        std::max(0, resolvedPointStyle.outlineWidth);
                    const int pointFillDiameter =
                        pointOutlineWidth <= resolvedPointStyle.diameter / 2
                            ? resolvedPointStyle.diameter -
                                2 * pointOutlineWidth
                            : 0;
                    needsMask =
                        needsMask ||
                        (pointFillDiameter > 0 &&
                         resolvedPointStyle.fillTransparency < 255 &&
                         (resolvedPointStyle.fillTransparency != 0 ||
                          resolvedPointStyle.outlineTransparency != 0) &&
                         resolvedPointStyle.visible &&
                         !layer.scene->points.empty()) ||
                        (pointOutlineWidth > 0 &&
                         resolvedPointStyle.outlineTransparency < 255 &&
                         (resolvedPointStyle.fillTransparency != 0 ||
                          resolvedPointStyle.outlineTransparency != 0) &&
                         resolvedPointStyle.visible &&
                         !layer.scene->points.empty());
                }

                if (invalidPointStyle)
                {
                    _failedLayers.push_back(layer.layerId);
                    continue;
                }

                const bool needsExpandedClip =
                    static_cast<double>(layerStrokeWidth) / 2.0 + 1.0 >
                    viewportMargin;
                const DeviceClipBounds coordinateClipBounds =
                    needsExpandedClip
                        ? MakeDeviceClipBounds(localBounds, layerStrokeWidth)
                        : viewportCoordinateClipBounds;
                const DeviceClipBounds deviceCoordinateClipBounds =
                    needsExpandedClip
                        ? MakeDeviceClipBounds(bounds, layerStrokeWidth)
                        : viewportDeviceCoordinateClipBounds;
                const DeviceClipBounds mapClipBounds =
                    needsExpandedClip
                        ? MakeMapClipBounds(
                            coordinateClipBounds, *transform, 0.0, 0.0)
                        : viewportMapClipBounds;
                const DeviceClipBounds deviceMapClipBounds =
                    needsExpandedClip
                        ? MakeMapClipBounds(
                            deviceCoordinateClipBounds,
                            *transform,
                            originX,
                            originY)
                        : viewportDeviceMapClipBounds;
                std::unique_ptr<AlphaMaskSurface> mask;
                if (needsMask)
                {
                    mask = std::make_unique<AlphaMaskSurface>(
                        deviceContext, width, height);
                    if (!mask->IsValid())
                    {
                        return E_OUTOFMEMORY;
                    }
                }
                const auto prepareMask = [&mask](const RECT& maskBounds)
                {
                    if (mask == nullptr || !mask->Clear(maskBounds))
                    {
                        return false;
                    }
                    return SetPolyFillMode(mask->Get(), ALTERNATE) != 0;
                };
                const ScopedGdiObject whiteBrush(CreateSolidBrush(RGB(255, 255, 255)));
                const ScopedGdiObject blackBrush(CreateSolidBrush(RGB(0, 0, 0)));
                if (whiteBrush.Get() == nullptr || blackBrush.Get() == nullptr)
                {
                    return E_OUTOFMEMORY;
                }

                bool failedLayer = false;
                detail::VectorSceneStyleCursor polygonStyles(
                    *layer.scene,
                    layer.drawingOptions,
                    detail::VectorSceneStyleCursor::GeometryKind::Polygon);
                for (std::size_t polygonIndex = 0;
                     polygonIndex < layer.scene->polygons.size();
                     ++polygonIndex)
                {
                    const std::optional<std::size_t> styleIndex =
                        polygonStyles.Next();
                    if (!styleIndex.has_value())
                    {
                        _failedLayers.push_back(layer.layerId);
                        failedLayer = true;
                        break;
                    }
                    const LayerDrawingOptions& options =
                        polygonStyles.Style(*styleIndex);
                    const LayerStyleObjects& style =
                        *styleObjects[*styleIndex];
                    RECT polygonBounds{};
                    const int outlinePadding =
                        options.outlineVisible && options.outlineWidth > 0
                            ? options.outlineWidth / 2 +
                                options.outlineWidth % 2
                            : 0;
                    if (!TryGetPolygonDeviceBounds(
                            layer.scene->polygons[polygonIndex],
                            *transform,
                            0.0,
                            0.0,
                            outlinePadding,
                            localBounds,
                            polygonBounds))
                    {
                        continue;
                    }

                    if (renderMode == VectorRenderMode::Fill &&
                        options.fillVisible &&
                        options.fillTransparency < 255)
                    {
                        const bool direct = options.fillTransparency == 0;
                        const HDC drawContext =
                            direct ? deviceContext : mask->Get();
                        if (!direct && !prepareMask(polygonBounds))
                        {
                            return E_FAIL;
                        }
                        if (direct &&
                            SetPolyFillMode(drawContext, ALTERNATE) == 0)
                        {
                            return E_FAIL;
                        }
                        const ScopedSelection selectedBrush(
                            drawContext,
                            direct ? style.FillBrush() : whiteBrush.Get());
                        const ScopedSelection selectedPen(
                            drawContext, GetStockObject(NULL_PEN));
                        if (!selectedBrush.IsValid() ||
                            !selectedPen.IsValid())
                        {
                            return E_FAIL;
                        }
                        const HRESULT drawResult = DrawPolygons(
                            drawContext,
                            *layer.scene,
                            *transform,
                            direct ? originX : 0.0,
                            direct ? originY : 0.0,
                            direct
                                ? deviceCoordinateClipBounds
                                : coordinateClipBounds,
                            points,
                            ringCounts,
                            polygonIndex,
                            1);
                        if (FAILED(drawResult))
                        {
                            if (drawResult == E_INVALIDARG)
                            {
                                _failedLayers.push_back(layer.layerId);
                                failedLayer = true;
                                break;
                            }
                            return drawResult;
                        }
                        if (!direct && !mask->Blend(
                                deviceContext,
                                bounds,
                                polygonBounds,
                                options.fillColor,
                                options.fillTransparency))
                        {
                            return E_FAIL;
                        }
                    }

                    if (options.outlineVisible &&
                        options.outlineWidth > 0 &&
                        options.outlineTransparency < 255)
                    {
                        const bool direct =
                            options.outlineTransparency == 0;
                        const HDC drawContext =
                            direct ? deviceContext : mask->Get();
                        if (!direct && !prepareMask(polygonBounds))
                        {
                            return E_FAIL;
                        }
                        if (direct &&
                            SetPolyFillMode(drawContext, ALTERNATE) == 0)
                        {
                            return E_FAIL;
                        }
                        const ScopedSelection selectedBrush(
                            drawContext, GetStockObject(NULL_BRUSH));
                        const ScopedSelection selectedPen(
                            drawContext,
                            direct
                                ? style.PolygonOutlinePen()
                                : style.PolygonMaskPen());
                        if (!selectedBrush.IsValid() ||
                            !selectedPen.IsValid())
                        {
                            return E_FAIL;
                        }
                        const HRESULT drawResult = DrawPolygons(
                            drawContext,
                            *layer.scene,
                            *transform,
                            direct ? originX : 0.0,
                            direct ? originY : 0.0,
                            direct
                                ? deviceCoordinateClipBounds
                                : coordinateClipBounds,
                            points,
                            ringCounts,
                            polygonIndex,
                            1);
                        if (FAILED(drawResult))
                        {
                            if (drawResult == E_INVALIDARG)
                            {
                                _failedLayers.push_back(layer.layerId);
                                failedLayer = true;
                                break;
                            }
                            return drawResult;
                        }
                        if (!direct && !mask->Blend(
                                deviceContext,
                                bounds,
                                polygonBounds,
                                options.outlineColor,
                                options.outlineTransparency))
                        {
                            return E_FAIL;
                        }
                    }
                }
                if (failedLayer || !polygonStyles.Complete())
                {
                    if (!failedLayer)
                    {
                        _failedLayers.push_back(layer.layerId);
                    }
                    continue;
                }

                detail::VectorSceneStyleCursor polylineStyles(
                    *layer.scene,
                    layer.drawingOptions,
                    detail::VectorSceneStyleCursor::GeometryKind::Polyline);
                for (std::size_t partIndex = 0;
                     partIndex < layer.scene->polylines.size();
                     ++partIndex)
                {
                    const std::optional<std::size_t> styleIndex =
                        polylineStyles.Next();
                    if (!styleIndex.has_value())
                    {
                        return E_INVALIDARG;
                    }
                    const LayerDrawingOptions& options =
                        polylineStyles.Style(*styleIndex);
                    const LayerStyleObjects& style =
                        *styleObjects[*styleIndex];
                    if (!options.lineVisible ||
                        options.lineWidth <= 0 ||
                        options.outlineTransparency == 255)
                    {
                        continue;
                    }

                    if (options.outlineTransparency == 0)
                    {
                        const ScopedSelection selectedPen(
                            deviceContext, style.LinePen());
                        if (!selectedPen.IsValid())
                        {
                            return E_FAIL;
                        }
                        const HRESULT drawResult = DrawPolylines(
                            deviceContext,
                            *layer.scene,
                            *transform,
                            originX,
                            originY,
                            deviceMapClipBounds,
                            points,
                            partIndex,
                            1);
                        if (FAILED(drawResult))
                        {
                            return drawResult;
                        }
                        continue;
                    }

                    const ScopedSelection selectedPen(
                        mask->Get(), style.LineMaskPen());
                    if (!selectedPen.IsValid())
                    {
                        return E_FAIL;
                    }
                    const int padding =
                        options.lineWidth / 2 + options.lineWidth % 2;
                    RECT partBounds{};
                    if (!TryGetPolylineDeviceBounds(
                            layer.scene->polylines[partIndex],
                            *transform,
                            0.0,
                            0.0,
                            padding,
                            localBounds,
                            partBounds))
                    {
                        continue;
                    }
                    if (!prepareMask(partBounds))
                    {
                        return E_FAIL;
                    }
                    const HRESULT drawResult = DrawPolylines(
                        mask->Get(),
                        *layer.scene,
                        *transform,
                        0.0,
                        0.0,
                        mapClipBounds,
                        points,
                        partIndex,
                        1);
                    if (FAILED(drawResult))
                    {
                        return drawResult;
                    }
                    if (!mask->Blend(
                            deviceContext,
                            bounds,
                            partBounds,
                            options.outlineColor,
                            options.outlineTransparency))
                    {
                        return E_FAIL;
                    }
                }
                if (!polylineStyles.Complete())
                {
                    _failedLayers.push_back(layer.layerId);
                    continue;
                }

                detail::VectorSceneStyleCursor pointStyles(
                    *layer.scene,
                    layer.drawingOptions,
                    detail::VectorSceneStyleCursor::GeometryKind::Point);
                for (std::size_t pointIndex = 0;
                     pointIndex < layer.scene->points.size();
                     ++pointIndex)
                {
                    const std::optional<std::size_t> styleIndex =
                        pointStyles.Next();
                    if (!styleIndex.has_value())
                    {
                        return E_INVALIDARG;
                    }
                    const LayerStyleObjects& style =
                        *styleObjects[*styleIndex];
                    const PointSymbolStyle& resolvedPointStyle =
                        style.PointStyle();
                    if (!resolvedPointStyle.visible)
                    {
                        continue;
                    }
                    const int pointOutlineWidth =
                        std::max(0, resolvedPointStyle.outlineWidth);
                    const int pointFillDiameter =
                        pointOutlineWidth <=
                                resolvedPointStyle.diameter / 2
                            ? resolvedPointStyle.diameter -
                                2 * pointOutlineWidth
                            : 0;
                    if (resolvedPointStyle.fillTransparency == 0 &&
                        resolvedPointStyle.outlineTransparency == 0)
                    {
                        const HRESULT drawResult = DrawPoints(
                            deviceContext,
                            *layer.scene,
                            *transform,
                            originX,
                            originY,
                            bounds,
                            resolvedPointStyle,
                            style.PointFillBrush(),
                            style.PointOutlineBrush(),
                            GetStockObject(NULL_PEN),
                            resolvedPointStyle.outlineWidth > 0,
                            pointIndex,
                            1);
                        if (FAILED(drawResult))
                        {
                            return drawResult;
                        }
                        continue;
                    }

                    RECT pointBounds{};
                    if (!TryGetPointDeviceBounds(
                            layer.scene->points[pointIndex],
                            *transform,
                            0.0,
                            0.0,
                            resolvedPointStyle,
                            localBounds,
                            pointBounds))
                    {
                        continue;
                    }
                    if (pointFillDiameter > 0 &&
                        resolvedPointStyle.fillTransparency < 255)
                    {
                        if (!prepareMask(pointBounds))
                        {
                            return E_FAIL;
                        }
                        PointSymbolStyle fillStyle = resolvedPointStyle;
                        fillStyle.diameter = pointFillDiameter;
                        fillStyle.outlineWidth = 0;
                        const HRESULT drawResult = DrawPoints(
                            mask->Get(),
                            *layer.scene,
                            *transform,
                            0.0,
                            0.0,
                            localBounds,
                            fillStyle,
                            whiteBrush.Get(),
                            whiteBrush.Get(),
                            GetStockObject(NULL_PEN),
                            resolvedPointStyle.outlineWidth > 0,
                            pointIndex,
                            1);
                        if (FAILED(drawResult))
                        {
                            return drawResult;
                        }
                        if (!mask->Blend(
                                deviceContext,
                                bounds,
                                pointBounds,
                                ToRgb(resolvedPointStyle.fillColor),
                                resolvedPointStyle.fillTransparency))
                        {
                            return E_FAIL;
                        }
                    }

                    if (resolvedPointStyle.outlineWidth > 0 &&
                        resolvedPointStyle.outlineTransparency < 255)
                    {
                        if (!prepareMask(pointBounds))
                        {
                            return E_FAIL;
                        }
                        const HRESULT drawResult = DrawPoints(
                            mask->Get(),
                            *layer.scene,
                            *transform,
                            0.0,
                            0.0,
                            localBounds,
                            resolvedPointStyle,
                            blackBrush.Get(),
                            whiteBrush.Get(),
                            GetStockObject(NULL_PEN),
                            true,
                            pointIndex,
                            1);
                        if (FAILED(drawResult))
                        {
                            return drawResult;
                        }
                        if (!mask->Blend(
                                deviceContext,
                                bounds,
                                pointBounds,
                                ToRgb(resolvedPointStyle.outlineColor),
                                resolvedPointStyle.outlineTransparency))
                        {
                            return E_FAIL;
                        }
                    }
                }
                if (!pointStyles.Complete())
                {
                    _failedLayers.push_back(layer.layerId);
                    continue;
                }
                ++drawnLayers;
            }
        }
        catch (const std::bad_alloc&)
        {
            return E_OUTOFMEMORY;
        }
        catch (const std::length_error&)
        {
            return E_OUTOFMEMORY;
        }

        return drawnLayers == 0 && !_failedLayers.empty() ? E_INVALIDARG : S_OK;
    }
}
