// SPDX-License-Identifier: MPL-2.0

/**
 * @file GdiVectorLayerRenderer.cpp
 * @brief Draws point, polyline, and polygon scenes into a Windows GDI device context.
 *
 * Transforms every layer through the same Core viewport and paints circular
 * point symbols, polygon fills and outlines, and solid polyline strokes
 * without retaining scene or host resources.
 */
#include "GdiVectorLayerRenderer.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <stdexcept>
#include <vector>

#include "ViewTransform.h"
#include "mapwingis/diagnostics/PerformanceDiagnostics.h"

namespace mwg::activex
{
    namespace
    {
        constexpr COLORREF kFillColor = RGB(61, 122, 169);
        constexpr COLORREF kOutlineColor = RGB(24, 58, 82);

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

        // GDI on Windows NT only accepts coordinates within a signed 27-bit range.
        constexpr double kMaximumGdiCoordinate = 134217727.0;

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

        [[nodiscard]] DeviceClipBounds MakeDeviceClipBounds(const RECT& bounds) noexcept
        {
            const double left = static_cast<double>(bounds.left);
            const double right = static_cast<double>(bounds.right);
            const double top = static_cast<double>(bounds.top);
            const double bottom = static_cast<double>(bounds.bottom);
            const double margin = std::max(right - left, bottom - top) + 1.0;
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
            std::vector<POINT>& points)
        {
            for (std::size_t partIndex = 0;
                 partIndex < scene.polylines.size();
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
            const HGDIOBJ pen)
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

            for (const rendering::Point& point : scene.points)
            {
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

                const bool snapToPixelCenter = style.outlineWidth > 0;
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

        [[nodiscard]] HRESULT DrawLayer(
            const HDC deviceContext,
            const rendering::VectorRenderScene& scene,
            const ViewTransform& transform,
            const double originX,
            const double originY,
            const DeviceClipBounds& clipBounds,
            std::vector<POINT>& points,
            std::vector<int>& ringCounts,
            const RECT& bounds,
            const PointSymbolStyle& pointStyle,
            const HGDIOBJ pointBrush,
            const HGDIOBJ pointOutlineBrush,
            const HGDIOBJ pointPen)
        {
            const DeviceClipBounds mapClipBounds =
                MakeMapClipBounds(clipBounds, transform, originX, originY);
            std::vector<DevicePoint> ringPoints;
            std::vector<DevicePoint> clippedPoints;
            for (std::size_t polygonIndex = 0; polygonIndex < scene.polygons.size(); ++polygonIndex)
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
            const HRESULT polylineResult = DrawPolylines(
                deviceContext,
                scene,
                transform,
                originX,
                originY,
                mapClipBounds,
                points);
            if (FAILED(polylineResult))
            {
                return polylineResult;
            }
            return DrawPoints(
                deviceContext,
                scene,
                transform,
                originX,
                originY,
                bounds,
                pointStyle,
                pointBrush,
                pointOutlineBrush,
                pointPen);
        }
    }

    HRESULT GdiVectorLayerRenderer::Draw(
        const HDC deviceContext,
        const RECT& bounds,
        const rendering::MapRenderScene& scene,
        const Viewport& viewport,
        const bool,
        const VectorRenderMode renderMode,
        const PointSymbolStyle& pointStyle) noexcept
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

        const ScopedGdiObject fillBrush(
            renderMode == VectorRenderMode::Fill ? CreateSolidBrush(kFillColor) : nullptr);
        const HGDIOBJ brush = renderMode == VectorRenderMode::Fill
            ? fillBrush.Get()
            : GetStockObject(NULL_BRUSH);
        const ScopedGdiObject pen(CreatePen(PS_SOLID, 1, kOutlineColor));
        const bool drawPoints = pointStyle.visible;
        const int pointOutlineWidth =
            drawPoints ? std::max(0, pointStyle.outlineWidth) : 0;
        const ScopedGdiObject pointBrush(
            drawPoints ? CreateSolidBrush(pointStyle.fillColor) : nullptr);
        const ScopedGdiObject pointOutlineBrush(
            drawPoints && pointOutlineWidth > 0
                ? CreateSolidBrush(pointStyle.outlineColor)
                : nullptr);
        if (brush == nullptr || pen.Get() == nullptr ||
            (drawPoints &&
             (pointBrush.Get() == nullptr ||
              (pointOutlineWidth > 0 &&
               pointOutlineBrush.Get() == nullptr))))
        {
            return E_OUTOFMEMORY;
        }

        const ScopedSelection selectedBrush(deviceContext, brush);
        const ScopedSelection selectedPen(deviceContext, pen.Get());
        if (!selectedBrush.IsValid() || !selectedPen.IsValid() ||
            SetPolyFillMode(deviceContext, ALTERNATE) == 0)
        {
            return E_FAIL;
        }

        const double originX = static_cast<double>(bounds.left);
        const double originY = static_cast<double>(bounds.top);
        const DeviceClipBounds coordinateClipBounds = MakeDeviceClipBounds(bounds);
        if (coordinateClipBounds.minimumX > bounds.left ||
            coordinateClipBounds.maximumX < bounds.right ||
            coordinateClipBounds.minimumY > bounds.top ||
            coordinateClipBounds.maximumY < bounds.bottom)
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

                const HRESULT layerResult = DrawLayer(
                    deviceContext,
                    *layer.scene,
                    *transform,
                    originX,
                    originY,
                    coordinateClipBounds,
                    points,
                    ringCounts,
                    bounds,
                    pointStyle,
                    pointBrush.Get(),
                    pointOutlineBrush.Get(),
                    GetStockObject(NULL_PEN));
                if (layerResult == E_INVALIDARG)
                {
                    _failedLayers.push_back(layer.layerId);
                    continue;
                }
                if (FAILED(layerResult))
                {
                    return layerResult;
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
